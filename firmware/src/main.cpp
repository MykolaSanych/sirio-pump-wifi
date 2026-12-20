// Власна прошивка Wi-Fi-модуля насоса Sirio (ESP8266, замість WiNET).
// Наша веб-морда (PROGMEM) + майстер протоколу J12 до ATmega.
// UART0 (Serial) = лінія J12 @19200 через перетворювач рівнів. У Serial НЕ друкувати.
//
// Ключове в протоколі: op 0x31 = ЧИТАННЯ БАЙТА ПАМ'ЯТІ ATmega за адресою (адреса в d2),
// відповідь reg 0x41, значення в d2. Параметри меню — за адресами 0..59, лічильники
// помилок e0..e13 — за адресами 0xDC..0xE9. Тобто параметри читаються НАЖИВО, без кешу.
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <EEPROM.h>
#include <PubSubClient.h>
#include "webui.h"

#ifndef ATMEGA_BAUD
#define ATMEGA_BAUD 19200
#endif
#define J12 Serial
static const char* FWVER = "2.7";
static const char* ADV_PIN_DEFAULT = "1230";
static const uint8_t ERR_BASE = 0xDC;     // e0..e13 = пам'ять 0xDC..0xE9

ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;
static const char* AP_PASS = "siriopump";

// ---------------- стала конфігурація (EEPROM): лише мережа ----------------
struct Config {
  char magic[4];          // "SIR1"
  char ssid[33];
  char pass[65];
  uint8_t dhcp;           // 1 = авто, 0 = статичний
  uint32_t ip, mask, gw;
  char pin[9];
};
Config cfg;

// --- набори параметрів (профілі), до 5; у EEPROM після Config ---
#define SETS_N 5
struct ParamSet { uint8_t used; char name[25]; uint8_t p[60]; };
ParamSet sets[SETS_N];
const int EE_SETS = 128;   // Config < 128 байтів

// --- дані насоса (для оцінки витрати); у EEPROM окремим блоком після сетів ---
#define PUMP_PTS 10      // 10 точок: блок 600..695 (MQTT з 700)
struct PumpCfg {
  char magic[4];           // "PMP1"
  uint8_t npts;            // к-сть точок кривої (0..PUMP_PTS)
  uint8_t qunit;           // одиниця витрати для показу: 0 = л/хв, 1 = м³/год
  float depth;             // м: глибина від датчика тиску частотника до рівня води
  float fn;                // Гц: номінальна частота, на якій наведено паспортну криву
  float q[PUMP_PTS];       // витрата точок кривої (нормовано в л/хв)
  float h[PUMP_PTS];       // напір точок кривої (м)
};
PumpCfg pump;
const int EE_PUMP = 600;   // сети займають 128..~562

// --- MQTT (розумний дім Budynok) - окремий блок EEPROM після даних насоса ---
// Вимкнено, доки не задано у веб-морді (вкладка WiFi). Пароль назад не віддаємо.
struct MqttCfg {
  char magic[4];           // "MQT1"
  uint8_t enabled;
  char host[40];
  uint16_t port;
  char user[24];
  char pass[48];
};
MqttCfg mq;
const int EE_MQTT = 700;   // насос займає 600..695

// --- облік води (гідроакумулятор + крива насоса); блок після MQTT (700..~824) ---
struct WaterCfg {
  char magic[4];           // "WAT1"
  float tankL;             // повний об'єм гідроакумулятора, л
  float pre;               // тиск попередньої накачки повітря, бар
  float depthEff;          // навчена ефективна глибина, м (NAN = ще не навчено)
  uint16_t learnN;         // скільки циклів навчання
};
WaterCfg wat;
const int EE_WATER = 840;

void saveCfg() { EEPROM.put(0, cfg); EEPROM.commit(); }
void saveSets() {
  char sm[4] = {'S', 'E', 'T', '1'};
  EEPROM.put(EE_SETS, sm);
  for (int i = 0; i < SETS_N; i++) EEPROM.put(EE_SETS + 4 + i * sizeof(ParamSet), sets[i]);
  EEPROM.commit();
}
void loadCfg() {
  EEPROM.get(0, cfg);
  if (memcmp(cfg.magic, "SIR1", 4) != 0) {
    memset(&cfg, 0, sizeof(cfg));
    memcpy(cfg.magic, "SIR1", 4); cfg.dhcp = 1; strcpy(cfg.pin, ADV_PIN_DEFAULT);
    memset(sets, 0, sizeof(sets));
    saveCfg(); saveSets();
  } else {
    char sm[4]; EEPROM.get(EE_SETS, sm);
    if (memcmp(sm, "SET1", 4) != 0) { memset(sets, 0, sizeof(sets)); saveSets(); }   // сети ще не ініціалізовані
    else for (int i = 0; i < SETS_N; i++) {
      EEPROM.get(EE_SETS + 4 + i * sizeof(ParamSet), sets[i]);
      if (sets[i].used != 1) memset(&sets[i], 0, sizeof(ParamSet));
      else sets[i].name[sizeof(sets[i].name) - 1] = 0;
    }
  }
}

void saveMqttCfg() { memcpy(mq.magic, "MQT1", 4); EEPROM.put(EE_MQTT, mq); EEPROM.commit(); }
void loadMqttCfg() {
  EEPROM.get(EE_MQTT, mq);
  if (memcmp(mq.magic, "MQT1", 4) != 0) {
    memset(&mq, 0, sizeof(mq)); mq.port = 1883; saveMqttCfg();
  }
  mq.host[sizeof(mq.host) - 1] = 0; mq.user[sizeof(mq.user) - 1] = 0; mq.pass[sizeof(mq.pass) - 1] = 0;
  if (!mq.port) mq.port = 1883;
}

void saveWater() { memcpy(wat.magic, "WAT1", 4); EEPROM.put(EE_WATER, wat); EEPROM.commit(); }
void loadWater() {
  EEPROM.get(EE_WATER, wat);
  if (memcmp(wat.magic, "WAT1", 4) != 0 || !(wat.tankL > 0) || !(wat.tankL < 2000)) {
    memset(&wat, 0, sizeof(wat)); wat.tankL = 24; wat.pre = 2.7f; wat.depthEff = NAN; wat.learnN = 0; saveWater();
  }
}
void savePump() { memcpy(pump.magic, "PMP1", 4); EEPROM.put(EE_PUMP, pump); EEPROM.commit(); }
void loadPump() {
  EEPROM.get(EE_PUMP, pump);
  if (memcmp(pump.magic, "PMP1", 4) != 0) {         // ще не ініціалізовано — порожні дані
    memset(&pump, 0, sizeof(pump)); memcpy(pump.magic, "PMP1", 4);
    pump.fn = 50; pump.npts = 0; pump.qunit = 0; savePump();
  }
  if (pump.npts > PUMP_PTS) pump.npts = PUMP_PTS;   // захист від сміття
  if (!(pump.fn > 0)) pump.fn = 50;
}

// ---------------- майстер J12 ----------------
uint8_t j12cks(const uint8_t* b) { uint16_t s = 0; for (int i = 0; i < 6; i++) s += b[i]; return s & 0xFF; }
void j12send(uint8_t op, uint8_t d0 = 0, uint8_t d1 = 0, uint8_t d2 = 0) {
  uint8_t b[7] = { 0xAA, 0xFF, op, d0, d1, d2, 0 }; b[6] = j12cks(b);
  J12.write(b, 7); J12.flush();
}
// надсилає запит, чекає кадр AA FE з reg == op+0x10
bool j12xfer(uint8_t op, uint8_t* resp, uint8_t d0 = 0, uint8_t d1 = 0, uint8_t d2 = 0, uint16_t to = 160) {
  while (J12.available()) J12.read();
  j12send(op, d0, d1, d2);
  uint8_t buf[48]; int n = 0; uint32_t end = millis() + to; uint8_t want = op + 0x10;
  while ((int32_t)(millis() - end) < 0) {
    while (J12.available()) {
      uint8_t c = J12.read();
      if (n == 48) { memmove(buf, buf + 1, 47); n = 47; }
      buf[n++] = c;
      for (int i = 0; i + 7 <= n; i++) {
        if (buf[i] == 0xAA && buf[i + 1] == 0xFE) {
          uint16_t s = 0; for (int k = 0; k < 6; k++) s += buf[i + k];
          if ((s & 0xFF) == buf[i + 6] && buf[i + 2] == want) { memcpy(resp, buf + i, 7); return true; }
        }
      }
    }
    yield();
  }
  return false;
}
// читання байта пам'яті ATmega за адресою (op 0x31 -> reg 0x41, значення в d2)
bool readMem(uint8_t addr, uint8_t* val) {
  uint8_t r[7];
  if (j12xfer(0x31, r, 0, 0, addr) || j12xfer(0x31, r, 0, 0, addr)) { *val = r[5]; return true; }
  return false;
}

uint8_t regv[0x48][3];
uint8_t elog[14];
uint8_t unitParam = 9;   // param 6 (одиниця): 9=BAR, 10=PSI
bool atmegaOk = false;

bool pollReg(uint8_t op) {
  uint8_t r[7];
  if (j12xfer(op, r) || j12xfer(op, r)) {
    uint8_t reg = r[2]; if (reg < 0x48) { regv[reg][0] = r[3]; regv[reg][1] = r[4]; regv[reg][2] = r[5]; }
    return true;
  }
  return false;
}
void pollStatus() {
  const uint8_t ops[] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x35, 0x36, 0x37 };
  bool first = true;
  for (uint8_t op : ops) {
    if (!pollReg(op)) { if (first) atmegaOk = false; break; }
    if (first) { atmegaOk = true; first = false; }
  }
}
bool elogComplete = false;             // останнє опитування прочитало всі 14 лічильників
void pollSlow() {                      // журнал помилок + одиниця виміру
  uint8_t v, ok = 0;
  for (uint8_t i = 0; i < 14; i++) if (readMem(ERR_BASE + i, &v)) { elog[i] = v; ok++; }
  elogComplete = (ok == 14);
  if (readMem(6, &v)) unitParam = v;
}
uint16_t be(uint8_t reg) { return ((uint16_t)regv[reg][1] << 8) | regv[reg][2]; }
// Живі значення (прив'язано 19.12.2026 на робочому насосі, звірено з load_controller):
//   0x21 d2 = тиск, 0.1 бар;  0x22 d2 = поточна частота, Гц;  0x23 d2 = струм, 0.1 А;
//   0x24 d1d2 BE = напруга живлення, сире / 3.1 (≈, просідає під навантаженням);
//   0x26 d2 біт 0x08 = мотор крутиться;  0x26 d0 біт 0x10 = активна аварія (0x80 = увімкнено, не мотор!).
extern double waterL; extern float flowNow;   // облік води (визначено нижче)
bool motorRun() { return (regv[0x26][2] & 0x08) != 0; }
bool alarmOn() { return (regv[0x26][0] & 0x10) != 0; }
int voltV() { return (int)((be(0x24) * 10UL + 15) / 31); }
int8_t lastErr = -1;                   // номер аварії, лічильник якої щойно зріс (-1 = невідомо)
uint32_t lastErrMs = 0, alarmRiseMs = 0;
bool alarmPrev = false;
int errNumber() {                      // номер активної аварії: лише якщо лічильник зріс поряд у часі з аварією
  if (!alarmOn()) return 0;
  if (lastErr >= 0 && (int32_t)(lastErrMs - alarmRiseMs) > -30000 && (int32_t)(lastErrMs - alarmRiseMs) < 30000) return lastErr;
  return -1;
}

// ---------------- /ajax обробники ----------------
void sendJson(const String& s) { server.send(200, "application/json", s); }

String buildStatusJson() {
  uint8_t fl0 = regv[0x26][0], fl2 = regv[0x26][2];
  String s = "{\"key\":1";
  s += ",\"standBy\":" + String((fl0 & 0x20) ? 1 : 0);
  s += ",\"motorOn\":" + String(motorRun() ? 1 : 0);
  s += ",\"flagError\":" + String(alarmOn() ? 1 : 0) + ",\"errorActive\":" + String(alarmOn() ? "true" : "false");
  s += ",\"errorNumber\":" + String(errNumber());
  s += ",\"extEnabled\":" + String((fl2 & 0x02) ? 1 : 0);
  s += ",\"barOrPsi\":" + String(unitParam == 10 ? 1 : 0);
  s += ",\"setPointPress\":" + String(regv[0x21][1]);
  s += ",\"freqMax\":" + String(regv[0x22][1]);
  s += ",\"ampMax\":" + String(regv[0x23][1]);
  s += ",\"amp\":" + String(regv[0x23][2]);
  s += ",\"tempIgbt\":" + String(regv[0x25][1]);
  s += ",\"temp\":" + String(regv[0x25][2]);
  s += ",\"press\":" + String(regv[0x21][2]) + ",\"freq\":" + String(regv[0x22][2]) + ",\"volt\":" + String(voltV());
  s += ",\"flowLpm\":" + String(flowNow, 2) + ",\"waterL\":" + String(waterL, 1);
  s += ",\"hPowerOn\":" + String(be(0x45));
  s += ",\"hPowerRunning\":" + String(be(0x46));
  s += ",\"nrStarts\":" + String(be(0x47));
  s += ",\"fl26\":\"" + String(fl0, HEX) + "," + String(regv[0x26][1], HEX) + "," + String(fl2, HEX) + "\"";   // debug прапорців
  for (int i = 0; i < 14; i++) s += ",\"e" + String(i) + "\":" + String(elog[i]);
  s += "}";
  return s;
}
void handleStatus() { sendJson(buildStatusJson()); }

bool loggedIn = false;

void handleGetRegisters() {
  String key = server.arg("key");
  if (key == "001") { handleStatus(); return; }
  if (key == "002" || key == "003") {           // читання параметра НАЖИВО з пам'яті ATmega
    int idx = server.arg("index").toInt();
    if ((key == "003") && !loggedIn) { sendJson("{\"key\":3,\"result\":false}"); return; }
    uint8_t v;
    if (idx >= 0 && idx < 256 && readMem((uint8_t)idx, &v))
      sendJson("{\"key\":" + key.substring(2) + ",\"result\":true,\"parIndex\":" + String(idx) + ",\"value\":" + String(v) + "}");
    else
      sendJson("{\"key\":" + key.substring(2) + ",\"result\":false,\"parIndex\":" + String(idx) + "}");
    return;
  }
  sendJson("{\"result\":false}");
}

void handleSetRegisters() {
  String key = server.arg("key");
  if (key == "011") { j12send(0x34); sendJson("{\"key\":11,\"result\":true}"); return; }
  bool up = (key == "007" || key == "009");
  bool down = (key == "008" || key == "010");
  bool adv = (key == "009" || key == "010");
  if (up || down) {
    if (adv && !loggedIn) { sendJson("{\"result\":false}"); return; }
    int idx = server.arg("index").toInt();
    if (idx < 0 || idx >= 60) { sendJson("{\"result\":false}"); return; }
    j12send(up ? 0x32 : 0x33, 0, 0, (uint8_t)idx);   // крок параметра; наступне читання покаже нове значення
    sendJson("{\"result\":true,\"parIndex\":" + String(idx) + "}");
    return;
  }
  sendJson("{\"result\":false}");
}

void handlePeek() {                 // налагодження: прочитати байт пам'яті за адресою
  int addr = server.arg("addr").toInt();
  uint8_t v;
  bool ok = (addr >= 0 && addr < 256 && readMem((uint8_t)addr, &v));
  sendJson("{\"addr\":" + String(addr) + ",\"ok\":" + (ok ? "true" : "false") + ",\"value\":" + (ok ? String(v) : String(-1)) + "}");
}

void handleRaw() {                  // налагодження: сирі байти регістрів статусу ATmega (лише читання)
  static const uint8_t regs[] = { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x45, 0x46, 0x47 };
  String s = "{\"ms\":" + String(millis()) + ",\"ok\":" + String(atmegaOk ? 1 : 0) + ",\"r\":{";
  bool first = true;
  for (uint8_t g : regs) {
    if (!first) s += ",";
    first = false;
    s += "\"" + String(g, HEX) + "\":[" + String(regv[g][0]) + "," + String(regv[g][1]) + "," + String(regv[g][2]) + "]";
  }
  s += "}}";
  sendJson(s);
}

// ---------------- набори параметрів (сети) ----------------
void handleSets() {                 // GET: список сетів
  String s = "{\"sets\":[";
  for (int i = 0; i < SETS_N; i++) {
    if (i) s += ",";
    s += "{\"id\":" + String(i) + ",\"used\":" + (sets[i].used ? "true" : "false") + ",\"name\":\"" + String(sets[i].name) + "\"}";
  }
  s += "]}"; sendJson(s);
}
void handleSetCreate() {            // POST name= : новий сет = знімок живих параметрів
  int id = -1; for (int i = 0; i < SETS_N; i++) if (!sets[i].used) { id = i; break; }
  if (id < 0) { sendJson("{\"result\":false,\"error\":\"full\"}"); return; }
  memset(&sets[id], 0, sizeof(ParamSet));
  sets[id].used = 1;
  String nm = server.arg("name"); if (!nm.length()) nm = "Сет " + String(id + 1);
  strlcpy(sets[id].name, nm.c_str(), sizeof(sets[id].name));
  for (int i = 0; i < 60; i++) { uint8_t v = 0; readMem(i, &v); sets[id].p[i] = v; }
  saveSets();
  sendJson("{\"result\":true,\"id\":" + String(id) + "}");
}
void handleSetRename() {
  int id = server.arg("id").toInt();
  if (id < 0 || id >= SETS_N || !sets[id].used) { sendJson("{\"result\":false}"); return; }
  strlcpy(sets[id].name, server.arg("name").c_str(), sizeof(sets[id].name)); saveSets();
  sendJson("{\"result\":true}");
}
void handleSetDelete() {
  int id = server.arg("id").toInt();
  if (id < 0 || id >= SETS_N) { sendJson("{\"result\":false}"); return; }
  sets[id].used = 0; saveSets(); sendJson("{\"result\":true}");
}
void handleSetRead() {              // GET id= : усі 60 параметрів сету
  int id = server.arg("id").toInt();
  if (id < 0 || id >= SETS_N || !sets[id].used) { sendJson("{\"result\":false}"); return; }
  String s = "{\"result\":true,\"id\":" + String(id) + ",\"name\":\"" + String(sets[id].name) + "\",\"params\":[";
  for (int i = 0; i < 60; i++) { if (i) s += ","; s += String(sets[id].p[i]); }
  s += "]}"; sendJson(s);
}
void handleSetWrite() {             // POST id= index= value= : офлайн-редагування сету
  int id = server.arg("id").toInt(), idx = server.arg("index").toInt(), val = server.arg("value").toInt();
  if (id < 0 || id >= SETS_N || !sets[id].used || idx < 0 || idx >= 60) { sendJson("{\"result\":false}"); return; }
  sets[id].p[idx] = (uint8_t)constrain(val, 0, 255); saveSets();
  sendJson("{\"result\":true}");
}
void handleSetApply() {             // POST id= : застосувати сет до частотника (лише у стоп-режимі)
  int id = server.arg("id").toInt();
  if (id < 0 || id >= SETS_N || !sets[id].used) { sendJson("{\"result\":false}"); return; }
  if (!(regv[0x26][0] & 0x20)) { sendJson("{\"result\":false,\"error\":\"running\"}"); return; }  // standBy потрібен
  int changed = 0, totalSteps = 0;
  for (int i = 0; i < 60 && totalSteps < 700; i++) {
    uint8_t cur; if (!readMem(i, &cur)) continue;
    uint8_t tgt = sets[id].p[i];
    int guard = 0; bool moved = false;
    while (cur != tgt && guard < 120 && totalSteps < 700) {
      j12send(cur < tgt ? 0x32 : 0x33, 0, 0, (uint8_t)i); delay(60); totalSteps++; guard++;
      uint8_t nv; if (!readMem(i, &nv) || nv == cur) break;   // уперлись у межу — припиняємо
      cur = nv; moved = true;
    }
    if (moved) changed++;
  }
  sendJson("{\"result\":true,\"changed\":" + String(changed) + ",\"steps\":" + String(totalSteps) + "}");
}

// ---------------- дані насоса ----------------
int parseFloats(const String& csv, float* out, int maxn) {
  int n = 0, start = 0;
  while (start <= (int)csv.length() && n < maxn) {
    int comma = csv.indexOf(',', start);
    String tok = (comma < 0) ? csv.substring(start) : csv.substring(start, comma);
    tok.trim();
    if (tok.length()) out[n++] = tok.toFloat();
    if (comma < 0) break;
    start = comma + 1;
  }
  return n;
}
void handleGetPump() {
  String s = "{\"depth\":" + String(pump.depth, 2) + ",\"fn\":" + String(pump.fn, 1);
  s += ",\"qunit\":" + String(pump.qunit) + ",\"npts\":" + String(pump.npts);
  s += ",\"q\":[";  for (int i = 0; i < pump.npts; i++) { if (i) s += ","; s += String(pump.q[i], 3); }
  s += "],\"h\":["; for (int i = 0; i < pump.npts; i++) { if (i) s += ","; s += String(pump.h[i], 2); }
  s += "]}";
  sendJson(s);
}
void handleSetPump() {                 // POST depth= fn= qunit= q=(csv, л/хв) h=(csv, м)
  pump.depth = server.arg("depth").toFloat();
  float fn = server.arg("fn").toFloat(); pump.fn = (fn > 0) ? fn : 50;
  pump.qunit = (uint8_t)server.arg("qunit").toInt();
  float q[PUMP_PTS], h[PUMP_PTS];
  int nq = parseFloats(server.arg("q"), q, PUMP_PTS);
  int nh = parseFloats(server.arg("h"), h, PUMP_PTS);
  int n = nq < nh ? nq : nh;
  pump.npts = (uint8_t)n;
  for (int i = 0; i < n; i++) { pump.q[i] = q[i]; pump.h[i] = h[i]; }
  savePump();
  sendJson("{\"result\":true,\"npts\":" + String(n) + "}");
}

// ---------------- MQTT ----------------
// Теми budynok/sirio/: online (LWT, retained), state (retained, той самий JSON, що
// /ajax/get-registers?key=001), tele (раз на 5 с), event:
//   {"type":"state","item":"pump","on":true,"age_s":1.0} - мотор запустився/зупинився;
//   {"type":"alarm","code":3,"count":5} - лічильник аварії E3 зріс (count - новий).
// У tele "tl":{"pump":[on, age_s]} - звірка стану (сервер Budynok веде хронологію).
WiFiClient mqNet;
PubSubClient mqtt(mqNet);
uint32_t mqLastTry = 0, mqBackoff = 5000, mqLastTele = 0, mqLastState = 0;
bool mqWasConnected = false;
// Насос (мотор) для хронології: стан, момент зміни, очікування підтвердження (1 с).
bool pumpOn = false, pumpKnown = false;
uint32_t pumpChangedMs = 0, pumpPendingMs = 0;
const uint32_t PUMP_DEBOUNCE_MS = 1000;
#define EV_OUTBOX 8
struct MqEvent { uint8_t kind; uint8_t code; uint8_t count; bool on; uint32_t ms; };  // kind 0 = насос, 1 = аварія
MqEvent evq[EV_OUTBOX]; uint8_t evHead = 0, evCount = 0;
uint8_t elogBase[14]; bool elogValid = false;

void queueEvent(const MqEvent& e) {
  evq[evHead] = e; evHead = (evHead + 1) % EV_OUTBOX;
  if (evCount < EV_OUTBOX) evCount++;
}

String mqTopic(const char* leaf) { return String("budynok/sirio/") + leaf; }

void pumpTrack() {                    // кожні 500 мс після опитування ATmega
  if (!atmegaOk) return;
  bool al = alarmOn();
  if (al && !alarmPrev) alarmRiseMs = millis() ? millis() : 1;
  alarmPrev = al;
  bool raw = motorRun();
  uint32_t now = millis();
  if (raw == pumpOn) { pumpPendingMs = 0; pumpKnown = true; return; }
  if (!pumpPendingMs) { pumpPendingMs = now ? now : 1; return; }
  if (now - pumpPendingMs < PUMP_DEBOUNCE_MS) return;
  pumpOn = raw; pumpKnown = true; pumpChangedMs = pumpPendingMs; pumpPendingMs = 0;
  MqEvent e = {0, 0, 0, raw, pumpChangedMs}; queueEvent(e);
  mqLastTele = 0;                     // і tele одразу
}

void alarmTrack() {                   // після pollSlow (лічильники аварій)
  if (!elogComplete) return;          // неповний знімок - не порівнюємо (хибна "аварія")
  if (!elogValid) { memcpy(elogBase, elog, 14); elogValid = true; return; }
  for (uint8_t i = 0; i < 14; i++) {
    if (elog[i] > elogBase[i]) { MqEvent e = {1, i, elog[i], false, millis()}; queueEvent(e); lastErr = i; lastErrMs = millis(); }
    elogBase[i] = elog[i];
  }
}

// ---------------- облік води ----------------
// Насос стоїть: витрата = спад об'єму води в баку (закон Бойля) за тиском, що встоявся.
// Короткий пуск (циклування): витрата під час роботи = темп попередньої паузи; цикл
// водночас навчає ефективну глибину (крива насоса має дати стільки ж, скільки прийняв бак).
// Довга робота (>60 с, великий розбір): витрата = паспортна крива Q(f, глибина + тиск).
// Тиск на датчику під час роботи завищений тертям у трубах, тому бак міряємо лише після
// заспокоєння (WSETTLE_MS після зупинки).
const uint32_t WSETTLE_MS = 10000, WLONG_MS = 60000;
double waterL = 0;                     // л від старту модуля (сервер рахує прирости)
float qRate = 0, flowNow = 0;          // л/хв: темп останньої паузи; поточна оцінка
uint8_t wst = 0;                       // 0 = пауза, 1 = робота, 2 = заспокоєння
bool wInit = false;
uint32_t wLastMs = 0, offStartMs = 0, runStartMs = 0, stopMs = 0;
float vwPrevRun = 0, dvEma = 0;        // л, л/хв: темп наповнення бака під час роботи (згладжений)
float vwRef = 0, offStartVw = 0, vwStart = 0;
double curveL = 0, addedRunL = 0;
#define WS_N 140
struct WSample { uint8_t f, p; uint16_t dt; };
WSample wsmp[WS_N]; uint8_t wsN = 0;

float vwOf(float pBar) {               // вода в баку при тиску pBar (надлишковий), л
  if (pBar <= wat.pre) return 0;
  return wat.tankL * (1.0f - (wat.pre + 1.013f) / (pBar + 1.013f));
}
bool curveOk() { return pump.npts >= 2 && pump.fn > 0; }
// v2.7: навчена ефективна глибина (з наповнення бака) - головна, щойно набралось
// WLEARN_MIN замірів; ручна (вкладка «Насос») - лише стартова, поки навченої нема.
// Ручні 30 м при уставці 6 бар і fmax 45 Гц давали за кривою нуль подачі.
const uint16_t WLEARN_MIN = 5;
bool depthLearned() { return !isnan(wat.depthEff) && wat.learnN >= WLEARN_MIN; }
float depthUsed() {
  if (depthLearned()) return wat.depthEff;
  if (pump.depth != 0) return pump.depth;
  return isnan(wat.depthEff) ? 10.0f : wat.depthEff;
}
float qCurve(float f, float head) {    // л/хв за кривою, масштабованою законами подібності
  if (!curveOk() || f <= 0) return 0;
  float k = f / pump.fn, h0 = pump.h[0] * k * k;
  if (head >= h0) return 0;
  for (int i = 1; i < pump.npts; i++) {
    float hi = pump.h[i] * k * k, hp = pump.h[i - 1] * k * k;
    if (head >= hi) { float t = (hp - head) / ((hp - hi) != 0 ? (hp - hi) : 1); return (pump.q[i - 1] + t * (pump.q[i] - pump.q[i - 1])) * k; }
  }
  return pump.q[pump.npts - 1] * k;
}
double curveVol(float depth) {         // л за записаний пуск за кривою при заданій глибині
  double v = 0;
  for (int i = 0; i < wsN; i++) v += qCurve(wsmp[i].f, depth + wsmp[i].p / 10.0f * 10.197f) * wsmp[i].dt / 60000.0;
  return v;
}
void waterLearn(double pumped) {       // підібрати глибину, за якої крива дає pumped
  if (!curveOk() || wsN < 6 || pumped < 0.8) return;
  float lo = -30, hi = 150;
  if (curveVol(lo) < pumped || curveVol(hi) > pumped) return;   // поза межами - не вчимося
  for (int it = 0; it < 30; it++) { float mid = (lo + hi) / 2; if (curveVol(mid) > pumped) lo = mid; else hi = mid; }
  float d = (lo + hi) / 2;
  wat.depthEff = isnan(wat.depthEff) ? d : wat.depthEff * 0.8f + d * 0.2f;
  wat.learnN++;
  if (wat.learnN <= 3 || wat.learnN % 20 == 0) saveWater();       // рідко пишемо флеш
}
void waterTick() {                     // після кожного pollStatus (~500 мс)
  if (!atmegaOk) return;
  uint32_t now = millis();
  float P = regv[0x21][2] / 10.0f; uint8_t f = regv[0x22][2]; bool run = motorRun();
  float vw = vwOf(P);
  if (!wInit) { wInit = true; wLastMs = now; vwRef = offStartVw = vw; offStartMs = now; wst = run ? 1 : 0; runStartMs = now; return; }
  uint32_t dt = now - wLastMs; wLastMs = now;
  if (dt > 5000) dt = 5000;            // після затримки зв'язку не екстраполюємо довго
  if (wst == 0) {
    if (run) { wst = 1; runStartMs = now; vwStart = vwRef; curveL = 0; addedRunL = 0; wsN = 0; vwPrevRun = vw; dvEma = 0; }
    else {
      if (vw < vwRef) { waterL += vwRef - vw; vwRef = vw; }
      if (now - offStartMs >= 20000) qRate = (offStartVw - vwRef) / ((now - offStartMs) / 60000.0f);
      flowNow = qRate;
      return;
    }
  }
  float qc = qCurve(f, depthUsed() + P * 10.197f);
  if (wst == 1) {
    curveL += qc * dt / 60000.0;
    if (wsN < WS_N) { wsmp[wsN].f = f; wsmp[wsN].p = regv[0x21][2]; wsmp[wsN].dt = (uint16_t)dt; wsN++; }
    double add = (now - runStartMs > WLONG_MS && curveOk()) ? qc * dt / 60000.0 : qRate * dt / 60000.0;
    waterL += add; addedRunL += add;
    // Показ витрати (споживання): подача за кривою мінус наповнення бака. Похідну
    // об'єму згладжуємо (~4 с) - зсув датчика тиску на роботі в похідній зникає.
    if (dt > 0) {
      float dv = (vw - vwPrevRun) / (dt / 60000.0f);
      float a = dt / 4000.0f; if (a > 1) a = 1;
      dvEma += (dv - dvEma) * a;
    }
    vwPrevRun = vw;
    if (curveOk() && now - runStartMs > 3000) {
      float c = qc - dvEma;
      if (c < 0) c = 0;
      if (c > qc) c = qc;
      flowNow = c;
    } else {
      flowNow = qRate;
    }
    if (!run) { wst = 2; stopMs = now; }
    return;
  }
  // wst == 2: заспокоєння після зупинки
  if (run) { wst = 1; return; }                       // перезапуск - той самий пуск
  double add = qRate * dt / 60000.0; waterL += add; addedRunL += add; flowNow = qRate;
  if (now - stopMs < WSETTLE_MS) return;
  float vwSet = vw;
  uint32_t runMs = stopMs - runStartMs;
  if (runMs > WLONG_MS && curveOk()) {                // довгий пуск: споживання = подача - приріст у баку
    double cons = curveL - (vwSet - vwStart) + qRate * (now - stopMs) / 60000.0;
    if (cons < 0) cons = 0;
    waterL += cons - addedRunL;
  } else {
    double pumped = (vwSet - vwStart) + qRate * (now - runStartMs) / 60000.0;
    waterLearn(pumped);
  }
  wst = 0; vwRef = offStartVw = vwSet; offStartMs = now;
}
void handleWater() {                   // GET - стан/налаштування; POST tankL= pre= [relearn=1]
  if (server.method() == HTTP_POST) {
    if (server.hasArg("tankL")) { float v = server.arg("tankL").toFloat(); if (v > 0 && v < 2000) wat.tankL = v; }
    if (server.hasArg("pre")) { float v = server.arg("pre").toFloat(); if (v >= 0 && v < 10) wat.pre = v; }
    if (server.arg("relearn") == "1") { wat.depthEff = NAN; wat.learnN = 0; }
    saveWater();
  }
  String s = "{\"tankL\":" + String(wat.tankL, 1) + ",\"pre\":" + String(wat.pre, 2);
  s += ",\"depthEff\":" + (isnan(wat.depthEff) ? String("null") : String(wat.depthEff, 1));
  s += ",\"learnN\":" + String(wat.learnN) + ",\"depthUsed\":" + String(depthUsed(), 1);
  s += ",\"depthManual\":" + String(pump.depth != 0 ? "true" : "false");
  s += ",\"depthSrc\":\"" + String(depthLearned() ? "learned" : (pump.depth != 0 ? "manual" : "default")) + "\"";
  s += ",\"flowLpm\":" + String(flowNow, 2) + ",\"qRate\":" + String(qRate, 2);
  s += ",\"waterL\":" + String(waterL, 2) + ",\"state\":" + String(wst) + ",\"curve\":" + String(curveOk() ? "true" : "false") + "}";
  sendJson(s);
}

String buildTeleJson() {
  uint32_t now = millis();
  String s = "{\"atmega_ok\":" + String(atmegaOk ? 1 : 0);
  s += ",\"motor_on\":" + String(motorRun() ? 1 : 0);
  s += ",\"alarm\":" + String(alarmOn() ? 1 : 0) + ",\"err\":" + String(errNumber());
  s += ",\"stand_by\":" + String((regv[0x26][0] & 0x20) ? 1 : 0);
  s += ",\"amp\":" + String(regv[0x23][2] / 10.0f, 1);
  s += ",\"amp_max\":" + String(regv[0x23][1] / 10.0f, 1);
  s += ",\"volt\":" + String(voltV()) + ",\"freq\":" + String(regv[0x22][2]) + ",\"press\":" + String(regv[0x21][2] / 10.0f, 1);
  s += ",\"temp\":" + String(regv[0x25][2]);
  s += ",\"temp_igbt\":" + String(regv[0x25][1]);
  s += ",\"flow\":" + String(flowNow, 2) + ",\"water_l\":" + String(waterL, 2);
  s += ",\"h_on\":" + String(be(0x45));
  s += ",\"h_run\":" + String(be(0x46));
  s += ",\"starts\":" + String(be(0x47));
  if (elogValid) {
    s += ",\"e\":[";
    for (int i = 0; i < 14; i++) { if (i) s += ","; s += String(elog[i]); }
    s += "]";
  }
  if (pumpKnown) s += ",\"tl\":{\"pump\":[" + String(pumpOn ? 1 : 0) + "," + String((now - pumpChangedMs) / 1000.0f, 1) + "]}";
  s += ",\"rssi\":" + String(WiFi.RSSI());
  s += ",\"uptime\":" + String(now / 1000);
  s += "}";
  return s;
}

void drainEvents() {
  while (evCount && mqtt.connected()) {
    const MqEvent& e = evq[(evHead + EV_OUTBOX - evCount) % EV_OUTBOX];
    String s;
    if (e.kind == 0)
      s = "{\"type\":\"state\",\"item\":\"pump\",\"on\":" + String(e.on ? "true" : "false") +
          ",\"age_s\":" + String((millis() - e.ms) / 1000.0f, 1) + "}";
    else
      s = "{\"type\":\"alarm\",\"code\":" + String(e.code) + ",\"count\":" + String(e.count) + "}";
    if (!mqtt.publish(mqTopic("event").c_str(), s.c_str(), false)) break;
    evCount--;
  }
}

void mqttService() {
  if (!mq.enabled || !mq.host[0] || WiFi.status() != WL_CONNECTED) {
    if (mqtt.connected()) mqtt.disconnect();
    mqWasConnected = false;
    return;
  }
  uint32_t now = millis();
  if (!mqtt.connected()) {
    mqWasConnected = false;
    if (mqLastTry && now - mqLastTry < mqBackoff) return;
    mqLastTry = now ? now : 1;
    mqtt.setServer(mq.host, mq.port);
    String cid = "sirio-" + String(ESP.getChipId(), HEX);
    if (mqtt.connect(cid.c_str(), mq.user, mq.pass, mqTopic("online").c_str(), 1, true, "0")) {
      mqBackoff = 5000;
      mqtt.publish(mqTopic("online").c_str(), "1", true);
      mqLastTele = mqLastState = 0;
    } else {
      mqBackoff = mqBackoff < 60000 ? mqBackoff * 2 : 60000;
      return;
    }
  }
  mqWasConnected = true;
  mqtt.loop();
  drainEvents();
  if (!atmegaOk) return;              // без живих даних частотника стан не публікуємо
  // v2.6: поки мотор крутиться або є аварія - щосекунди, у простої - як раніше
  // (tele 5 с, state 10 с). Зміна мотора/аварії або тиску на >=0.2 бар - одразу.
  bool busy = motorRun() || alarmOn();
  static int8_t mqPrevMotor = -1, mqPrevAlarm = -1;
  static int16_t mqPrevPress = -100;
  int16_t pr = regv[0x21][2];
  if ((int8_t)motorRun() != mqPrevMotor || (int8_t)alarmOn() != mqPrevAlarm || abs(pr - mqPrevPress) >= 2) {
    mqPrevMotor = motorRun(); mqPrevAlarm = alarmOn(); mqPrevPress = pr;
    mqLastTele = mqLastState = 0;
  }
  uint32_t teleMs = busy ? 1000 : 5000, stateMs = busy ? 1000 : 10000;
  if (!mqLastTele || now - mqLastTele >= teleMs) {
    mqLastTele = now ? now : 1;
    mqtt.publish(mqTopic("tele").c_str(), buildTeleJson().c_str(), false);
  }
  if (!mqLastState || now - mqLastState >= stateMs) {
    mqLastState = now ? now : 1;
    mqtt.publish(mqTopic("state").c_str(), buildStatusJson().c_str(), true);
  }
}

void handleMqtt() {                   // GET - налаштування; POST - зберегти
  if (server.method() == HTTP_POST && server.hasArg("enabled")) {
    mq.enabled = server.arg("enabled").toInt() ? 1 : 0;
    strlcpy(mq.host, server.arg("host").c_str(), sizeof(mq.host));
    long port = server.arg("port").toInt(); mq.port = (port > 0 && port < 65536) ? port : 1883;
    strlcpy(mq.user, server.arg("user").c_str(), sizeof(mq.user));
    if (server.hasArg("pass")) strlcpy(mq.pass, server.arg("pass").c_str(), sizeof(mq.pass));
    saveMqttCfg();
    if (mqtt.connected()) mqtt.disconnect();
    mqLastTry = 0; mqBackoff = 5000;
  }
  String s = "{\"enabled\":" + String(mq.enabled) + ",\"host\":\"" + String(mq.host) + "\"";
  s += ",\"port\":" + String(mq.port) + ",\"user\":\"" + String(mq.user) + "\"";
  s += ",\"passSet\":" + String(mq.pass[0] ? "true" : "false");
  s += ",\"connected\":" + String(mqtt.connected() ? "true" : "false") + "}";
  sendJson(s);
}

void handleLogin() {
  loggedIn = (server.arg("pin") == cfg.pin);
  sendJson(String("{\"logged\":") + (loggedIn ? "true" : "false") + "}");
}

String encStr(uint8_t e) { return (e == ENC_TYPE_NONE) ? "NONE" : "WPA2_PSK"; }

void handleGetNetworks() {
  int n = WiFi.scanNetworks();
  String s = "{\"result\":true,\"connected\":";
  s += (WiFi.status() == WL_CONNECTED) ? "true" : "false";
  s += ",\"network\":\"" + (WiFi.isConnected() ? WiFi.SSID() : String("")) + "\"";
  s += ",\"available\":{\"network\":[";
  for (int i = 0; i < n; i++) {
    if (i) s += ",";
    s += "[false,\"" + String(i + 1) + "\",\"" + WiFi.SSID(i) + "\",\"" + String(WiFi.RSSI(i)) + "\",\"" + encStr(WiFi.encryptionType(i)) + "\"]";
  }
  s += "]}}";
  WiFi.scanDelete();
  sendJson(s);
}

void applyWifi() {
  WiFi.mode(WIFI_AP_STA);
  if (!cfg.dhcp && cfg.ip) WiFi.config(IPAddress(cfg.ip), IPAddress(cfg.gw), IPAddress(cfg.mask));
  else WiFi.config(0U, 0U, 0U);
  if (cfg.ssid[0]) WiFi.begin(cfg.ssid, cfg.pass);
}

void handleConnect() {
  strlcpy(cfg.ssid, server.arg("network").c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, server.arg("password").c_str(), sizeof(cfg.pass));
  saveCfg();
  applyWifi();
  uint32_t end = millis() + 8000;
  while (WiFi.status() != WL_CONNECTED && (int32_t)(millis() - end) < 0) { delay(100); yield(); }
  sendJson(String("{\"connected\":") + (WiFi.status() == WL_CONNECTED ? "true" : "false") + "}");
}

void handleGetDhcp() {
  if (server.method() == HTTP_POST && server.hasArg("dhcpEnabled")) {
    cfg.dhcp = server.arg("dhcpEnabled").toInt() ? 1 : 0;
    IPAddress ip, mask, gw;
    ip.fromString(server.arg("staticIp")); mask.fromString(server.arg("staticMask")); gw.fromString(server.arg("staticGw"));
    cfg.ip = ip.v4(); cfg.mask = mask.v4(); cfg.gw = gw.v4();
    saveCfg(); applyWifi();
  }
  IPAddress ip(cfg.ip), mask(cfg.mask), gw(cfg.gw);
  String s = "{\"dhcpEnabled\":" + String(cfg.dhcp);
  s += ",\"staticIp\":\"" + (cfg.ip ? ip.toString() : "0.0.0.0") + "\"";
  s += ",\"staticMask\":\"" + (cfg.mask ? mask.toString() : "0.0.0.0") + "\"";
  s += ",\"staticGw\":\"" + (cfg.gw ? gw.toString() : "0.0.0.0") + "\"}";
  sendJson(s);
}

void handleGetStatusNet() {
  bool conn = WiFi.status() == WL_CONNECTED;
  String s = "{\"status\":5,\"apConnected\":0,\"connected\":" + String(conn ? "true" : "false");
  s += ",\"network\":\"" + (conn ? WiFi.SSID() : String("")) + "\"";
  s += ",\"rssi\":" + String(conn ? WiFi.RSSI() : 0);
  s += ",\"currentIp\":\"" + WiFi.localIP().toString() + "\"";
  s += ",\"currentGw\":\"" + WiFi.gatewayIP().toString() + "\"";
  s += ",\"currentMask\":\"" + WiFi.subnetMask().toString() + "\"";
  s += ",\"fwVer\":\"" + String(FWVER) + "\"}";
  sendJson(s);
}

void handleRoot() {
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(200, "text/html", (PGM_P)INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
}

void setup() {
  EEPROM.begin(1024);
  loadCfg();
  loadPump();
  loadMqttCfg();
  loadWater();
  J12.begin(ATMEGA_BAUD);
  memset(regv, 0, sizeof(regv)); memset(elog, 0, sizeof(elog));

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);   // без модемного сну — інакше STA присипляє радіо й AP мляво видає IP
  WiFi.setOutputPower(20.5);            // максимальна потужність передавача
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  String ap = "Sirio-" + String(ESP.getChipId(), HEX);
  WiFi.softAP(ap.c_str(), AP_PASS, 1, false, 4);   // канал 1, не прихована, до 4 клієнтів
  applyWifi();

  server.on("/", handleRoot);
  server.on("/index.html", handleRoot);
  server.on("/ajax/get-registers", handleGetRegisters);
  server.on("/ajax/set-registers", handleSetRegisters);
  server.on("/ajax/login", handleLogin);
  server.on("/ajax/get-networks", handleGetNetworks);
  server.on("/ajax/connect", handleConnect);
  server.on("/ajax/get-dhcp", handleGetDhcp);
  server.on("/ajax/get-status", handleGetStatusNet);
  server.on("/ajax/peek", handlePeek);
  server.on("/ajax/raw", handleRaw);
  server.on("/ajax/water", handleWater);
  server.on("/ajax/sets", handleSets);
  server.on("/ajax/set-create", handleSetCreate);
  server.on("/ajax/set-rename", handleSetRename);
  server.on("/ajax/set-delete", handleSetDelete);
  server.on("/ajax/set-read", handleSetRead);
  server.on("/ajax/set-write", handleSetWrite);
  server.on("/ajax/set-apply", handleSetApply);
  server.on("/ajax/get-pump", handleGetPump);
  server.on("/ajax/set-pump", handleSetPump);
  server.on("/ajax/mqtt", handleMqtt);
  httpUpdater.setup(&server, "/update", "admin", cfg.pin);
  server.begin();
  mqtt.setBufferSize(1200);           // state ~700 Б
  mqtt.setKeepAlive(15);              // брокер помітить зникнення за ~22 с (LWT)
  mqtt.setSocketTimeout(3);
  mqNet.setTimeout(3000);
}

uint32_t lastPoll = 0, lastSlow = 0;
void loop() {
  server.handleClient();
  uint32_t now = millis();
  if (now - lastPoll >= 500) { lastPoll = now; pollStatus(); pumpTrack(); waterTick(); }
  if (atmegaOk && now - lastSlow >= 5000) { lastSlow = now; pollSlow(); alarmTrack(); }
  mqttService();
}
