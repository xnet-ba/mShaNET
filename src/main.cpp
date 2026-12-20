// mShaNET v3 — off-grid / wilderness realtime chat na ESP8266 (WiFi AP + WebSocket)
// Features: sobe, presence, SOS 2.0 (tipovi, alarm, preuzimanje), prozivka (roll call),
// status tabla, brze fraze/@all, waypointi + distanca/azimut, perzistentna istorija (200),
// realni timestamp sa telefona, export, LED signalizacija, opcioni battery monitor (A0).
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Updater.h>

// ---------------- Konfiguracija ----------------
static const char*    AP_SSID        = "mShaNET";
static const char*    AP_PASS        = "mShaN3T2026";
static const uint8_t  AP_CHANNEL     = 1;
static const uint8_t  AP_MAX_CLIENTS = 6;
static const uint16_t HTTP_PORT      = 80;
static const uint16_t WS_PORT        = 81;

static const uint8_t  MAX_MSGS    = 40;   // poruka u RAM-u (zadnjih N)
static const uint16_t MAX_STORE   = 400;  // poruka na flešu (ring, /chat.dat)
static const uint8_t  NICK_MAX    = 18;   // bajtova (UTF-8)
static const uint8_t  TEXT_BYTES  = 180;  // bajtova (UTF-8)
static const uint8_t  STATUS_BYTES = 24;
static const uint8_t  WP_NAME     = 24;
static const uint8_t  MAX_STATUS  = 16;
static const uint8_t  MAX_WP      = 20;

static const uint8_t  ROOM_COUNT = 3;
static const char* ROOM_IDS[ROOM_COUNT]    = {"opsti", "teren", "hitno"};
static const char* ROOM_LABELS[ROOM_COUNT] = {"Opšti", "Teren", "Hitno"};

static const uint32_t STORE_MAGIC     = 0x4D534833UL; // "MSH3"
static const uint32_t STATUS_MAGIC    = 0x53544154UL; // "STAT"
static const uint32_t WP_MAGIC        = 0x57504E54UL; // "WPNT"
static const uint32_t CONFIG_MAGIC    = 0x43464731UL; // "CFG1" (stari format: samo PIN)
static const uint32_t CONFIG_MAGIC_V2 = 0x43464732UL; // "CFG2" (PIN + AP šifra)
static const uint8_t  PIN_MAX         = 8;
static const uint8_t  AP_PASS_MAX     = 32;
static const char*    DEFAULT_ADMIN_PIN = "1234";
static const uint32_t SAVE_IDLE_MS = 15000UL;
static const uint32_t STALE_MS     = 90000UL;
static const uint32_t MIN_MSG_GAP  = 180UL;
static const uint32_t SOS_TIMEOUT_MS = 30UL * 60UL * 1000UL;

// LED na NodeMCU (D4 / GPIO2, aktivan LOW)
#ifndef LED_BUILTIN
#define LED_BUILTIN 2
#endif
static const uint8_t LED_PIN = LED_BUILTIN;
static const bool LED_ACTIVE_LOW = true;

// Battery monitor (opciono): baterija -> razdjelnik -> A0
// Uključi tek kad povežeš bateriju na A0 preko otpornika; podesi BATTERY_SCALE.
static const bool  BATTERY_ENABLED = false;
static const float BATTERY_SCALE   = 1.0f;   // npr. (R1+R2)/R2 ako je eksterni razdjelnik
static const float BATTERY_FULL_V  = 4.2f;   // 1S Li-ion
static const float BATTERY_EMPTY_V = 3.3f;
static const float BATTERY_LOW_V   = 3.55f;

// ---------------- Tipovi ----------------
enum SosType : uint8_t { SOS_NONE = 0, SOS_HELP = 1, SOS_INJURED = 2, SOS_FIRE = 3, SOS_LOST = 4 };

static const char* sosTypeCode(uint8_t t) {
  switch (t) {
    case SOS_HELP:    return "pomoc";
    case SOS_INJURED: return "ozlijedjen";
    case SOS_FIRE:    return "vatra";
    case SOS_LOST:    return "izgubljen";
    default:          return "";
  }
}
static uint8_t sosTypeFromCode(const char* s) {
  if (!s) return SOS_NONE;
  if (!strcmp(s, "pomoc")) return SOS_HELP;
  if (!strcmp(s, "ozlijedjen")) return SOS_INJURED;
  if (!strcmp(s, "vatra")) return SOS_FIRE;
  if (!strcmp(s, "izgubljen")) return SOS_LOST;
  return SOS_NONE;
}

struct ChatMsg {
  uint32_t id;
  uint32_t tsEpoch;   // epoch sekunde (ako je sat sinhronizovan), inače 0
  uint32_t createdMs; // millis() kad je primljena
  uint32_t replyTo;   // 0 ili id poruke na koju se odgovara
  uint8_t  room;
  uint8_t  sos;       // 0 ili SosType
  char     nick[NICK_MAX + 2];
  char     to[NICK_MAX + 2]; // "" = javna poruka; inače nick primaoca (DM)
  char     text[TEXT_BYTES + 2];
};

struct StoreHeader {
  uint32_t magic;
  uint32_t nextId;
  uint16_t head;
  uint16_t count;
  uint32_t reserved;
};

struct StoreRec {
  uint32_t id;
  uint32_t ts;
  uint32_t replyTo;
  uint8_t  room;
  uint8_t  sos;
  char     nick[NICK_MAX + 2];
  char     to[NICK_MAX + 2];
  char     text[TEXT_BYTES + 2];
};

struct AdminConfig {
  uint32_t magic;
  char     pin[PIN_MAX + 2];
  char     apPass[AP_PASS_MAX + 2];
};

struct AdminConfigLegacy { // v1 format na flešu (samo PIN)
  uint32_t magic;
  char     pin[PIN_MAX + 2];
};

struct StatusEntry {
  uint8_t  used;
  char     nick[NICK_MAX + 2];
  char     text[STATUS_BYTES + 2];
  uint32_t updatedMs;
  uint32_t epoch;
};

struct StatusHeader {
  uint32_t magic;
  uint32_t reserved;
};

struct Waypoint {
  uint8_t  used;
  uint16_t id;
  int32_t  latE6;
  int32_t  lonE6;
  char     name[WP_NAME + 2];
  char     by[NICK_MAX + 2];
};

struct WpHeader {
  uint32_t magic;
  uint16_t nextId;
  uint16_t reserved;
};

struct RollResp {
  char     nick[NICK_MAX + 2];
  int8_t   ok;   // -1 = nije odgovorio, 0 = treba pomoć, 1 = OK
  uint16_t ms;   // sekunde od početka
};

static const uint8_t WS_SLOTS = WEBSOCKETS_SERVER_CLIENT_MAX;
struct WsClient {
  bool     active;
  bool     hasHello;
  bool     isAdmin;
  uint8_t  authFails;
  uint32_t authBlockUntil;
  char     nick[NICK_MAX + 2];
  uint8_t  room;
  uint32_t lastSeen;
  uint32_t lastMsgAt;
};

struct SosState {
  bool     active;
  uint32_t id;
  uint8_t  type;
  char     by[NICK_MAX + 2];
  char     text[TEXT_BYTES + 2];
  uint32_t startedMs;
  uint32_t epoch;
  uint8_t  ackCount;
  char     acks[4][NICK_MAX + 2];
};

// ---------------- Globalno stanje ----------------
static ChatMsg  msgs[MAX_MSGS];
static uint8_t  msgHead  = 0;
static uint8_t  msgCount = 0;
static uint32_t nextId   = 1;

static StoreHeader storeHdr;
static uint16_t storeHead   = 0;
static uint16_t storeCount  = 0;
static uint32_t lastSavedId = 0;
static uint32_t storeFirstId = 0;

static bool     storeDirty   = false;
static uint32_t storeDirtyAt = 0;

static WsClient clients[WS_SLOTS];

static StatusEntry statuses[MAX_STATUS];
static Waypoint    wps[MAX_WP];
static uint16_t    nextWpId = 1;

static bool     clockSynced = false;
static uint32_t clockEpoch  = 0;
static uint32_t clockMillis = 0;

static SosState sos;

static bool     rollActive = false;
static bool     rollFinished = false;
static uint32_t rollId = 0;
static char     rollBy[NICK_MAX + 2];
static uint32_t rollStartMs = 0;
static uint32_t rollDurationMs = 120000UL;
static RollResp rollResps[WS_SLOTS];
static uint8_t  rollCount = 0;

static uint32_t ledPulseUntil = 0;

static AdminConfig adminCfg;
static char apPassword[AP_PASS_MAX + 2]; // aktivna AP šifra (default AP_PASS, mijenja admin)
static uint32_t apApplyAt = 0;           // odgođena primjena nove AP šifre
static bool otaAuthorized = false;
static bool otaFailed = false;
static bool otaOk = false;
static uint32_t otaRebootAt = 0;

static ESP8266WebServer  server(HTTP_PORT);
static WebSocketsServer  webSocket(WS_PORT);

// ---------------- Pomoćne funkcije ----------------
static int roomFromId(const char* s) {
  if (!s) return -1;
  for (uint8_t i = 0; i < ROOM_COUNT; i++) if (strcmp(s, ROOM_IDS[i]) == 0) return (int)i;
  return -1;
}

static void utf8Copy(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  dst[0] = 0;
  if (!src) return;
  size_t max = dstSize - 1;
  size_t len = strlen(src);
  if (len <= max) { memcpy(dst, src, len + 1); return; }
  size_t cut = max;
  while (cut > 0 && (((uint8_t)src[cut]) & 0xC0) == 0x80) cut--;
  memcpy(dst, src, cut);
  dst[cut] = 0;
}

static void syncClock(double nowMs) {
  if (nowMs > 1704067200000.0 && nowMs < 4102444800000.0) {
    clockEpoch  = (uint32_t)(nowMs / 1000.0);
    clockMillis = millis();
    clockSynced = true;
  }
}
static uint32_t nowEpoch() {
  if (!clockSynced) return 0;
  return clockEpoch + (uint32_t)((millis() - clockMillis) / 1000UL);
}

static void ledPulse(uint32_t ms) {
  uint32_t until = millis() + ms;
  if ((int32_t)(until - ledPulseUntil) > 0) ledPulseUntil = until;
}
static void ledWrite(bool on) {
  digitalWrite(LED_PIN, LED_ACTIVE_LOW ? (on ? LOW : HIGH) : (on ? HIGH : LOW));
}
static void ledUpdate() {
  uint32_t now = millis();
  bool on = false;
  if (sos.active && sos.ackCount == 0) on = ((now / 120UL) & 1UL) != 0;
  else if (rollActive)                 on = ((now / 320UL) & 1UL) != 0;
  else if ((int32_t)(now - ledPulseUntil) < 0) on = true;
  ledWrite(on);
}

static bool batteryRead(float& volts, uint8_t& pct) {
  if (!BATTERY_ENABLED) return false;
  int raw = analogRead(A0);
  volts = ((float)raw) * (3.3f / 1024.0f) * BATTERY_SCALE;
  float p = (volts - BATTERY_EMPTY_V) / (BATTERY_FULL_V - BATTERY_EMPTY_V) * 100.0f;
  if (p < 0) p = 0;
  if (p > 100) p = 100;
  pct = (uint8_t)(p + 0.5f);
  return true;
}

// ---------------- Ring buffer poruka (RAM) ----------------
static const ChatMsg* getMsg(uint8_t i) {
  return &msgs[(msgHead + i) % MAX_MSGS];
}

static void addMsg(const ChatMsg& m) {
  uint8_t idx;
  if (msgCount < MAX_MSGS) {
    idx = (uint8_t)((msgHead + msgCount) % MAX_MSGS);
    msgCount++;
  } else {
    idx = msgHead;
    msgHead = (uint8_t)((msgHead + 1) % MAX_MSGS);
  }
  msgs[idx] = m;
  storeDirty   = true;
  storeDirtyAt = millis();
}

// ---------------- Perzistencija poruka (/chat.dat ring od 200) ----------------
static uint32_t storeSlotOffset(uint16_t idx) {
  return (uint32_t)sizeof(StoreHeader) + (uint32_t)idx * (uint32_t)sizeof(StoreRec);
}

static void saveStore() {
  storeDirty = false;
  bool created = false;
  File f = LittleFS.open("/chat.dat", "r+");
  if (!f) {
    f = LittleFS.open("/chat.dat", "w+");
    if (!f) { Serial.println(F("[FS] ne mogu otvoriti /chat.dat")); return; }
    created = true;
  }
  bool changed = created;
  for (uint8_t i = 0; i < msgCount; i++) {
    const ChatMsg* m = getMsg(i);
    if (m->id <= lastSavedId) continue;
    uint16_t slot;
    if (storeCount < MAX_STORE) {
      slot = (uint16_t)((storeHead + storeCount) % MAX_STORE);
      storeCount++;
    } else {
      slot = storeHead;
      storeHead = (uint16_t)((storeHead + 1) % MAX_STORE);
    }
    StoreRec r;
    memset(&r, 0, sizeof(r));
    r.id      = m->id;
    r.ts      = m->tsEpoch;
    r.replyTo = m->replyTo;
    r.room    = m->room;
    r.sos     = m->sos;
    memcpy(r.nick, m->nick, sizeof(r.nick));
    memcpy(r.to, m->to, sizeof(r.to));
    memcpy(r.text, m->text, sizeof(r.text));
    f.seek(storeSlotOffset(slot));
    f.write((const uint8_t*)&r, sizeof(r));
    lastSavedId = m->id;
    changed = true;
  }
  if (changed) {
    StoreHeader h;
    memset(&h, 0, sizeof(h));
    h.magic  = STORE_MAGIC;
    h.nextId = nextId;
    h.head   = storeHead;
    h.count  = storeCount;
    f.seek(0);
    f.write((const uint8_t*)&h, sizeof(h));
    if (storeCount > 0) {
      f.seek(storeSlotOffset(storeHead));
      StoreRec r;
      if (f.read((uint8_t*)&r, sizeof(r)) == (int)sizeof(r)) storeFirstId = r.id;
    } else {
      storeFirstId = 0;
    }
  }
  f.close();
  Serial.printf("[FS] saved store: %u (firstId=%lu nextId=%lu)\n", storeCount, (unsigned long)storeFirstId, (unsigned long)nextId);
}

static void loadStore() {
  memset(&storeHdr, 0, sizeof(storeHdr));
  storeHead = 0; storeCount = 0; storeFirstId = 0; lastSavedId = 0;
  File f = LittleFS.open("/chat.dat", "r");
  if (!f) return;
  StoreHeader h;
  if (f.read((uint8_t*)&h, sizeof(h)) != (int)sizeof(h) || h.magic != STORE_MAGIC ||
      h.count > MAX_STORE || (h.count > 0 && h.head >= MAX_STORE)) {
    f.close();
    Serial.println(F("[FS] /chat.dat nije v2, ignorišem"));
    return;
  }
  storeHdr   = h;
  storeHead  = h.head;
  storeCount = h.count;
  if (h.nextId > nextId) nextId = h.nextId;

  uint8_t n = (storeCount < MAX_MSGS) ? (uint8_t)storeCount : MAX_MSGS;
  uint16_t startIdx = (storeCount > 0) ? (uint16_t)((storeHead + (storeCount - n)) % MAX_STORE) : 0;
  msgHead = 0; msgCount = 0;
  for (uint8_t i = 0; i < n; i++) {
    uint16_t slot = (uint16_t)((startIdx + i) % MAX_STORE);
    f.seek(storeSlotOffset(slot));
    StoreRec r;
    if (f.read((uint8_t*)&r, sizeof(r)) != (int)sizeof(r)) break;
    ChatMsg m;
    memset(&m, 0, sizeof(m));
    m.id        = r.id;
    m.tsEpoch   = r.ts;
    m.createdMs = millis();
    m.replyTo   = r.replyTo;
    m.room      = (r.room < ROOM_COUNT) ? r.room : 0;
    m.sos       = r.sos;
    memcpy(m.nick, r.nick, sizeof(m.nick));
    m.nick[sizeof(m.nick) - 1] = 0;
    memcpy(m.to, r.to, sizeof(m.to));
    m.to[sizeof(m.to) - 1] = 0;
    memcpy(m.text, r.text, sizeof(m.text));
    m.text[sizeof(m.text) - 1] = 0;
    msgs[msgCount++] = m;
    if (m.id > lastSavedId) lastSavedId = m.id;
  }
  if (storeCount > 0) {
    f.seek(storeSlotOffset(storeHead));
    StoreRec r;
    if (f.read((uint8_t*)&r, sizeof(r)) == (int)sizeof(r)) storeFirstId = r.id;
  }
  f.close();
  if (nextId == 0) nextId = 1;
  Serial.printf("[FS] store loaded: %u (RAM %u, firstId=%lu, nextId=%lu)\n",
                storeCount, msgCount, (unsigned long)storeFirstId, (unsigned long)nextId);
}

// ---------------- Perzistencija statusa (/status.dat) ----------------
static void saveStatuses() {
  File f = LittleFS.open("/status.dat", "w");
  if (!f) return;
  StatusHeader h;
  memset(&h, 0, sizeof(h));
  h.magic = STATUS_MAGIC;
  f.write((const uint8_t*)&h, sizeof(h));
  f.write((const uint8_t*)statuses, sizeof(statuses));
  f.close();
}

static void loadStatuses() {
  memset(statuses, 0, sizeof(statuses));
  File f = LittleFS.open("/status.dat", "r");
  if (!f) return;
  StatusHeader h;
  if (f.read((uint8_t*)&h, sizeof(h)) != (int)sizeof(h) || h.magic != STATUS_MAGIC) { f.close(); return; }
  if (f.read((uint8_t*)statuses, sizeof(statuses)) != (int)sizeof(statuses)) { memset(statuses, 0, sizeof(statuses)); f.close(); return; }
  f.close();
  for (uint8_t i = 0; i < MAX_STATUS; i++) {
    statuses[i].nick[sizeof(statuses[i].nick) - 1] = 0;
    statuses[i].text[sizeof(statuses[i].text) - 1] = 0;
    if (statuses[i].used != 1) { statuses[i].used = 0; continue; }
    statuses[i].updatedMs = millis();
  }
}

// ---------------- Perzistencija waypointa (/wp.dat) ----------------
static void saveWps() {
  File f = LittleFS.open("/wp.dat", "w");
  if (!f) return;
  WpHeader h;
  memset(&h, 0, sizeof(h));
  h.magic  = WP_MAGIC;
  h.nextId = nextWpId;
  f.write((const uint8_t*)&h, sizeof(h));
  f.write((const uint8_t*)wps, sizeof(wps));
  f.close();
}

static void loadWps() {
  memset(wps, 0, sizeof(wps));
  nextWpId = 1;
  File f = LittleFS.open("/wp.dat", "r");
  if (!f) return;
  WpHeader h;
  if (f.read((uint8_t*)&h, sizeof(h)) != (int)sizeof(h) || h.magic != WP_MAGIC) { f.close(); return; }
  if (f.read((uint8_t*)wps, sizeof(wps)) != (int)sizeof(wps)) { memset(wps, 0, sizeof(wps)); f.close(); return; }
  f.close();
  nextWpId = h.nextId ? h.nextId : 1;
  for (uint8_t i = 0; i < MAX_WP; i++) {
    wps[i].name[sizeof(wps[i].name) - 1] = 0;
    wps[i].by[sizeof(wps[i].by) - 1] = 0;
    if (wps[i].used != 1) { wps[i].used = 0; continue; }
    if (wps[i].id >= nextWpId) nextWpId = wps[i].id + 1;
  }
}

// ---------------- Admin PIN konfiguracija (/config.dat) ----------------
static void broadcastDoc(JsonDocument& doc);
static void sendBoard(int onlyNum);
static void sendWaypoints(int onlyNum);
static void sendError(uint8_t num, const char* msg);
static void saveConfig();
static void loadConfig() {
  memset(&adminCfg, 0, sizeof(adminCfg));
  bool needSave = false;

  File f = LittleFS.open("/config.dat", "r");
  if (f) {
    size_t sz = f.size();
    if (sz == sizeof(AdminConfig)) {
      if (f.read((uint8_t*)&adminCfg, sizeof(adminCfg)) != (int)sizeof(adminCfg) || adminCfg.magic != CONFIG_MAGIC_V2) {
        memset(&adminCfg, 0, sizeof(adminCfg));
        needSave = true;
      }
    } else if (sz == sizeof(AdminConfigLegacy)) {
      // migracija sa starog formata (samo PIN)
      AdminConfigLegacy old;
      if (f.read((uint8_t*)&old, sizeof(old)) == (int)sizeof(old) && old.magic == CONFIG_MAGIC) {
        adminCfg.magic = CONFIG_MAGIC_V2;
        memcpy(adminCfg.pin, old.pin, sizeof(adminCfg.pin));
        strncpy(adminCfg.apPass, AP_PASS, sizeof(adminCfg.apPass) - 1);
        Serial.println(F("[FS] config migriran na v2 (PIN + AP šifra)"));
      }
      needSave = true;
    } else {
      needSave = true;
    }
    f.close();
  } else {
    needSave = true;
  }

  adminCfg.pin[sizeof(adminCfg.pin) - 1] = 0;
  adminCfg.apPass[sizeof(adminCfg.apPass) - 1] = 0;
  if (adminCfg.magic != CONFIG_MAGIC_V2 || strlen(adminCfg.pin) < 4 || strlen(adminCfg.pin) > PIN_MAX) {
    memset(&adminCfg, 0, sizeof(adminCfg));
    adminCfg.magic = CONFIG_MAGIC_V2;
    strncpy(adminCfg.pin, DEFAULT_ADMIN_PIN, sizeof(adminCfg.pin) - 1);
    strncpy(adminCfg.apPass, AP_PASS, sizeof(adminCfg.apPass) - 1);
    needSave = true;
  }
  size_t pl = strlen(adminCfg.apPass);
  if (pl < 8 || pl > AP_PASS_MAX) {
    // prazna/neispravna -> vrati default (ili otvoren AP ako je AP_PASS kratak)
    memset(adminCfg.apPass, 0, sizeof(adminCfg.apPass));
    strncpy(adminCfg.apPass, AP_PASS, sizeof(adminCfg.apPass) - 1);
    needSave = true;
  }
  memset(apPassword, 0, sizeof(apPassword));
  strncpy(apPassword, adminCfg.apPass, sizeof(apPassword) - 1);

  if (needSave) saveConfig();
}

static void saveConfig() {
  File f = LittleFS.open("/config.dat", "w");
  if (!f) return;
  f.write((const uint8_t*)&adminCfg, sizeof(adminCfg));
  f.close();
}

static void sendCleared(const char* what) {
  JsonDocument doc;
  doc["type"] = "cleared";
  doc["what"] = what;
  broadcastDoc(doc);
}

static void wipeChat() {
  LittleFS.remove("/chat.dat");
  msgHead = 0; msgCount = 0;
  storeHead = 0; storeCount = 0;
  lastSavedId = 0; storeFirstId = 0;
  storeDirty = false;
  // nextId se NE resetuje (klijenti pamte viđene id-jeve)
  sendCleared("chat");
  Serial.println(F("[ADMIN] chat obrisan"));
}

static void panicWipe() {
  LittleFS.remove("/chat.dat");
  LittleFS.remove("/status.dat");
  LittleFS.remove("/wp.dat");
  msgHead = 0; msgCount = 0;
  storeHead = 0; storeCount = 0;
  lastSavedId = 0; storeFirstId = 0;
  storeDirty = false;
  memset(statuses, 0, sizeof(statuses));
  memset(wps, 0, sizeof(wps));
  nextWpId = 1;
  sendCleared("all");
  sendBoard(-1);
  sendWaypoints(-1);
  Serial.println(F("[ADMIN] panic wipe"));
}

// ---------------- JSON slanje ----------------
static void sendDocTo(uint8_t num, JsonDocument& doc) {
  String out;
  out.reserve(measureJson(doc) + 1);
  serializeJson(doc, out);
  webSocket.sendTXT(num, out);
}
static void broadcastDoc(JsonDocument& doc) {
  String out;
  out.reserve(measureJson(doc) + 1);
  serializeJson(doc, out);
  webSocket.broadcastTXT(out);
}
static void sendError(uint8_t num, const char* msg) {
  JsonDocument doc;
  doc["type"] = "error";
  doc["msg"]  = msg;
  sendDocTo(num, doc);
}
static void sendPong(uint8_t num, long t) {
  JsonDocument doc;
  doc["type"] = "pong";
  doc["t"]    = t;
  doc["now"]  = (unsigned long)nowEpoch();
  sendDocTo(num, doc);
}

// ---------------- Poruke frame ----------------
static bool msgVisibleTo(const char* reader, const char* from, const char* to) {
  if (!to || !to[0]) return true;
  if (!reader) return false;
  return strcmp(reader, to) == 0 || strcmp(reader, from) == 0;
}

static void fillMsgDoc(JsonObject o, uint32_t id, uint32_t ts, uint8_t room, uint8_t sosType,
                       const char* nick, const char* to, uint32_t replyTo, const char* text,
                       uint32_t ageMs, bool hist) {
  o["type"] = "msg";
  o["id"]   = (unsigned long)id;
  o["room"] = ROOM_IDS[room < ROOM_COUNT ? room : 0];
  o["nick"] = nick;
  o["text"] = text;
  o["sos"]  = (sosType != 0);
  if (sosType != 0) o["sosType"] = sosTypeCode(sosType);
  if (to && to[0]) o["to"] = to;
  if (replyTo) o["replyTo"] = (unsigned long)replyTo;
  o["ts"]   = (unsigned long)ts;
  o["age"]  = (unsigned long)ageMs;
  o["hist"] = hist;
}

static uint32_t msgAgeMs(const ChatMsg& m) {
  if (m.tsEpoch > 0 && clockSynced) {
    uint32_t ne = nowEpoch();
    if (ne >= m.tsEpoch) return (ne - m.tsEpoch) * 1000UL;
  }
  return millis() - m.createdMs;
}

static void sendMsgFrame(uint8_t num, const ChatMsg& m, bool hist) {
  JsonDocument doc;
  fillMsgDoc(doc.to<JsonObject>(), m.id, m.tsEpoch, m.room, m.sos, m.nick, m.to, m.replyTo, m.text, msgAgeMs(m), hist);
  sendDocTo(num, doc);
}
static void broadcastMsgFrame(const ChatMsg& m, bool hist) {
  if (m.to[0]) {
    // DM: samo pošiljalac i primalac
    for (uint8_t i = 0; i < WS_SLOTS; i++) {
      if (!clients[i].active || !clients[i].hasHello) continue;
      if (!msgVisibleTo(clients[i].nick, m.nick, m.to)) continue;
      sendMsgFrame(i, m, hist);
    }
    return;
  }
  JsonDocument doc;
  fillMsgDoc(doc.to<JsonObject>(), m.id, m.tsEpoch, m.room, m.sos, m.nick, m.to, m.replyTo, m.text, msgAgeMs(m), hist);
  broadcastDoc(doc);
}
static void sendStoredFrame(uint8_t num, const StoreRec& r, bool hist) {
  uint32_t age = 0;
  if (r.ts > 0 && clockSynced) {
    uint32_t ne = nowEpoch();
    if (ne >= r.ts) age = (ne - r.ts) * 1000UL;
  }
  JsonDocument doc;
  fillMsgDoc(doc.to<JsonObject>(), r.id, r.ts, r.room, r.sos, r.nick, r.to, r.replyTo, r.text, age, hist);
  sendDocTo(num, doc);
}

// ---------------- Presence ----------------
static void sendPresence(int onlyNum) { // -1 = broadcast
  JsonDocument doc;
  doc["type"] = "presence";
  JsonArray users = doc["users"].to<JsonArray>();
  uint8_t count = 0;
  for (uint8_t i = 0; i < WS_SLOTS; i++) {
    if (!clients[i].active || !clients[i].hasHello) continue;
    JsonObject u = users.add<JsonObject>();
    u["nick"] = clients[i].nick;
    u["room"] = ROOM_IDS[clients[i].room];
    count++;
  }
  doc["clients"] = count;
  if (onlyNum >= 0 && onlyNum < (int)WS_SLOTS) sendDocTo((uint8_t)onlyNum, doc);
  else broadcastDoc(doc);
}
static void broadcastPresence() { sendPresence(-1); }

// ---------------- Status tabla ----------------
static uint32_t statusAgeSec(const StatusEntry& e) {
  if (e.epoch > 0 && clockSynced) {
    uint32_t ne = nowEpoch();
    return (ne >= e.epoch) ? (ne - e.epoch) : 0;
  }
  return (millis() - e.updatedMs) / 1000UL;
}

static void sendBoard(int onlyNum) {
  JsonDocument doc;
  doc["type"] = "board";
  JsonArray arr = doc["items"].to<JsonArray>();
  for (uint8_t i = 0; i < MAX_STATUS; i++) {
    if (!statuses[i].used) continue;
    JsonObject o = arr.add<JsonObject>();
    o["nick"] = statuses[i].nick;
    o["text"] = statuses[i].text;
    o["age"]  = (unsigned long)statusAgeSec(statuses[i]);
  }
  if (onlyNum >= 0 && onlyNum < (int)WS_SLOTS) sendDocTo((uint8_t)onlyNum, doc);
  else broadcastDoc(doc);
}

static void handleStatusSet(uint8_t num, JsonObjectConst src) {
  const char* raw = src["text"] | "";
  String s = String(raw);
  s.trim();
  char tbuf[STATUS_BYTES + 2];
  utf8Copy(tbuf, sizeof(tbuf), s.c_str());

  const char* nk = clients[num].nick;
  int idx = -1, freeIdx = -1;
  for (uint8_t i = 0; i < MAX_STATUS; i++) {
    if (statuses[i].used) {
      if (strcmp(statuses[i].nick, nk) == 0) { idx = i; break; }
    } else if (freeIdx < 0) freeIdx = i;
  }
  if (tbuf[0] == 0) {
    if (idx >= 0) statuses[idx].used = 0;
  } else {
    if (idx < 0) idx = freeIdx;
    if (idx < 0) { sendError(num, "Tabla je puna"); return; }
    StatusEntry& e = statuses[idx];
    memset(&e, 0, sizeof(e));
    e.used = 1;
    strncpy(e.nick, nk, sizeof(e.nick) - 1);
    strncpy(e.text, tbuf, sizeof(e.text) - 1);
    e.updatedMs = millis();
    e.epoch = nowEpoch();
  }
  saveStatuses();
  sendBoard(-1);
  Serial.printf("[STATUS] %s -> %s\n", nk, tbuf);
}

// ---------------- Waypointi ----------------
static void sendWaypoints(int onlyNum) {
  JsonDocument doc;
  doc["type"] = "waypoints";
  JsonArray arr = doc["items"].to<JsonArray>();
  for (uint8_t i = 0; i < MAX_WP; i++) {
    if (!wps[i].used) continue;
    JsonObject o = arr.add<JsonObject>();
    o["id"]    = wps[i].id;
    o["name"]  = wps[i].name;
    o["latE6"] = wps[i].latE6;
    o["lonE6"] = wps[i].lonE6;
    o["by"]    = wps[i].by;
  }
  if (onlyNum >= 0 && onlyNum < (int)WS_SLOTS) sendDocTo((uint8_t)onlyNum, doc);
  else broadcastDoc(doc);
}

static void handleWpAdd(uint8_t num, JsonObjectConst src) {
  String name = String(src["name"] | "");
  name.trim();
  char nbuf[WP_NAME + 2];
  utf8Copy(nbuf, sizeof(nbuf), name.c_str());
  if (nbuf[0] == 0) { sendError(num, "Naziv tačke je prazan"); return; }

  double lat = src["lat"] | 0.0;
  double lon = src["lon"] | 0.0;
  if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0 || (lat == 0.0 && lon == 0.0)) {
    sendError(num, "Neispravne koordinate");
    return;
  }
  int slot = -1;
  for (uint8_t i = 0; i < MAX_WP; i++) if (!wps[i].used) { slot = i; break; }
  if (slot < 0) { sendError(num, "Lista tačaka je puna (20)"); return; }

  Waypoint& w = wps[slot];
  memset(&w, 0, sizeof(w));
  w.used  = 1;
  w.id    = nextWpId++;
  if (nextWpId == 0) nextWpId = 1;
  w.latE6 = (int32_t)lround(lat * 1000000.0);
  w.lonE6 = (int32_t)lround(lon * 1000000.0);
  strncpy(w.name, nbuf, sizeof(w.name) - 1);
  strncpy(w.by, clients[num].nick, sizeof(w.by) - 1);
  saveWps();
  sendWaypoints(-1);
  Serial.printf("[WP] + %s (%ld,%ld) by %s\n", w.name, (long)w.latE6, (long)w.lonE6, w.by);
}

static void handleWpDel(uint8_t num, JsonObjectConst src) {
  int id = src["id"] | -1;
  for (uint8_t i = 0; i < MAX_WP; i++) {
    if (wps[i].used && (int)wps[i].id == id) {
      wps[i].used = 0;
      saveWps();
      sendWaypoints(-1);
      return;
    }
  }
  sendError(num, "Tačka nije nađena");
}

// ---------------- SOS 2.0 ----------------
static void sendSos(int onlyNum) {
  JsonDocument doc;
  doc["type"]   = "sos";
  doc["active"] = sos.active;
  if (sos.active) {
    doc["id"]      = (unsigned long)sos.id;
    doc["sosType"] = sosTypeCode(sos.type);
    doc["by"]      = sos.by;
    doc["text"]    = sos.text;
    doc["age"]     = (unsigned long)(millis() - sos.startedMs);
    doc["handled"] = (sos.ackCount > 0);
    JsonArray a = doc["acks"].to<JsonArray>();
    for (uint8_t i = 0; i < sos.ackCount; i++) a.add(sos.acks[i]);
  }
  if (onlyNum >= 0 && onlyNum < (int)WS_SLOTS) sendDocTo((uint8_t)onlyNum, doc);
  else broadcastDoc(doc);
}

static void sosStartFromMsg(const ChatMsg& m) {
  memset(&sos, 0, sizeof(sos));
  sos.active    = true;
  sos.id        = m.id;
  sos.type      = m.sos;
  sos.startedMs = millis();
  sos.epoch     = m.tsEpoch;
  memcpy(sos.by, m.nick, sizeof(sos.by));
  memcpy(sos.text, m.text, sizeof(sos.text));
  sos.ackCount  = 0;
  sendSos(-1);
  Serial.printf("[SOS] #%lu by %s type=%s\n", (unsigned long)sos.id, sos.by, sosTypeCode(sos.type));
}

static void handleSosAck(uint8_t num) {
  if (!sos.active) return;
  const char* nk = clients[num].nick;
  for (uint8_t i = 0; i < sos.ackCount; i++) {
    if (strcmp(sos.acks[i], nk) == 0) return;
  }
  if (sos.ackCount < 4) {
    memset(sos.acks[sos.ackCount], 0, sizeof(sos.acks[0]));
    strncpy(sos.acks[sos.ackCount], nk, sizeof(sos.acks[0]) - 1);
    sos.ackCount++;
  }
  sendSos(-1);
  Serial.printf("[SOS] preuzeo: %s\n", nk);
}

static void handleSosClear() {
  if (!sos.active) return;
  sos.active = false;
  sendSos(-1);
  Serial.println(F("[SOS] zatvoren"));
}

// ---------------- Prozivka (roll call) ----------------
static void sendRoll(int onlyNum) {
  JsonDocument doc;
  doc["type"]     = "roll";
  doc["id"]       = (unsigned long)rollId;
  doc["active"]   = rollActive;
  doc["finished"] = rollFinished;
  doc["by"]       = rollBy;
  doc["duration"] = (unsigned long)(rollDurationMs / 1000UL);
  uint32_t elapsed = rollActive ? (millis() - rollStartMs) : 0;
  uint32_t leftMs = (elapsed >= rollDurationMs) ? 0 : (rollDurationMs - elapsed);
  doc["left"] = (unsigned long)((leftMs + 999UL) / 1000UL);
  JsonArray arr = doc["responses"].to<JsonArray>();
  for (uint8_t i = 0; i < rollCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["nick"] = rollResps[i].nick;
    o["ok"]   = (int)rollResps[i].ok;
    o["ms"]   = rollResps[i].ms;
  }
  if (onlyNum >= 0 && onlyNum < (int)WS_SLOTS) sendDocTo((uint8_t)onlyNum, doc);
  else broadcastDoc(doc);
}

static int rollFind(const char* nk) {
  for (uint8_t i = 0; i < rollCount; i++) if (strcmp(rollResps[i].nick, nk) == 0) return i;
  return -1;
}

static void rollEnd() {
  rollActive = false;
  rollFinished = true;
  sendRoll(-1);
  Serial.printf("[ROLL] završena #%lu (%u učesnika)\n", (unsigned long)rollId, rollCount);
}

static void handleRollStart(uint8_t num, JsonObjectConst src) {
  if (rollActive) { sendError(num, "Prozivka već traje"); return; }
  int minutes = src["minutes"] | 2;
  if (minutes < 1) minutes = 1;
  if (minutes > 10) minutes = 10;
  rollId++;
  rollActive   = true;
  rollFinished = false;
  rollStartMs  = millis();
  rollDurationMs = (uint32_t)minutes * 60000UL;
  memset(rollBy, 0, sizeof(rollBy));
  strncpy(rollBy, clients[num].nick, sizeof(rollBy) - 1);
  rollCount = 0;
  memset(rollResps, 0, sizeof(rollResps));
  for (uint8_t i = 0; i < WS_SLOTS; i++) {
    if (!clients[i].active || !clients[i].hasHello) continue;
    if (rollFind(clients[i].nick) >= 0) continue;
    if (rollCount >= WS_SLOTS) break;
    RollResp& r = rollResps[rollCount++];
    strncpy(r.nick, clients[i].nick, sizeof(r.nick) - 1);
    r.ok = -1;
    r.ms = 0;
  }
  sendRoll(-1);
  ledPulse(300);
  Serial.printf("[ROLL] start #%lu by %s (%u min, %u učesnika)\n", (unsigned long)rollId, rollBy, minutes, rollCount);
}

static void handleRollAnswer(uint8_t num, JsonObjectConst src) {
  if (!rollActive) { sendError(num, "Nema aktivne prozivke"); return; }
  const char* nk = clients[num].nick;
  bool ok = src["ok"] | false;
  int idx = rollFind(nk);
  if (idx < 0) {
    if (rollCount >= WS_SLOTS) { sendError(num, "Previše učesnika"); return; }
    idx = rollCount++;
    memset(&rollResps[idx], 0, sizeof(RollResp));
    strncpy(rollResps[idx].nick, nk, sizeof(rollResps[idx].nick) - 1);
  }
  rollResps[idx].ok = ok ? 1 : 0;
  uint32_t s = (millis() - rollStartMs) / 1000UL;
  if (s > 65535UL) s = 65535UL;
  rollResps[idx].ms = (uint16_t)s;

  bool all = true;
  for (uint8_t i = 0; i < rollCount; i++) if (rollResps[i].ok < 0) { all = false; break; }
  if (all) rollEnd();
  else sendRoll(-1);
  Serial.printf("[ROLL] %s -> %s\n", nk, ok ? "OK" : "TREBA POMOĆ");
}

static void handleRollEnd() {
  if (rollActive) rollEnd();
}

// ---------------- Welcome ----------------
static void sendWelcome(uint8_t num) {
  JsonDocument doc;
  doc["type"]     = "welcome";
  doc["v"]        = 4;
  doc["clientId"] = num + 1;
  doc["ssid"]     = AP_SSID;
  doc["ip"]       = WiFi.softAPIP().toString();
  doc["wsPort"]   = WS_PORT;
  doc["uptime"]   = (unsigned long)millis();
  doc["now"]      = (unsigned long)nowEpoch();
  doc["oldestId"] = (unsigned long)storeFirstId;
  JsonArray rooms = doc["rooms"].to<JsonArray>();
  for (uint8_t i = 0; i < ROOM_COUNT; i++) {
    JsonObject r = rooms.add<JsonObject>();
    r["id"]    = ROOM_IDS[i];
    r["label"] = ROOM_LABELS[i];
  }
  doc["history"] = msgCount;
  sendDocTo(num, doc);

  if (sos.active) sendSos(num);
  sendBoard(num);
  sendWaypoints(num);
  if (rollActive || rollFinished) sendRoll(num);
  sendPresence(num);
  // Istorija se šalje nakon "hello" (tada znamo nick zbog DM filtera).
}

static void sendHistoryTo(uint8_t num) {
  const char* nk = clients[num].nick;
  for (uint8_t i = 0; i < msgCount; i++) {
    const ChatMsg* m = getMsg(i);
    if (!msgVisibleTo(nk, m->nick, m->to)) continue;
    sendMsgFrame(num, *m, true);
  }
}

// ---------------- Admin ----------------
static void sendAdmin(uint8_t num, bool ok, const char* msg, bool authFlag = false) {
  JsonDocument doc;
  doc["type"] = "admin";
  doc["ok"]   = ok;
  if (authFlag) doc["auth"] = true;
  if (msg && msg[0]) doc["msg"] = msg;
  sendDocTo(num, doc);
}

static void handleAdminAuth(uint8_t num, JsonObjectConst src) {
  uint32_t now = millis();
  if (clients[num].authBlockUntil && (int32_t)(now - clients[num].authBlockUntil) < 0) {
    sendAdmin(num, false, "Previše pokušaja — sačekaj 30s");
    return;
  }
  const char* pin = src["pin"] | "";
  if (strcmp(pin, adminCfg.pin) == 0) {
    clients[num].isAdmin = true;
    clients[num].authFails = 0;
    sendAdmin(num, true, "Admin otključan", true);
    Serial.printf("[ADMIN] klijent %u otključan\n", num + 1);
  } else {
    clients[num].isAdmin = false;
    clients[num].authFails++;
    if (clients[num].authFails >= 5) {
      clients[num].authFails = 0;
      clients[num].authBlockUntil = now + 30000UL;
    }
    sendAdmin(num, false, "Pogrešan PIN");
  }
}

static void handleAdminCmd(uint8_t num, JsonObjectConst src) {
  if (!clients[num].isAdmin) { sendAdmin(num, false, "Nije otključano"); return; }
  const char* cmd = src["cmd"] | "";
  if (strcmp(cmd, "clear") == 0) {
    wipeChat();
    sendAdmin(num, true, "Chat obrisan");
  } else if (strcmp(cmd, "panic") == 0) {
    panicWipe();
    sendAdmin(num, true, "Panic wipe urađen");
  } else if (strcmp(cmd, "restart") == 0) {
    sendAdmin(num, true, "Restartujem uređaj...");
    Serial.println(F("[ADMIN] restart"));
    otaRebootAt = millis() + 600UL;
  } else if (strcmp(cmd, "setap") == 0) {
    const char* np = src["pass"] | "";
    size_t l = strlen(np);
    if (l < 8 || l > AP_PASS_MAX) { sendAdmin(num, false, "AP šifra mora imati 8–32 znaka"); return; }
    for (size_t i = 0; i < l; i++) {
      unsigned char c = (unsigned char)np[i];
      if (c < 0x20 || c > 0x7E) { sendAdmin(num, false, "AP šifra: samo ASCII znakovi bez razmaka"); return; }
    }
    memset(adminCfg.apPass, 0, sizeof(adminCfg.apPass));
    strncpy(adminCfg.apPass, np, sizeof(adminCfg.apPass) - 1);
    saveConfig();
    memset(apPassword, 0, sizeof(apPassword));
    strncpy(apPassword, adminCfg.apPass, sizeof(apPassword) - 1);
    apApplyAt = millis() + 1500UL; // prvo stigne odgovor klijentu
    sendAdmin(num, true, "AP šifra promijenjena. Uređaj mijenja mrežu za ~2s — spoji se ponovo sa novom šifrom.");
    Serial.printf("[ADMIN] AP šifra promijenjena (len=%u)\n", (unsigned)l);
  } else if (strcmp(cmd, "setpin") == 0) {
    const char* np = src["pin"] | "";
    size_t l = strlen(np);
    bool ok = (l >= 4 && l <= PIN_MAX);
    for (size_t i = 0; ok && i < l; i++) if (np[i] < '0' || np[i] > '9') ok = false;
    if (!ok) { sendAdmin(num, false, "PIN mora imati 4–8 cifara"); return; }
    memset(adminCfg.pin, 0, sizeof(adminCfg.pin));
    strncpy(adminCfg.pin, np, sizeof(adminCfg.pin) - 1);
    saveConfig();
    sendAdmin(num, true, "PIN promijenjen");
    Serial.println(F("[ADMIN] PIN promijenjen"));
  } else {
    sendAdmin(num, false, "Nepoznata komanda");
  }
}

// ---------------- OTA update preko WiFi-a (POST /update?pin=...) ----------------
static bool checkOtaPin() {
  String p = server.arg("pin");
  return p.length() > 0 && strcmp(p.c_str(), adminCfg.pin) == 0;
}

static void handleUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaAuthorized = false; otaFailed = false; otaOk = false;
    if (!checkOtaPin()) {
      otaFailed = true;
      Serial.println(F("[OTA] pogrešan PIN"));
      return;
    }
    otaAuthorized = true;
    // Oslobodi heapa: prekini aktivne WS sesije (klijenti se sami reconnectuju ako OTA ne uspije)
    for (uint8_t i = 0; i < WS_SLOTS; i++) {
      if (clients[i].active) {
        clients[i].active = false;
        clients[i].hasHello = false;
        webSocket.disconnect(i);
      }
    }
    uint32_t maxSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    Serial.printf("[OTA] start: %s (max=%u, heap=%u)\n", up.filename.c_str(), (unsigned)maxSpace, ESP.getFreeHeap());
    if (!Update.begin(maxSpace)) {
      otaFailed = true;
      Serial.printf("[OTA] begin fail: %s\n", Update.getErrorString().c_str());
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!otaAuthorized || otaFailed) return;
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      otaFailed = true;
      Serial.printf("[OTA] write fail: %s\n", Update.getErrorString().c_str());
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!otaAuthorized || otaFailed) return;
    if (Update.end(true)) {
      otaOk = true;
      Serial.printf("[OTA] gotovo: %u B\n", (unsigned)up.totalSize);
    } else {
      otaFailed = true;
      Serial.printf("[OTA] end fail: %s\n", Update.getErrorString().c_str());
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    otaFailed = true;
    otaAuthorized = false;
    Serial.println(F("[OTA] prekinuto"));
  }
}

static void handleUpdateDone() {
  if (!otaAuthorized) {
    server.send(403, "text/html; charset=utf-8",
      "<!doctype html><meta charset='utf-8'><body style='font-family:sans-serif;background:#070b11;color:#e8eff8;padding:24px'><h2>403 — pogrešan PIN</h2><p><a style='color:#45d39a' href='/'>Nazad</a></p></body>");
    return;
  }
  if (!otaFailed && otaOk) {
    server.send(200, "text/html; charset=utf-8",
      "<!doctype html><meta charset='utf-8'><meta http-equiv='refresh' content='6;url=/'><body style='font-family:sans-serif;background:#070b11;color:#e8eff8;padding:24px'><h2>✅ Firmware uploadovan</h2><p>Uređaj se restartuje... stranica će se sama osvježiti.</p></body>");
    otaRebootAt = millis() + 1500UL;
  } else {
    server.send(500, "text/html; charset=utf-8",
      "<!doctype html><meta charset='utf-8'><body style='font-family:sans-serif;background:#070b11;color:#e8eff8;padding:24px'><h2>❌ OTA nije uspio</h2><p>Provjeri .bin fajl i PIN, pa probaj ponovo.</p><p><a style='color:#45d39a' href='/'>Nazad</a></p></body>");
    Update.printError(Serial);
  }
  otaAuthorized = false;
}

// ---------------- WS handleri ----------------
static void ensureHello(uint8_t num) {
  if (!clients[num].hasHello) {
    clients[num].hasHello = true;
    strcpy(clients[num].nick, "anon");
    clients[num].room = 0;
  }
}

static void handleHello(uint8_t num, JsonObjectConst src) {
  double nowMs = src["now"] | 0.0;
  syncClock(nowMs);

  String nick = String(src["nick"] | "");
  nick.trim();
  char nbuf[NICK_MAX + 2];
  utf8Copy(nbuf, sizeof(nbuf), nick.c_str());
  if (nbuf[0] == 0) strcpy(nbuf, "anon");

  int r = roomFromId(src["room"] | "");
  if (r < 0 || r >= ROOM_COUNT) r = 0;

  memset(clients[num].nick, 0, sizeof(clients[num].nick));
  strncpy(clients[num].nick, nbuf, sizeof(clients[num].nick) - 1);
  clients[num].room     = (uint8_t)r;
  clients[num].hasHello = true;
  clients[num].lastSeen = millis();

  JsonDocument ack;
  ack["type"] = "hello";
  ack["ok"]   = true;
  ack["nick"] = clients[num].nick;
  ack["room"] = ROOM_IDS[r];
  ack["now"]  = (unsigned long)nowEpoch();
  sendDocTo(num, ack);
  broadcastPresence();
  sendHistoryTo(num);
  Serial.printf("[WS] hello #%u nick=%s room=%s\n", num + 1, clients[num].nick, ROOM_IDS[r]);
}

static void handleRoom(uint8_t num, JsonObjectConst src) {
  int r = roomFromId(src["room"] | "");
  if (r < 0) { sendError(num, "Nepoznata soba"); return; }
  clients[num].room = (uint8_t)r;
  clients[num].lastSeen = millis();
  JsonDocument ack;
  ack["type"] = "room";
  ack["ok"]   = true;
  ack["room"] = ROOM_IDS[r];
  sendDocTo(num, ack);
  broadcastPresence();
}

static void handleChatMsg(uint8_t num, JsonObjectConst src) {
  if (!clients[num].active) return;
  ensureHello(num);
  uint32_t now = millis();
  if (clients[num].lastMsgAt && (now - clients[num].lastMsgAt) < MIN_MSG_GAP) return;
  clients[num].lastMsgAt = now;
  clients[num].lastSeen  = now;

  bool sosFlag = src["sos"] | false;
  uint8_t sosType = SOS_NONE;
  if (sosFlag) {
    sosType = sosTypeFromCode(src["sosType"] | "");
    if (sosType == SOS_NONE) sosType = SOS_HELP;
  }

  String text = String(src["text"] | "");
  text.trim();
  char tbuf[TEXT_BYTES + 2];
  utf8Copy(tbuf, sizeof(tbuf), text.c_str());
  if (tbuf[0] == 0 && !sosFlag) { sendError(num, "Prazna poruka"); return; }
  if (tbuf[0] == 0 && sosFlag) strcpy(tbuf, "SOS");

  // DM primalac (SOS je uvijek javan)
  char toBuf[NICK_MAX + 2];
  toBuf[0] = 0;
  if (sosType == SOS_NONE) {
    String to = String(src["to"] | "");
    to.trim();
    if (to.length() > 0) {
      utf8Copy(toBuf, sizeof(toBuf), to.c_str());
      if (strcmp(toBuf, clients[num].nick) == 0) toBuf[0] = 0; // sam sebi -> javno
    }
  }
  uint32_t replyTo = src["replyTo"] | 0UL;
  if (replyTo >= nextId) replyTo = 0;

  ChatMsg m;
  memset(&m, 0, sizeof(m));
  m.id        = nextId++;
  if (nextId == 0) nextId = 1;
  m.tsEpoch   = nowEpoch();
  m.createdMs = now;
  m.replyTo   = replyTo;
  m.room      = clients[num].room;
  m.sos       = sosType;
  strncpy(m.nick, clients[num].nick, NICK_MAX + 1);
  strncpy(m.to, toBuf, NICK_MAX + 1);
  strncpy(m.text, tbuf, TEXT_BYTES + 1);

  addMsg(m);
  broadcastMsgFrame(m, false);
  // Kritične poruke (SOS) i poruke tokom prozivke čuvamo odmah, bez 15s odgode
  if (sosType != SOS_NONE || rollActive) saveStore();
  if (sosType != SOS_NONE) {
    sosStartFromMsg(m);
    ledPulse(2000);
  } else {
    ledPulse(70);
  }
  Serial.printf("[CHAT] #%lu room=%s nick=%s to=%s reply=%lu len=%u sos=%u\n",
                (unsigned long)m.id, ROOM_IDS[m.room], m.nick, m.to[0] ? m.to : "-",
                (unsigned long)m.replyTo, (unsigned)strlen(m.text), (unsigned)m.sos);
}

static void handleOlder(uint8_t num, JsonObjectConst src) {
  uint32_t beforeId = src["beforeId"] | 0UL;
  const char* reader = clients[num].nick;
  uint16_t slots[30];
  uint8_t found = 0;
  File f = LittleFS.open("/chat.dat", "r");
  if (f && storeCount > 0 && beforeId > 0) {
    for (uint16_t k = 0; k < storeCount && found < 30; k++) {
      uint16_t slot = (uint16_t)((storeHead + storeCount - 1 - k) % MAX_STORE);
      f.seek(storeSlotOffset(slot));
      StoreRec r;
      if (f.read((uint8_t*)&r, sizeof(r)) != (int)sizeof(r)) break;
      if (r.id < beforeId && msgVisibleTo(reader, r.nick, r.to)) slots[found++] = slot;
    }
  }
  if (f) {
    for (int j = (int)found - 1; j >= 0; j--) {
      f.seek(storeSlotOffset(slots[j]));
      StoreRec r;
      if (f.read((uint8_t*)&r, sizeof(r)) == (int)sizeof(r)) sendStoredFrame(num, r, true);
    }
    f.close();
  }
  JsonDocument d;
  d["type"]     = "older_done";
  d["oldestId"] = (unsigned long)storeFirstId;
  d["sent"]     = found;
  sendDocTo(num, d);
  Serial.printf("[HIST] before=%lu sent=%u oldest=%lu\n", (unsigned long)beforeId, found, (unsigned long)storeFirstId);
}

static void onWsEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (num >= WS_SLOTS) return;

  switch (type) {
    case WStype_DISCONNECTED: {
      if (clients[num].active) {
        clients[num].active   = false;
        clients[num].hasHello = false;
        Serial.printf("[WS] klijent %u odspojen\n", num + 1);
        broadcastPresence();
      }
      break;
    }
    case WStype_CONNECTED: {
      WsClient& c = clients[num];
      memset(&c, 0, sizeof(c));
      c.active   = true;
      c.hasHello = false;
      c.room     = 0;
      c.lastSeen = millis();
      strcpy(c.nick, "anon");
      Serial.printf("[WS] klijent %u spojen (heap=%u)\n", num + 1, ESP.getFreeHeap());
      sendWelcome(num);
      broadcastPresence();
      break;
    }
    case WStype_TEXT: {
      if (!clients[num].active) {
        memset(&clients[num], 0, sizeof(WsClient));
        clients[num].active = true;
        strcpy(clients[num].nick, "anon");
      }
      clients[num].lastSeen = millis();

      JsonDocument doc;
      DeserializationError err = deserializeJson(doc, payload, length);
      if (err) { sendError(num, "Neispravan JSON"); return; }
      JsonObjectConst root = doc.as<JsonObjectConst>();
      const char* t = root["type"] | "";

      if (strcmp(t, "hello") == 0)           handleHello(num, root);
      else if (strcmp(t, "room") == 0)       handleRoom(num, root);
      else if (strcmp(t, "msg") == 0)        handleChatMsg(num, root);
      else if (strcmp(t, "ping") == 0) {
        syncClock(root["now"] | 0.0);
        sendPong(num, root["t"] | 0L);
      }
      else if (strcmp(t, "status") == 0)     { ensureHello(num); handleStatusSet(num, root); }
      else if (strcmp(t, "wp_add") == 0)     { ensureHello(num); handleWpAdd(num, root); }
      else if (strcmp(t, "wp_del") == 0)     { ensureHello(num); handleWpDel(num, root); }
      else if (strcmp(t, "older") == 0)      handleOlder(num, root);
      else if (strcmp(t, "sos_ack") == 0)    { ensureHello(num); handleSosAck(num); }
      else if (strcmp(t, "sos_clear") == 0)  { ensureHello(num); handleSosClear(); }
      else if (strcmp(t, "roll_start") == 0) { ensureHello(num); handleRollStart(num, root); }
      else if (strcmp(t, "roll_answer") == 0){ ensureHello(num); handleRollAnswer(num, root); }
      else if (strcmp(t, "roll_end") == 0)   { ensureHello(num); handleRollEnd(); }
      else if (strcmp(t, "admin_auth") == 0) { ensureHello(num); handleAdminAuth(num, root); }
      else if (strcmp(t, "admin_cmd") == 0)  { ensureHello(num); handleAdminCmd(num, root); }
      else sendError(num, "Nepoznat tip poruke");
      break;
    }
    default:
      break;
  }
}

// ---------------- Web UI ----------------
static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="bs">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#070b11">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
<meta name="apple-mobile-web-app-title" content="mShaNET">
<title>mShaNET — off-grid chat</title>
<link rel="manifest" href="/manifest.webmanifest">
<link rel="icon" href="/icon.svg" type="image/svg+xml">
<link rel="apple-touch-icon" href="/icon.svg">
<style>
:root{--bg:#070b11;--bg2:#0b1220;--panel:#0f1722;--panel2:#121c29;--line:#1e2a3a;--txt:#e8eff8;--muted:#8fa3b8;--acc:#45d39a;--blue:#4da3ff;--sos:#ff5d6c;--warn:#f5b041}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;padding:0;background:var(--bg);color:var(--txt);font-family:system-ui,-apple-system,"Segoe UI",Roboto,Arial,sans-serif;font-size:15px;overscroll-behavior-y:contain}
body{min-height:100dvh;background:radial-gradient(900px 420px at 15% -10%,#10253a 0%,transparent 60%),radial-gradient(700px 380px at 105% 0%,#123326 0%,transparent 55%),var(--bg);background-attachment:fixed}
button,input{font:inherit;color:inherit}
button{cursor:pointer;border:0;background:none}
.wrap{max-width:760px;margin:0 auto;padding:0 12px}
header{position:sticky;top:0;z-index:20;padding-top:env(safe-area-inset-top);background:linear-gradient(180deg,rgba(7,11,17,.97) 78%,rgba(7,11,17,0))}
.topbar{display:flex;align-items:center;gap:8px;padding:10px 0 6px}
.brand{display:flex;align-items:center;gap:9px;min-width:0;flex:1}
.logo{width:36px;height:36px;border-radius:11px;background:linear-gradient(160deg,#1d4d3c,#0e2a22);border:1px solid #245a44;display:grid;place-items:center;flex:none;box-shadow:0 6px 18px rgba(0,0,0,.35)}
.logo svg{width:21px;height:21px;display:block}
.brand h1{margin:0;font-size:16px;letter-spacing:.3px;line-height:1.1}
.brand .sub{font-size:11px;color:var(--muted);margin-top:2px;display:flex;align-items:center;gap:6px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:210px}
.dot{width:8px;height:8px;border-radius:50%;background:#556;flex:none;transition:background .2s,box-shadow .2s}
.dot.online{background:var(--acc);box-shadow:0 0 0 4px rgba(69,211,154,.14)}
.dot.connecting{background:var(--warn);box-shadow:0 0 0 4px rgba(245,176,65,.14);animation:pulse 1.1s infinite}
.dot.offline{background:var(--sos);box-shadow:0 0 0 4px rgba(255,93,108,.14)}
@keyframes pulse{50%{opacity:.45}}
.actions{display:flex;align-items:center;gap:5px;flex:none}
.iconbtn{width:36px;height:36px;border-radius:11px;background:var(--panel);border:1px solid var(--line);display:grid;place-items:center;font-size:16px;flex:none}
.chip{border-radius:999px;background:var(--panel);border:1px solid var(--line);color:var(--txt);height:36px;padding:0 11px;font-size:12px;font-weight:600;display:inline-flex;align-items:center;gap:5px;max-width:118px;overflow:hidden;white-space:nowrap}
.chip span{overflow:hidden;text-overflow:ellipsis}
.tabs{display:flex;gap:6px;padding:2px 0 7px;overflow-x:auto;scrollbar-width:none}
.tabs::-webkit-scrollbar{display:none}
.tab{position:relative;flex:1;min-width:88px;padding:8px 10px;border-radius:11px;background:var(--panel);border:1px solid var(--line);color:var(--muted);font-size:13px;font-weight:600;display:flex;align-items:center;justify-content:center;gap:6px}
.tab.active{background:linear-gradient(180deg,#152536,#101a27);border-color:#2c4c6e;color:var(--txt)}
.tab .b{display:none;min-width:18px;height:18px;padding:0 5px;border-radius:999px;background:var(--sos);color:#fff;font-size:10px;font-weight:800;align-items:center;justify-content:center}
.tab .b.on{display:inline-flex}
.tools{display:flex;gap:5px;padding:0 0 9px;overflow-x:auto;scrollbar-width:none}
.tools::-webkit-scrollbar{display:none}
.tool{flex:none;height:32px;padding:0 10px;border-radius:10px;background:var(--panel);border:1px solid var(--line);color:#cfe0f3;font-size:12px;font-weight:600;display:inline-flex;align-items:center;gap:5px;white-space:nowrap}
.tool b{color:var(--acc)}
.tool.hot{border-color:#7a5f22;background:#2d2410;color:#ffe9c2}
.mystrip{display:flex;align-items:center;gap:7px;padding:4px 0 2px;font-size:12px;color:var(--muted);flex-wrap:wrap}
.chipmini{border:1px solid var(--line);background:var(--panel);border-radius:999px;padding:4px 10px;font-size:12px;color:#cfe0f3;font-weight:600;max-width:70vw;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.chipmini.low{border-color:#7a2c36;background:#2b1116;color:#ffc4c9}
.hidden{display:none!important}
main.wrap{padding-bottom:calc(132px + env(safe-area-inset-bottom))}
#chat{display:flex;flex-direction:column;gap:9px;padding:6px 0 10px}
.olderBtn{display:block;margin:4px auto 8px;padding:8px 14px;border-radius:999px;background:var(--panel);border:1px solid var(--line);color:#b9cbe0;font-size:12px;font-weight:600}
.empty{margin:26px auto;text-align:center;color:var(--muted);font-size:13px;line-height:1.6;padding:0 24px}
.empty .big{font-size:34px;display:block;margin-bottom:8px;opacity:.8}
.msg{display:flex;flex-direction:column;max-width:86%;animation:in .18s ease-out}
.msg.own{align-self:flex-end;align-items:flex-end}
.msg.other{align-self:flex-start;align-items:flex-start}
@keyframes in{from{opacity:0;transform:translateY(4px)}to{opacity:1;transform:none}}
.meta{display:flex;align-items:center;gap:7px;font-size:11px;color:var(--muted);padding:0 4px 4px}
.meta .who{font-weight:700;font-size:12px;color:#b9cbe0}
.msg.own .meta .who{color:var(--acc)}
.badge{display:inline-flex;align-items:center;padding:1px 6px;border-radius:999px;background:#3a1419;border:1px solid #7a2c36;color:#ffb9c0;font-size:10px;font-weight:800;letter-spacing:.3px}
.bubble{padding:10px 13px;border-radius:16px;line-height:1.4;white-space:pre-wrap;word-wrap:break-word;overflow-wrap:anywhere;border:1px solid var(--line);background:var(--panel);box-shadow:0 4px 14px rgba(0,0,0,.18);font-size:15px}
.msg.own .bubble{background:linear-gradient(180deg,#153a2e,#102b23);border-color:#245a44;border-bottom-right-radius:5px}
.msg.other .bubble{border-bottom-left-radius:5px}
.msg.sos .bubble{background:#2b1116;border-color:#7a2c36;box-shadow:0 0 0 1px rgba(255,93,108,.15),0 6px 20px rgba(255,93,108,.12)}
.msg.sos .bubble::before{content:"⚠ ";color:var(--sos);font-weight:800}
.msg.mention .bubble{border-color:#3a6ea8;box-shadow:0 0 0 2px rgba(77,163,255,.28),0 4px 14px rgba(0,0,0,.18)}
.composer{position:fixed;left:0;right:0;bottom:0;z-index:30;background:linear-gradient(0deg,rgba(7,11,17,.99) 70%,rgba(7,11,17,.85));border-top:1px solid rgba(30,42,58,.9);padding:7px 12px calc(8px + env(safe-area-inset-bottom));backdrop-filter:blur(10px)}
.quick{display:flex;gap:6px;overflow-x:auto;padding:0 0 7px;max-width:760px;margin:0 auto;scrollbar-width:none}
.quick::-webkit-scrollbar{display:none}
.qbtn{flex:none;height:31px;padding:0 11px;border-radius:999px;background:#121c29;border:1px solid var(--line);color:#cfe0f3;font-size:12px;font-weight:600;white-space:nowrap}
.qbtn.all{background:#33270f;border-color:#6a5222;color:#ffe7b8}
.composer .inner{max-width:760px;margin:0 auto;display:flex;gap:6px;align-items:center}
#msgInput{flex:1;min-width:0;height:45px;padding:0 13px;border-radius:14px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:16px}
#msgInput:focus{border-color:#2c4c6e}
#sendBtn{height:45px;padding:0 15px;border-radius:14px;background:linear-gradient(180deg,#2b8f6c,#1d6e52);border:1px solid #37a980;color:#f2fff9;font-weight:700;font-size:14px;flex:none}
#sosBtn{height:45px;padding:0 12px;border-radius:14px;background:#3a1419;border:1px solid #7a2c36;color:#ffc4c9;font-weight:800;font-size:13px;letter-spacing:.4px;flex:none}
button:active{transform:translateY(1px)}
.modal{position:fixed;inset:0;z-index:60;background:rgba(3,6,10,.72);backdrop-filter:blur(4px);display:none;align-items:flex-end;justify-content:center}
.modal.open{display:flex}
.sheet{width:100%;max-width:760px;background:var(--bg2);border:1px solid var(--line);border-bottom:0;border-radius:22px 22px 0 0;padding:16px 16px calc(16px + env(safe-area-inset-bottom));max-height:84dvh;overflow:auto;animation:up .2s ease-out}
@keyframes up{from{transform:translateY(24px);opacity:.6}to{transform:none;opacity:1}}
.sheet h2{margin:0 0 4px;font-size:17px}
.sheet h3{margin:14px 0 6px;font-size:13px;color:var(--muted);font-weight:700;text-transform:uppercase;letter-spacing:.5px}
.sheet .hint{color:var(--muted);font-size:12px;line-height:1.5;margin:0 0 12px}
.field{display:flex;gap:7px}
.field input,.field2 input{flex:1;min-width:0;height:44px;padding:0 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:15px}
.field input:focus,.field2 input:focus{border-color:#2c4c6e}
.field2{display:grid;grid-template-columns:1fr 1fr;gap:7px;margin-bottom:7px}
.btn{height:44px;padding:0 16px;border-radius:12px;background:linear-gradient(180deg,#2b8f6c,#1d6e52);border:1px solid #37a980;color:#f2fff9;font-weight:700;font-size:14px;flex:none}
.btn.ghost{background:var(--panel);border-color:var(--line);color:var(--txt);font-weight:600}
.btn.small{height:36px;padding:0 12px;font-size:12px;border-radius:10px}
.btn.red{background:#3a1419;border-color:#7a2c36;color:#ffc4c9}
.counter{text-align:right;font-size:11px;color:var(--muted);margin-top:5px;padding-right:4px}
.users{display:flex;flex-direction:column;gap:8px;margin-top:4px}
.user{display:flex;align-items:center;gap:10px;padding:10px 12px;border-radius:12px;background:var(--panel);border:1px solid var(--line)}
.user .av{width:32px;height:32px;border-radius:10px;display:grid;place-items:center;font-weight:800;font-size:13px;color:#07100c;flex:none}
.user .nm{font-weight:600;font-size:14px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.user .st{font-size:11px;color:var(--muted);margin-top:1px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.user .rm{margin-left:auto;font-size:11px;color:var(--muted);white-space:nowrap}
.user .me{font-size:10px;font-weight:800;color:var(--acc);border:1px solid #245a44;border-radius:999px;padding:1px 6px;margin-left:6px}
.item{display:flex;align-items:center;gap:9px;padding:10px 12px;border-radius:12px;background:var(--panel);border:1px solid var(--line);margin-bottom:7px}
.item .body{flex:1;min-width:0}
.item .t1{font-weight:600;font-size:14px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.item .t2{font-size:11px;color:var(--muted);margin-top:2px;line-height:1.4}
.item .act{display:flex;gap:5px;flex:none}
.presets{display:flex;flex-wrap:wrap;gap:6px;margin:4px 0 10px}
.pbtn{padding:8px 12px;border-radius:999px;background:var(--panel);border:1px solid var(--line);color:#dbe7f5;font-size:13px}
.wpmeta{font-size:12px;color:var(--muted);line-height:1.6;margin:2px 0 8px}
.wpdist{color:var(--acc);font-weight:700}
.arrow{display:inline-block;font-weight:800;color:var(--blue)}
.sosgrid{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:10px}
.sosgrid .sbtn{height:58px;border-radius:14px;font-weight:800;font-size:15px;border:1px solid #7a2c36;background:#2b1116;color:#ffd7db;display:flex;align-items:center;justify-content:center;gap:8px}
.sosgrid .sbtn[data-sos="vatra"]{background:#3a2410;border-color:#7a4f22;color:#ffe3bf}
.sosgrid .sbtn[data-sos="izgubljen"]{background:#14243a;border-color:#2c4c6e;color:#cfe4ff}
.sosgrid .sbtn[data-sos="ozlijedjen"]{background:#2d1430;border-color:#6a2a6d;color:#f0cff5}
#alerts{position:fixed;left:0;right:0;top:0;z-index:90;padding:8px 10px 0;display:flex;flex-direction:column;gap:6px;pointer-events:none}
.banner{pointer-events:auto;width:100%;max-width:760px;margin:0 auto;border-radius:14px;padding:10px 12px;box-shadow:0 14px 36px rgba(0,0,0,.6)}
.sosb{background:#3a0d14;border:1px solid #b33243;animation:sospulse .9s infinite}
.sosb.handled{background:#0f2a20;border-color:#245a44;animation:none}
@keyframes sospulse{50%{box-shadow:0 0 0 3px rgba(255,93,108,.35),0 14px 36px rgba(0,0,0,.6)}}
.brow{display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.btitle{font-weight:800;font-size:15px;letter-spacing:.3px;flex:1;min-width:0}
.bwho{font-size:12px;font-weight:700;color:#ffd7db}
.sosb.handled .bwho{color:#b9f0d8}
.btext{font-size:14px;margin-top:4px;line-height:1.35;word-wrap:break-word;overflow-wrap:anywhere}
.bmeta{font-size:11px;color:#ffb9c0;margin-top:5px}
.sosb.handled .bmeta{color:#8fe0bf}
.bbtns{display:flex;gap:6px;margin-top:8px;flex-wrap:wrap}
.bbtn{height:36px;padding:0 13px;border-radius:10px;font-size:13px;font-weight:700;background:#fff2;border:1px solid #fff4;color:#fff}
.bbtn.primary{background:linear-gradient(180deg,#2b8f6c,#1d6e52);border-color:#37a980;color:#f2fff9}
.rollb{background:#2d2410;border:1px solid #7a5f22;color:#ffe9c2}
.rollb .btitle{color:#ffe9c2}
.rollb .bmeta{color:#e8c98a}
.rollb .bbtn{background:#ffffff14;border-color:#ffffff2e;color:#ffe9c2}
.rollb .bbtn.primary{background:linear-gradient(180deg,#2b8f6c,#1d6e52);border-color:#37a980;color:#f2fff9}
.rollb .bbtn.warn{background:#3a2410;border-color:#8a5a22;color:#ffe3bf}
#toast{position:fixed;left:50%;bottom:calc(128px + env(safe-area-inset-bottom));transform:translate(-50%,10px);z-index:100;background:#1a2432;border:1px solid #32435a;color:#e8eff8;font-size:13px;padding:10px 14px;border-radius:12px;box-shadow:0 10px 30px rgba(0,0,0,.45);opacity:0;pointer-events:none;transition:opacity .2s,transform .2s;max-width:90vw;text-align:center}
#toast.show{opacity:1;transform:translate(-50%,0)}
#toast.err{border-color:#7a2c36;background:#2b1116}
.footer-note{text-align:center;color:#5f7288;font-size:11px;padding:6px 0 2px}
.infogrid{display:grid;grid-template-columns:1fr 1fr;gap:7px;margin-top:6px}
.ibox{padding:9px 11px;border-radius:11px;background:var(--panel);border:1px solid var(--line)}
.ibox .k{font-size:10px;color:var(--muted);text-transform:uppercase;letter-spacing:.4px}
.ibox .v{font-size:14px;font-weight:700;margin-top:2px;word-break:break-word}
/* ---- v4 dodaci ---- */
body.night{--bg:#050101;--bg2:#0a0303;--panel:#120707;--panel2:#160909;--line:#2a1111;--txt:#ffb4a6;--muted:#b5746c;--acc:#ff7f63;--blue:#ff9d7a;--sos:#ff4d4d;--warn:#ffb347;background:radial-gradient(900px 420px at 15% -10%,#2a0d0d 0%,transparent 60%),radial-gradient(700px 380px at 105% 0%,#241008 0%,transparent 55%),var(--bg);background-attachment:fixed}
body.night .msg.own .bubble{background:linear-gradient(180deg,#3a1712,#28100c);border-color:#5a2a20}
body.night .qbtn{background:#1a0a0a;border-color:#2a1111;color:#ffcdc0}
body.night .btn{background:linear-gradient(180deg,#8a3a28,#6a2a1c);border-color:#a04a34}
body.night .tab.active{background:#1f0d0d;border-color:#5a2a20}
body.night .tool{background:#140808;border-color:#2a1111;color:#ffcdc0}
.nightbtn.on{border-color:#7a5f22;background:#2d2410;color:#ffe9c2}
.ctxstrip{display:flex;align-items:center;gap:8px;max-width:760px;margin:0 auto 6px;padding:6px 10px;border-radius:10px;background:#121c29;border:1px solid var(--line);font-size:12px;color:#cfe0f3}
.ctxstrip.dm{border-color:#2c4c6e;background:#101c2a}
.ctxstrip.reply{border-color:#3a5a4a;background:#0f1e18}
.ctxstrip span{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.ctxstrip button{width:24px;height:24px;border-radius:7px;background:#ffffff14;border:1px solid var(--line);color:inherit;flex:none}
body.has-ctx main.wrap{padding-bottom:calc(196px + env(safe-area-inset-bottom))}
.rbtn{width:22px;height:22px;border-radius:7px;background:#ffffff0d;border:1px solid var(--line);color:var(--muted);font-size:11px;display:grid;place-items:center;padding:0;margin-left:2px;flex:none}
.quote{font-size:11px;color:var(--muted);border-left:3px solid #2c4c6e;padding:3px 8px;margin-bottom:5px;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;background:#ffffff08;border-radius:4px;box-sizing:border-box}
.msg.own .quote{border-left-color:#245a44}
.msg.dm .bubble{border-color:#2c4c6e}
.msg.own.dm .bubble{background:linear-gradient(180deg,#15304a,#102338);border-color:#2c4c6e}
.dmtag{display:inline-flex;align-items:center;padding:1px 6px;border-radius:999px;background:#12243a;border:1px solid #2c4c6e;color:#9cc9ff;font-size:10px;font-weight:700}
.searchbar{display:flex;gap:6px;align-items:center;margin:4px 0 2px}
.searchbar input{flex:1;min-width:0;height:38px;padding:0 12px;border-radius:11px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:14px}
.searchbar button{width:38px;height:38px;border-radius:11px;background:var(--panel);border:1px solid var(--line);color:var(--txt)}
.navstrip{display:flex;align-items:center;gap:8px;margin:5px 0 0;padding:7px 11px;border-radius:11px;background:#101c2a;border:1px solid #2c4c6e;font-size:12px;color:#cfe4ff}
.navstrip b{color:var(--acc)}
.navstrip .arrow{color:var(--blue)}
.navstrip button{margin-left:auto;width:24px;height:24px;border-radius:7px;background:#ffffff14;border:1px solid var(--line);color:var(--txt);flex:none}
.item.target{border-color:#3a6ea8;background:#101c2a}
.wpbtns{display:flex;gap:4px;flex:none}
.wpbtns .btn.small{padding:0 9px}
.filein{width:100%;font-size:12px;color:var(--muted);padding:8px;border-radius:10px;background:var(--panel2);border:1px dashed var(--line);margin-bottom:7px}
.adminbox{padding:10px 12px;border-radius:12px;background:var(--panel);border:1px solid var(--line);margin-top:4px}
@media (min-width:700px){.tab{flex:0 0 auto;min-width:112px}.composer .inner{gap:8px}}
</style>
</head>
<body>
<header>
  <div class="wrap">
    <div class="topbar">
      <div class="brand">
        <div class="logo" aria-hidden="true">
          <svg viewBox="0 0 512 512"><path d="M96 148c0-26 21-47 47-47h226c26 0 47 21 47 47v148c0 26-21 47-47 47H246l-92 80v-80h-11c-26 0-47-21-47-47z" fill="#45d39a"/><circle cx="196" cy="222" r="22" fill="#0b1220"/><circle cx="256" cy="222" r="22" fill="#0b1220"/><circle cx="316" cy="222" r="22" fill="#0b1220"/></svg>
        </div>
        <div>
          <h1>mShaNET</h1>
          <div class="sub"><span id="connDot" class="dot connecting"></span><span id="connText">Povezujem...</span></div>
        </div>
      </div>
      <div class="actions">
        <button id="nightBtn" class="iconbtn" title="Noćni režim">🌙</button>
        <button id="soundBtn" class="iconbtn" title="Zvuk">🔊</button>
        <button id="nickChip" class="chip" title="Promijeni nadimak">✏️ <span id="nickLabel">anon</span></button>
      </div>
    </div>
    <nav id="tabs" class="tabs" aria-label="Sobe"></nav>
    <div class="tools">
      <button id="usersBtn" class="tool">👥 <b id="usersCount">0</b></button>
      <button id="boardBtn" class="tool">📋 Tabla</button>
      <button id="wpBtn" class="tool">📍 Tačke</button>
      <button id="rollBtn" class="tool">📢 Prozivka</button>
      <button id="searchBtn" class="tool">🔍</button>
      <button id="moreBtn" class="tool">⋯ Više</button>
    </div>
  </div>
</header>

<div class="wrap mystrip">
  <span>Tvoj status:</span>
  <button id="myStatusBtn" class="chipmini">—</button>
  <span id="battChip" class="chipmini hidden"></span>
</div>

<div class="wrap">
  <div id="navBar" class="navstrip hidden"></div>
  <div id="searchBar" class="searchbar hidden">
    <input id="searchInput" type="text" placeholder="Traži u ovoj sobi..." autocomplete="off">
    <button id="searchClear" type="button">✕</button>
  </div>
</div>

<main class="wrap">
  <button id="olderBtn" class="olderBtn hidden">⟲ Učitaj starije poruke</button>
  <div id="chat" aria-live="polite"></div>
  <div id="empty" class="empty"><span class="big">💬</span>Nema poruka u ovoj sobi.<br>Napiši prvu poruku ispod.</div>
  <div class="footer-note">ESP8266 • off-grid • poruke se čuvaju na uređaju</div>
</main>

<div class="composer">
  <div id="dmStrip" class="ctxstrip dm hidden"><span id="dmStripText"></span><button id="dmStripClear" type="button">✕</button></div>
  <div id="replyStrip" class="ctxstrip reply hidden"><span id="replyStripText"></span><button id="replyStripClear" type="button">✕</button></div>
  <div id="quick" class="quick"></div>
  <div class="inner">
    <input id="msgInput" type="text" maxlength="140" placeholder="Napiši poruku..." autocomplete="off" enterkeyhint="send">
    <button id="sosBtn" type="button">SOS</button>
    <button id="sendBtn" type="button">Pošalji</button>
  </div>
</div>

<div id="alerts"></div>

<!-- Online korisnici -->
<div id="usersModal" class="modal" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>Online <span id="usersCount2" style="color:var(--muted);font-weight:500;font-size:13px"></span></h2>
    <p class="hint">Uređaji povezani na mShaNET u ovom trenutku.</p>
    <div id="usersList" class="users"></div>
  </div>
</div>

<!-- Tabla / statusi -->
<div id="boardModal" class="modal" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>📋 Tabla — ko je gdje</h2>
    <p class="hint">Postavi svoj status da ostali znaju gdje si. Status ostaje zapisan i kad telefon zaspi.</p>
    <h3>Moj status</h3>
    <div id="statusPresets" class="presets"></div>
    <div class="field">
      <input id="statusInput" type="text" maxlength="24" placeholder="npr. Vraćam se do 18h" autocomplete="off">
      <button id="statusSave" class="btn" type="button">Postavi</button>
      <button id="statusClear" class="btn ghost" type="button">Obriši</button>
    </div>
    <h3>Svi statusi</h3>
    <div id="boardList"></div>
  </div>
</div>

<!-- Waypointi -->
<div id="wpModal" class="modal" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>📍 Tačke i orijentacija</h2>
    <p class="hint">Unesi koordinate ručno ili zalijepi oba broja (npr. 44.81234, 17.12345) — automatski se razdvoje. Aplikacija računa distancu i azimut do tačaka.</p>
    <h3>Moja pozicija</h3>
    <div class="field2">
      <input id="wpMyLat" type="text" inputmode="decimal" placeholder="lat npr. 44.81234">
      <input id="wpMyLon" type="text" inputmode="decimal" placeholder="lon npr. 17.12345">
    </div>
    <div class="field">
      <button id="wpGps" class="btn small" type="button">📡 GPS</button>
      <button id="wpPosSave" class="btn small ghost" type="button">Sačuvaj</button>
      <button id="wpCopyPos" class="btn small ghost" type="button">📋 Kopiraj</button>
      <button id="wpPosLoc" class="btn small ghost" type="button">Obriši</button>
    </div>
    <div id="wpGpsInfo" class="wpmeta"></div>
    <div id="wpPosInfo" class="wpmeta"></div>
    <h3>Dodaj tačku</h3>
    <div class="field2">
      <input id="wpName" type="text" maxlength="24" placeholder="Naziv (Kamp, Izvor, Auto...)">
      <input id="wpLat" type="text" inputmode="decimal" placeholder="lat">
    </div>
    <div class="field">
      <input id="wpLon" type="text" inputmode="decimal" placeholder="lon" style="flex:1;min-width:0;height:44px;padding:0 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:15px">
      <button id="wpAdd" class="btn" type="button">Dodaj</button>
    </div>
    <h3>Sačuvane tačke</h3>
    <div id="wpList"></div>
  </div>
</div>

<!-- SOS -->
<div id="sosModal" class="modal" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>🆘 Pošalji SOS</h2>
    <p class="hint">Svi povezani uređaji dobiju alarm (sirena + vibracija) i crveni banner dok neko ne preuzme.</p>
    <input id="sosText" type="text" maxlength="140" placeholder="Kratak opis (opciono)" autocomplete="off" style="width:100%;height:44px;padding:0 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:15px">
    <div class="sosgrid">
      <button class="sbtn" type="button" data-sos="pomoc">🆘 Pomoć</button>
      <button class="sbtn" type="button" data-sos="ozlijedjen">🩹 Ozlijeđen</button>
      <button class="sbtn" type="button" data-sos="vatra">🔥 Vatra</button>
      <button class="sbtn" type="button" data-sos="izgubljen">🧭 Izgubljen</button>
    </div>
    <div style="height:8px"></div>
    <button id="sosCancel" class="btn ghost" type="button" style="width:100%">Otkaži</button>
  </div>
</div>

<!-- Više / info / export -->
<div id="moreModal" class="modal" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>⋯ Više</h2>
    <p class="hint">Stanje uređaja i izvoz chata.</p>
    <div id="moreInfo" class="infogrid"></div>
    <div style="height:10px"></div>
    <div class="field">
      <button id="refreshInfo" class="btn ghost" type="button">Osvježi info</button>
      <button id="exportBtn" class="btn" type="button">⬇ Izvezi chat (.txt)</button>
    </div>
    <h3>Admin</h3>
    <div id="adminLock" class="field">
      <input id="adminPin" type="password" inputmode="numeric" maxlength="8" placeholder="Admin PIN (default 1234)" autocomplete="off" style="flex:1;min-width:0;height:44px;padding:0 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:15px">
      <button id="adminAuth" class="btn small" type="button">Otključaj</button>
    </div>
    <div id="adminPanel" class="hidden">
      <div class="adminbox">
        <div class="field" style="flex-wrap:wrap;gap:6px">
          <button id="adminClear" class="btn small ghost" type="button">Obriši chat</button>
          <button id="adminPanic" class="btn small red" type="button">Panic wipe</button>
          <button id="adminRestart" class="btn small ghost" type="button">Restart</button>
        </div>
        <div class="field" style="margin-top:7px">
          <input id="adminNewPin" type="password" inputmode="numeric" maxlength="8" placeholder="Novi PIN (4–8 cifara)" autocomplete="off" style="flex:1;min-width:0;height:40px;padding:0 12px;border-radius:11px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:14px">
          <button id="adminSetPin" class="btn small ghost" type="button">Promijeni PIN</button>
        </div>
        <div class="field" style="margin-top:7px">
          <input id="adminNewAp" type="password" maxlength="32" placeholder="Nova WiFi (AP) šifra, 8–32" autocomplete="new-password" style="flex:1;min-width:0;height:40px;padding:0 12px;border-radius:11px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:14px">
          <button id="adminSetAp" class="btn small ghost" type="button">Promijeni AP</button>
        </div>
        <div class="hint" style="margin-top:6px">Promjena AP šifre odspaja sve uređaje — spoji ih ponovo sa novom šifrom.</div>
      </div>
      <h3>OTA update firmware-a</h3>
      <form id="otaForm" method="POST" action="/update" enctype="multipart/form-data">
        <input type="hidden" name="pin" id="otaPin" value="">
        <input type="file" name="firmware" id="otaFile" accept=".bin,application/octet-stream" class="filein">
        <button id="otaBtn" type="submit" class="btn small" style="width:100%">⬆ Upload firmware (.bin)</button>
      </form>
      <p class="hint">Tokom uploada ne prekidaj napajanje. Uređaj se sam restartuje i stranica će se osvježiti.</p>
    </div>
    <h3>Zvuk i alarm</h3>
    <p class="hint">Dodirni bilo gdje na stranicu da otključaš zvuk u browseru. Alarm radi dok je stranica otvorena (preporuka: dodaj na home screen i ostavi otvoreno).</p>
  </div>
</div>

<!-- Nadimak -->
<div id="nickModal" class="modal open" role="dialog" aria-modal="true">
  <div class="sheet">
    <h2>Kako se zoveš?</h2>
    <p class="hint">Nadimak vide ostali u chatu (max 18 znakova). Sačuvaće se na ovom uređaju.</p>
    <div class="field">
      <input id="nickInput" type="text" maxlength="18" placeholder="npr. Sha" autocomplete="off" autocapitalize="words" style="flex:1;min-width:0;height:44px;padding:0 12px;border-radius:12px;background:var(--panel2);border:1px solid var(--line);color:var(--txt);outline:none;font-size:16px">
      <button id="nickSave" class="btn" type="button">Uđi</button>
    </div>
    <div id="charCount" class="counter">0/18</div>
  </div>
</div>

<div id="toast" role="status"></div>

<script>
(function(){
'use strict';
const ROOMS=[{id:'opsti',label:'Opšti'},{id:'teren',label:'Teren'},{id:'hitno',label:'Hitno'},{id:'dm',label:'Privatno'}];
const ROOM_LABEL={opsti:'Opšti',teren:'Teren',hitno:'Hitno',dm:'Privatno'};
const SOS_LABEL={pomoc:'Pomoć',ozlijedjen:'Ozlijeđen',vatra:'Vatra',izgubljen:'Izgubljen'};
const STATUS_PRESETS=['U kampu','U šetnji','Na izvoru','Spavam','Vraćam se','Sve OK'];
const QUICK=['Krećem','Stigao','Čekaj','Sve OK','Trebam pomoć','Vraćam se','@all'];
const WS_PORT=81;
const $=id=>document.getElementById(id);
const el={
  chat:$('chat'),empty:$('empty'),tabs:$('tabs'),input:$('msgInput'),send:$('sendBtn'),sos:$('sosBtn'),quick:$('quick'),older:$('olderBtn'),
  connDot:$('connDot'),connText:$('connText'),soundBtn:$('soundBtn'),nightBtn:$('nightBtn'),
  usersBtn:$('usersBtn'),usersCount:$('usersCount'),boardBtn:$('boardBtn'),wpBtn:$('wpBtn'),rollBtn:$('rollBtn'),searchBtn:$('searchBtn'),moreBtn:$('moreBtn'),
  myStatusBtn:$('myStatusBtn'),battChip:$('battChip'),alerts:$('alerts'),navBar:$('navBar'),searchBar:$('searchBar'),searchInput:$('searchInput'),searchClear:$('searchClear'),
  dmStrip:$('dmStrip'),dmStripText:$('dmStripText'),dmStripClear:$('dmStripClear'),replyStrip:$('replyStrip'),replyStripText:$('replyStripText'),replyStripClear:$('replyStripClear'),
  adminLock:$('adminLock'),adminPin:$('adminPin'),adminAuth:$('adminAuth'),adminPanel:$('adminPanel'),adminClear:$('adminClear'),adminPanic:$('adminPanic'),adminRestart:$('adminRestart'),adminNewPin:$('adminNewPin'),adminSetPin:$('adminSetPin'),adminNewAp:$('adminNewAp'),adminSetAp:$('adminSetAp'),
  otaForm:$('otaForm'),otaPin:$('otaPin'),otaFile:$('otaFile'),otaBtn:$('otaBtn'),
  nickChip:$('nickChip'),nickLabel:$('nickLabel'),
  usersModal:$('usersModal'),usersList:$('usersList'),usersCount2:$('usersCount2'),
  boardModal:$('boardModal'),boardList:$('boardList'),statusPresets:$('statusPresets'),statusInput:$('statusInput'),statusSave:$('statusSave'),statusClear:$('statusClear'),
  wpModal:$('wpModal'),wpMyLat:$('wpMyLat'),wpMyLon:$('wpMyLon'),wpPosSave:$('wpPosSave'),wpPosLoc:$('wpPosLoc'),wpPosInfo:$('wpPosInfo'),wpGps:$('wpGps'),wpGpsInfo:$('wpGpsInfo'),wpCopyPos:$('wpCopyPos'),
  wpName:$('wpName'),wpLat:$('wpLat'),wpLon:$('wpLon'),wpAdd:$('wpAdd'),wpList:$('wpList'),
  sosModal:$('sosModal'),sosText:$('sosText'),sosCancel:$('sosCancel'),
  moreModal:$('moreModal'),moreInfo:$('moreInfo'),refreshInfo:$('refreshInfo'),exportBtn:$('exportBtn'),
  nickModal:$('nickModal'),nickInput:$('nickInput'),nickSave:$('nickSave'),charCount:$('charCount'),
  toast:$('toast')
};

let nick=(localStorage.getItem('msha_nick')||'').trim().slice(0,18);
let room='opsti';
let ws=null,retry=0,pingTimer=null,lastIncoming=0;
const seen=new Set();
const store={opsti:[],teren:[],hitno:[],dm:[]};
const unread={opsti:0,teren:0,hitno:0,dm:0};
let oldestId=0,minSeenId=Infinity,olderLoading=false,olderAdded=0;
let searchQuery='';
let dmTarget=null,replyTarget=null;
let navTargetId=parseInt(localStorage.getItem('msha_nav')||'0',10)||0;
let adminUnlocked=false,adminPinVal='';
let presenceData={clients:0,users:[]};
let boardItems=[];
let waypoints=[];
let myPos=null;
try{myPos=JSON.parse(localStorage.getItem('msha_pos')||'null');}catch(e){myPos=null;}
if(!myPos||!isFinite(myPos.lat)||!isFinite(myPos.lon))myPos=null;
let sysInfo=null;
let soundOn=localStorage.getItem('msha_sound')!=='0';
let audioCtx=null,sirenTimer=null;
let sosState={active:false};
let rollState=null,rollTick=null,rollLeftBase=0,rollLeftAt=0,rollDismissedId=0;

// ---------- helpers ----------
function pad(n){return n<10?'0'+n:''+n;}
function fmtWhen(ts){if(!ts)return '';const d=new Date(ts),n=new Date();const hm=pad(d.getHours())+':'+pad(d.getMinutes());if(d.toDateString()===n.toDateString())return hm;const dm=pad(d.getDate())+'.'+pad(d.getMonth()+1)+'.';if(d.getFullYear()===n.getFullYear())return dm+' '+hm;return dm+String(d.getFullYear()).slice(2)+' '+hm;}
function ago(sec){sec=Math.max(0,Math.floor(sec||0));if(sec<60)return sec+'s';const m=Math.floor(sec/60);if(m<60)return m+'min';const h=Math.floor(m/60);if(h<24)return h+'h';return Math.floor(h/24)+'d';}
function nickHue(n){let h=0;for(let i=0;i<n.length;i++)h=(h*31+n.charCodeAt(i))>>>0;return h%360;}
function nickColor(n){return 'hsl('+nickHue(n)+' 68% 72%)';}
function toast(msg,kind){el.toast.textContent=msg;el.toast.className='show'+(kind==='err'?' err':'');clearTimeout(toast._t);toast._t=setTimeout(()=>{el.toast.className='';},2800);}
function openModal(m){m.classList.add('open');}
function closeModal(m){m.classList.remove('open');}

// ---------- audio ----------
function ensureAudio(){try{if(!audioCtx){const AC=window.AudioContext||window.webkitAudioContext;if(AC)audioCtx=new AC();}if(audioCtx&&audioCtx.state==='suspended')audioCtx.resume();}catch(e){}}
function tone(freq,start,dur,type,vol){
  if(!audioCtx)return;
  try{
    const o=audioCtx.createOscillator(),g=audioCtx.createGain();
    const t0=audioCtx.currentTime+start;
    o.type=type||'sine';o.frequency.value=freq;
    g.gain.setValueAtTime(0.0001,t0);
    g.gain.exponentialRampToValueAtTime(vol||0.08,t0+0.012);
    g.gain.exponentialRampToValueAtTime(0.0001,t0+dur);
    o.connect(g);g.connect(audioCtx.destination);
    o.start(t0);o.stop(t0+dur+0.03);
  }catch(e){}
}
function beepMsg(){if(!soundOn||!audioCtx)return;tone(760,0,0.09,'sine',0.06);}
function beepMention(){if(!soundOn||!audioCtx)return;[0,0.13,0.26].forEach((t,i)=>tone(880+i*120,t,0.1,'triangle',0.09));}
function stopSiren(){if(sirenTimer){clearInterval(sirenTimer);sirenTimer=null;}}
function updateSiren(){
  const need=soundOn&&audioCtx&&sosState&&sosState.active&&!sosState.handled;
  if(need&&!sirenTimer){
    let hi=true;
    const tick=function(){
      if(!soundOn||!sosState||!sosState.active||sosState.handled){stopSiren();return;}
      tone(hi?920:680,0,0.42,'square',0.11);hi=!hi;
    };
    tick();sirenTimer=setInterval(tick,470);
  }else if(!need&&sirenTimer){stopSiren();}
}
function updateSoundBtn(){el.soundBtn.textContent=soundOn?'🔊':'🔇';el.soundBtn.title=soundOn?'Zvuk uključen':'Zvuk isključen';}
el.soundBtn.addEventListener('click',function(){
  soundOn=!soundOn;localStorage.setItem('msha_sound',soundOn?'1':'0');
  ensureAudio();updateSoundBtn();updateSiren();
  if(soundOn&&audioCtx){tone(660,0,0.1,'sine',0.08);}
  toast(soundOn?'Zvuk uključen':'Zvuk isključen');
});
function updateNightBtn(){
  const on=document.body.classList.contains('night');
  el.nightBtn.classList.toggle('on',on);
  el.nightBtn.textContent=on?'🔴':'🌙';
  el.nightBtn.title=on?'Noćni režim uključen':'Noćni režim';
}
if(localStorage.getItem('msha_night')==='1')document.body.classList.add('night');
updateNightBtn();
el.nightBtn.addEventListener('click',function(){
  const on=document.body.classList.toggle('night');
  localStorage.setItem('msha_night',on?'1':'0');
  updateNightBtn();toast(on?'Noćni režim uključen':'Noćni režim isključen');
});
['pointerdown','keydown','touchstart'].forEach(ev=>document.addEventListener(ev,ensureAudio,{passive:true}));

// ---------- sobe / tabovi ----------
function buildTabs(){
  el.tabs.innerHTML='';
  ROOMS.forEach(r=>{
    const b=document.createElement('button');b.type='button';b.className='tab'+(r.id===room?' active':'');b.dataset.room=r.id;
    b.appendChild(document.createTextNode(r.label));
    const badge=document.createElement('span');badge.className='b';badge.id='b_'+r.id;b.appendChild(badge);
    b.addEventListener('click',()=>switchRoom(r.id));
    el.tabs.appendChild(b);
  });
  updateTabs();
}
function updateTabs(){
  el.tabs.querySelectorAll('.tab').forEach(b=>b.classList.toggle('active',b.dataset.room===room));
  ROOMS.forEach(r=>{
    const badge=document.getElementById('b_'+r.id);if(!badge)return;
    const n=unread[r.id]||0;badge.textContent=n>99?'99+':String(n);badge.classList.toggle('on',n>0&&r.id!==room);
  });
}
function switchRoom(id){
  if(!ROOMS.some(r=>r.id===id))return;
  room=id;unread[room]=0;
  if(id!=='dm')dmTarget=null;
  if(id!=='dm'&&ws&&ws.readyState===1)send({type:'room',room});
  searchQuery='';el.searchInput.value='';
  renderRoom();updateTabs();updateCtxStrips();
  el.input.placeholder=id==='dm'?(dmTarget?('Privatno za '+dmTarget+'...'):'Privatno — izaberi primaoca u 👥'):'Napiši poruku...';
  window.scrollTo({top:0});
}
function updateCtxStrips(){
  const hasDm=!!dmTarget&&room==='dm';
  el.dmStrip.classList.toggle('hidden',!hasDm);
  if(hasDm)el.dmStripText.textContent='🔒 Privatno → '+dmTarget;
  const hasReply=!!replyTarget;
  el.replyStrip.classList.toggle('hidden',!hasReply);
  if(hasReply)el.replyStripText.textContent='↪ Odgovor za '+(replyTarget.nick||'anon')+': '+(replyTarget.text||'').slice(0,70);
  document.body.classList.toggle('has-ctx',hasDm||hasReply);
}
function setDmTarget(name){
  dmTarget=name||null;
  if(dmTarget){
    room='dm';unread.dm=0;searchQuery='';el.searchInput.value='';
    renderRoom();updateTabs();updateCtxStrips();
    el.input.placeholder='Privatno za '+dmTarget+'...';
    closeModal(el.usersModal);
    setTimeout(()=>el.input.focus(),100);
    toast('Privatno za '+dmTarget);
  }else{
    updateCtxStrips();
    el.input.placeholder=room==='dm'?'Privatno — izaberi primaoca u 👥':'Napiši poruku...';
  }
}

// ---------- brze fraze ----------
function buildQuick(){
  el.quick.innerHTML='';
  QUICK.forEach(q=>{
    const b=document.createElement('button');b.type='button';b.className='qbtn'+(q==='@all'?' all':'');b.textContent=q;
    b.addEventListener('click',()=>quickSend(q));
    el.quick.appendChild(b);
  });
}
function quickSend(q){
  if(!nick){openNick();return;}
  if(q==='@all'){
    if(room==='dm'){toast('Za @all pređi u javnu sobu','err');return;}
    const t=el.input.value.trim();
    const msg='@all '+(t||'Pažnja svima!');
    if(confirm('Poslati svima: "'+msg+'" ?')){
      if(sendChatText(msg)){el.input.value='';}
    }
    return;
  }
  sendChatText(q);
}

// ---------- poruke ----------
function findMsgById(id){
  for(let i=0;i<ROOMS.length;i++){
    const arr=store[ROOMS[i].id]||[];
    for(let j=0;j<arr.length;j++) if(arr[j].id===id) return arr[j];
  }
  return null;
}
function renderRoom(){
  el.chat.innerHTML='';
  let list=store[room]||[];
  if(searchQuery){
    const q=searchQuery.toLowerCase();
    list=list.filter(m=>((m.text||'').toLowerCase().indexOf(q)>=0)||((m.nick||'').toLowerCase().indexOf(q)>=0));
  }
  list.forEach(m=>addMsgEl(m,false));
  el.empty.style.display=list.length?'none':'block';
  updateOlderBtn();
  scrollBottom(false);
}
function addMsgEl(m,animate){
  const own=(m.nick||'')===nick;
  const isDm=!!m.to;
  const row=document.createElement('div');
  let cls='msg '+(own?'own':'other');
  if(m.sos)cls+=' sos';
  if(isDm)cls+=' dm';
  if(!own&&!isDm&&isMention(m))cls+=' mention';
  row.className=cls;
  const meta=document.createElement('div');meta.className='meta';
  const who=document.createElement('span');who.className='who';
  if(isDm)who.textContent=own?('Ti → '+(m.to||'')):((m.nick||'anon')+' → ti');
  else who.textContent=own?'Ti':(m.nick||'anon');
  if(!own)who.style.color=nickColor(m.nick||'anon');
  const tm=document.createElement('span');tm.className='time';tm.textContent=fmtWhen(m._ts);
  meta.appendChild(who);meta.appendChild(tm);
  if(isDm){const dm=document.createElement('span');dm.className='dmtag';dm.textContent='🔒 privatno';meta.appendChild(dm);}
  if(m.sos){const b=document.createElement('span');b.className='badge';b.textContent=(SOS_LABEL[m.sosType]||'SOS').toUpperCase();meta.appendChild(b);}
  const rb=document.createElement('button');rb.type='button';rb.className='rbtn';rb.dataset.rid=String(m.id);rb.title='Odgovori';rb.textContent='↩';meta.appendChild(rb);
  row.appendChild(meta);
  if(m.replyTo){
    const ref=findMsgById(m.replyTo);
    const q=document.createElement('div');q.className='quote';
    q.textContent=ref?('↪ '+(ref.nick||'anon')+': '+(ref.text||'').slice(0,90)):('↪ poruka #'+m.replyTo);
    row.appendChild(q);
  }
  const bubble=document.createElement('div');bubble.className='bubble';bubble.textContent=m.text||'';
  row.appendChild(bubble);
  if(animate)row.style.animation='in .18s ease-out';
  el.chat.appendChild(row);
  el.empty.style.display='none';
}
el.chat.addEventListener('click',function(e){
  const b=e.target.closest('button.rbtn');if(!b)return;
  const id=parseInt(b.dataset.rid,10);
  const m=findMsgById(id);if(!m)return;
  replyTarget={id:m.id,nick:m.nick||'anon',text:m.text||''};
  updateCtxStrips();
  el.input.focus();
});
function isMention(m){
  if(!m||!m.text)return false;
  const t=m.text.toLowerCase();
  if(t.indexOf('@all')>=0)return true;
  if(nick&&t.indexOf('@'+nick.toLowerCase())>=0)return true;
  return false;
}
function nearBottom(){return (window.innerHeight+window.scrollY)>=document.documentElement.scrollHeight-150;}
function scrollBottom(smooth){requestAnimationFrame(()=>{window.scrollTo({top:document.documentElement.scrollHeight,behavior:smooth?'smooth':'auto'});});}
function onIncomingMsg(m){
  if(!m||typeof m.id==='undefined')return;
  if(seen.has(m.id))return;
  seen.add(m.id);
  if(m.id<minSeenId)minSeenId=m.id;
  m._ts=(m.ts&&m.ts>0)?m.ts*1000:(Date.now()-(m.age||0));
  const r=m.to?'dm':(m.room||'opsti');
  const dmToMe=!!m.to&&m.to===nick&&(m.nick||'')!==nick;
  if(!store[r])store[r]=[];
  if(m.hist&&olderLoading){
    store[r].push(m);store[r].sort((a,b)=>a.id-b.id);olderAdded++;return;
  }
  store[r].push(m);store[r].sort((a,b)=>a.id-b.id);
  if(r===room){
    const own=(m.nick||'')===nick;
    const stick=nearBottom()||own||(!searchQuery);
    if(!searchQuery)addMsgEl(m,true);
    if(stick)scrollBottom(true);
    if(!m.hist&&!own){
      if(dmToMe){beepMention();if(navigator.vibrate){try{navigator.vibrate([90,50,90]);}catch(e){}}}
      else if(isMention(m)){beepMention();if(navigator.vibrate){try{navigator.vibrate([80,50,80]);}catch(e){}}}
      else beepMsg();
    }
  }else if(!m.hist){
    unread[r]=(unread[r]||0)+1;updateTabs();
    if(dmToMe||isMention(m))beepMention();
  }
  updateOlderBtn();
}
function updateOlderBtn(){
  const show=(oldestId>0&&minSeenId!==Infinity&&minSeenId>oldestId);
  el.older.classList.toggle('hidden',!show);
  el.older.disabled=!!olderLoading;
  el.older.textContent=olderLoading?'Učitavam starije...':'⟲ Učitaj starije poruke';
}
el.older.addEventListener('click',function(){
  if(olderLoading||minSeenId===Infinity)return;
  olderLoading=true;olderAdded=0;updateOlderBtn();
  if(!send({type:'older',beforeId:minSeenId})){olderLoading=false;updateOlderBtn();toast('Nema veze sa serverom.','err');}
  setTimeout(function(){if(olderLoading){olderLoading=false;olderAdded=0;updateOlderBtn();}},6000);
});

// ---------- presence / status tabla ----------
function renderPresence(){
  const users=Array.isArray(presenceData.users)?presenceData.users:[];
  const count=presenceData.clients||users.length;
  el.usersCount.textContent=String(count);
  el.usersCount2.textContent='('+count+')';
  el.usersList.innerHTML='';
  if(!users.length){
    const p=document.createElement('div');p.className='hint';p.textContent='Još niko nije u chatu.';el.usersList.appendChild(p);return;
  }
  users.forEach(u=>{
    const row=document.createElement('div');row.className='user';
    const nm=u.nick||'anon';
    const av=document.createElement('div');av.className='av';av.textContent=nm.slice(0,1).toUpperCase();av.style.background=nickColor(nm);
    const body=document.createElement('div');body.style.minWidth='0';body.style.flex='1';
    const name=document.createElement('div');name.className='nm';name.textContent=nm;
    if(nm===nick){const me=document.createElement('span');me.className='me';me.textContent='TI';name.appendChild(me);}
    body.appendChild(name);
    const st=boardItems.find(x=>x.nick===nm);
    const stEl=document.createElement('div');stEl.className='st';stEl.textContent=st?st.text:'';
    body.appendChild(stEl);
    row.appendChild(av);row.appendChild(body);
    const rl=ROOMS.find(r=>r.id===u.room);const rm=document.createElement('div');rm.className='rm';rm.textContent=(rl&&rl.id!=='dm')?rl.label:(u.room||'');
    row.appendChild(rm);
    if(nm!==nick){
      const dm=document.createElement('button');dm.type='button';dm.className='btn small ghost';dm.dataset.dm=nm;dm.title='Privatna poruka';dm.textContent='🔒';dm.style.flex='none';
      row.appendChild(dm);
    }
    el.usersList.appendChild(row);
  });
}
function renderBoard(){
  const mine=boardItems.find(x=>x.nick===nick);
  el.myStatusBtn.textContent=mine?mine.text:'—';
  el.boardList.innerHTML='';
  if(!boardItems.length){
    const p=document.createElement('div');p.className='hint';p.textContent='Nema postavljenih statusa.';el.boardList.appendChild(p);
  }else{
    boardItems.forEach(it=>{
      const row=document.createElement('div');row.className='item';
      const av=document.createElement('div');av.className='av';av.textContent=(it.nick||'?').slice(0,1).toUpperCase();av.style.cssText='width:32px;height:32px;border-radius:10px;display:grid;place-items:center;font-weight:800;font-size:13px;color:#07100c;flex:none;background:'+nickColor(it.nick||'anon');
      const body=document.createElement('div');body.className='body';
      const t1=document.createElement('div');t1.className='t1';t1.textContent=(it.nick||'anon')+(it.nick===nick?' (ti)':'');
      const t2=document.createElement('div');t2.className='t2';t2.textContent=it.text+' · prije '+ago(it.age);
      body.appendChild(t1);body.appendChild(t2);
      row.appendChild(av);row.appendChild(body);
      el.boardList.appendChild(row);
    });
  }
  renderPresence();
}
function buildStatusPresets(){
  el.statusPresets.innerHTML='';
  STATUS_PRESETS.forEach(p=>{
    const b=document.createElement('button');b.type='button';b.className='pbtn';b.textContent=p;
    b.addEventListener('click',()=>setMyStatus(p));
    el.statusPresets.appendChild(b);
  });
}
function setMyStatus(text){
  if(!nick){openNick();return;}
  if(!send({type:'status',text:text||''})){toast('Nema veze sa serverom.','err');return;}
  toast(text?('Status: '+text):'Status obrisan');
}

// ---------- waypointi ----------
function parseCoord(v){const s=String(v||'').trim().replace(',','.');if(!s)return NaN;const n=parseFloat(s);return isFinite(n)?n:NaN;}
function geoDistBearing(lat1,lon1,lat2,lon2){
  const R=6371000,toR=Math.PI/180;
  const dLa=(lat2-lat1)*toR,dLo=(lon2-lon1)*toR;
  const a=Math.sin(dLa/2)*Math.sin(dLa/2)+Math.cos(lat1*toR)*Math.cos(lat2*toR)*Math.sin(dLo/2)*Math.sin(dLo/2);
  const dist=2*R*Math.asin(Math.min(1,Math.sqrt(a)));
  const y=Math.sin(dLo)*Math.cos(lat2*toR);
  const x=Math.cos(lat1*toR)*Math.sin(lat2*toR)-Math.sin(lat1*toR)*Math.cos(lat2*toR)*Math.cos(dLo);
  let brg=(Math.atan2(y,x)*180/Math.PI+360)%360;
  return {dist:dist,brg:brg};
}
function compass(deg){const d=['S','SI','I','JI','J','JZ','Z','SZ'];return d[Math.round(deg/45)%8];}
function fmtDist(m){if(m<1000)return Math.round(m)+' m';return (m/1000).toFixed(m<10000?2:1)+' km';}
function renderNavBar(){
  el.navBar.innerHTML='';
  const w=waypoints.find(x=>x.id===navTargetId);
  if(!w){el.navBar.classList.add('hidden');return;}
  el.navBar.classList.remove('hidden');
  const lat=w.latE6/1e6,lon=w.lonE6/1e6;
  const label=document.createElement('span');
  label.appendChild(document.createTextNode('🎯 Cilj: '));
  const b=document.createElement('b');b.textContent=w.name||'Tačka';label.appendChild(b);
  el.navBar.appendChild(label);
  if(myPos){
    const g=geoDistBearing(myPos.lat,myPos.lon,lat,lon);
    const arrow=document.createElement('span');arrow.className='arrow';arrow.textContent='↑';arrow.style.transform='rotate('+g.brg.toFixed(0)+'deg)';
    const info=document.createElement('span');info.textContent=fmtDist(g.dist)+' · '+g.brg.toFixed(0)+'° '+compass(g.brg);
    el.navBar.appendChild(arrow);el.navBar.appendChild(info);
  }else{
    const info=document.createElement('span');info.textContent='unesi poziciju za distancu';el.navBar.appendChild(info);
  }
  const x=document.createElement('button');x.type='button';x.textContent='✕';x.title='Ukloni cilj';
  x.addEventListener('click',function(){navTargetId=0;localStorage.removeItem('msha_nav');renderWp();renderNavBar();});
  el.navBar.appendChild(x);
}
function renderWp(){
  el.wpPosInfo.textContent=myPos?('Tvoja pozicija: '+myPos.lat.toFixed(5)+', '+myPos.lon.toFixed(5)):'Unesi svoju poziciju (lat, lon) za računanje distance i smjera.';
  if(myPos){el.wpMyLat.value=myPos.lat.toFixed(5);el.wpMyLon.value=myPos.lon.toFixed(5);}
  el.wpList.innerHTML='';
  if(!waypoints.length){
    const p=document.createElement('div');p.className='hint';p.textContent='Nema sačuvanih tačaka.';el.wpList.appendChild(p);renderNavBar();return;
  }
  waypoints.forEach(w=>{
    const lat=w.latE6/1e6,lon=w.lonE6/1e6;
    const row=document.createElement('div');row.className='item'+(w.id===navTargetId?' target':'');
    const body=document.createElement('div');body.className='body';
    const t1=document.createElement('div');t1.className='t1';t1.textContent=(w.id===navTargetId?'🎯 ':'')+(w.name||'Tačka');
    const t2=document.createElement('div');t2.className='t2';
    t2.textContent=lat.toFixed(5)+', '+lon.toFixed(5)+(w.by?(' · '+w.by):'');
    body.appendChild(t1);body.appendChild(t2);
    if(myPos){
      const g=geoDistBearing(myPos.lat,myPos.lon,lat,lon);
      const t3=document.createElement('div');t3.className='t2';
      const arrow=document.createElement('span');arrow.className='arrow';arrow.textContent='↑';arrow.style.transform='rotate('+g.brg.toFixed(0)+'deg)';
      const spanD=document.createElement('span');spanD.className='wpdist';spanD.textContent=fmtDist(g.dist);
      t3.appendChild(arrow);t3.appendChild(document.createTextNode(' '+spanD.textContent+' · '+g.brg.toFixed(0)+'° '+compass(g.brg)));
      body.appendChild(t3);
    }
    row.appendChild(body);
    const act=document.createElement('div');act.className='wpbtns';
    const bt=document.createElement('button');bt.type='button';bt.className='btn small ghost';bt.dataset.act='target';bt.dataset.id=w.id;bt.title='Postavi kao cilj';bt.textContent='🎯';
    const bs=document.createElement('button');bs.type='button';bs.className='btn small ghost';bs.dataset.act='send';bs.dataset.id=w.id;bs.title='Pošalji u chat';bs.textContent='📨';
    const bd=document.createElement('button');bd.type='button';bd.className='btn small red';bd.dataset.act='del';bd.dataset.id=w.id;bd.title='Obriši';bd.textContent='✕';
    act.appendChild(bt);act.appendChild(bs);act.appendChild(bd);row.appendChild(act);
    el.wpList.appendChild(row);
  });
  renderNavBar();
}
el.wpList.addEventListener('click',function(e){
  const b=e.target.closest('button[data-act]');if(!b)return;
  const id=parseInt(b.dataset.id,10);
  const w=waypoints.find(x=>x.id===id);if(!w)return;
  if(b.dataset.act==='del'){send({type:'wp_del',id:id});return;}
  if(b.dataset.act==='target'){navTargetId=id;localStorage.setItem('msha_nav',String(id));renderWp();toast('Cilj: '+(w.name||'Tačka'));return;}
  if(b.dataset.act==='send'){
    const lat=(w.latE6/1e6).toFixed(5),lon=(w.lonE6/1e6).toFixed(5);
    const txt='📍 '+(w.name||'Tačka')+': '+lat+', '+lon;
    if(send({type:'msg',text:txt,sos:false}))toast('Poslano u chat');else toast('Nema veze sa serverom.','err');
  }
});
el.wpPosSave.addEventListener('click',function(){
  const lat=parseCoord(el.wpMyLat.value),lon=parseCoord(el.wpMyLon.value);
  if(isNaN(lat)||isNaN(lon)||lat<-90||lat>90||lon<-180||lon>180){toast('Neispravne koordinate','err');return;}
  myPos={lat:lat,lon:lon};localStorage.setItem('msha_pos',JSON.stringify(myPos));renderWp();toast('Pozicija sačuvana');
});
el.wpPosLoc.addEventListener('click',function(){
  myPos=null;localStorage.removeItem('msha_pos');el.wpMyLat.value='';el.wpMyLon.value='';el.wpGpsInfo.textContent='';renderWp();
});
el.wpCopyPos.addEventListener('click',function(){
  let lat=myPos?myPos.lat:parseCoord(el.wpMyLat.value),lon=myPos?myPos.lon:parseCoord(el.wpMyLon.value);
  if(isNaN(lat)||isNaN(lon)){toast('Nema pozicije za kopiranje','err');return;}
  const txt=lat.toFixed(6)+', '+lon.toFixed(6);
  if(copyText(txt))toast('Kopirano: '+txt);else toast('Kopiranje nije uspjelo','err');
});
function dmsToDec(d,m,s,hemi){
  let v=parseFloat(String(d).replace(',','.'))||0;
  v+=(parseFloat(String(m||0).replace(',','.'))||0)/60;
  v+=(parseFloat(String(s||0).replace(',','.'))||0)/3600;
  if(hemi==='S'||hemi==='W')v=-v;
  return v;
}
function parsePair(text){
  let s=String(text||'').trim();
  s=s.replace(/^geo:\s*/i,'');
  // DMS: 44°48'44.4"N 17°07'24.4"E (ili bez sekundi 44°48.3'N)
  const dms=s.match(/(\d{1,3})\s*[°º]\s*(\d{1,2}(?:[.,]\d+)?)?\s*['′]?\s*(\d{1,2}(?:[.,]\d+)?)?\s*["″]?\s*([NS])[\s,;]*(\d{1,3})\s*[°º]\s*(\d{1,2}(?:[.,]\d+)?)?\s*['′]?\s*(\d{1,2}(?:[.,]\d+)?)?\s*["″]?\s*([EW])/i);
  if(dms){
    const lat=dmsToDec(dms[1],dms[2],dms[3],dms[4].toUpperCase());
    const lon=dmsToDec(dms[5],dms[6],dms[7],dms[8].toUpperCase());
    if(isFinite(lat)&&isFinite(lon)&&Math.abs(lat)<=90&&Math.abs(lon)<=180)return {lat:lat,lon:lon};
  }
  // decimalni par: 44.81234, 17.12345  |  44,81234, 17,12345  |  sa N/S/E/W
  const clean=s.replace(/[°º]/g,' ');
  const m=clean.match(/(-?\d{1,3}(?:[.,]\d+)?)\s*([NS])?\s*[,;\s]+\s*(-?\d{1,3}(?:[.,]\d+)?)\s*([EW])?/i);
  if(!m)return null;
  let lat=parseFloat(m[1].replace(',','.')),lon=parseFloat(m[3].replace(',','.'));
  if(m[2]&&m[2].toUpperCase()==='S')lat=-Math.abs(lat);
  if(m[4]&&m[4].toUpperCase()==='W')lon=-Math.abs(lon);
  if(!isFinite(lat)||!isFinite(lon)||lat<-90||lat>90||lon<-180||lon>180)return null;
  return {lat:lat,lon:lon};
}
function copyText(t){
  try{if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(t).catch(function(){});return true;}}catch(e){}
  try{
    const ta=document.createElement('textarea');ta.value=t;ta.style.position='fixed';ta.style.left='-9999px';
    document.body.appendChild(ta);ta.select();document.execCommand('copy');ta.remove();return true;
  }catch(e){return false;}
}
function attachPairPaste(inLat,inLon){
  [inLat,inLon].forEach(function(inp){
    inp.addEventListener('paste',function(e){
      const cd=e.clipboardData||window.clipboardData;
      const txt=cd?cd.getData('text'):'';
      const pair=parsePair(txt);
      if(pair){
        e.preventDefault();
        inLat.value=pair.lat.toFixed(6);inLon.value=pair.lon.toFixed(6);
        inLat.dispatchEvent(new Event('input'));inLon.dispatchEvent(new Event('input'));
        toast('Koordinate učitane');
      }
    });
  });
}
function getPhoneLocation(cb){
  if(!navigator.geolocation){cb(null,'unsupported');return;}
  let done=false;
  const timer=setTimeout(function(){if(!done){done=true;cb(null,'timeout');}},13000);
  try{
    navigator.geolocation.getCurrentPosition(function(pos){
      if(done)return;done=true;clearTimeout(timer);
      cb({lat:pos.coords.latitude,lon:pos.coords.longitude,acc:pos.coords.accuracy||0},null);
    },function(err){
      if(done)return;done=true;clearTimeout(timer);
      cb(null,(err&&err.code===1)?'denied':(err&&err.code===3?'timeout':'unavailable'));
    },{enableHighAccuracy:true,timeout:10000,maximumAge:0});
  }catch(e){if(!done){done=true;clearTimeout(timer);cb(null,'unavailable');}}
}
function prefillAddFromMyPos(){
  if(myPos&&!el.wpLat.value&&!el.wpLon.value){el.wpLat.value=myPos.lat.toFixed(6);el.wpLon.value=myPos.lon.toFixed(6);}
}
el.wpGps.addEventListener('click',function(){
  el.wpGpsInfo.textContent='Tražim GPS lokaciju telefona...';
  getPhoneLocation(function(pos,err){
    if(!pos){
      let m;
      if(err==='denied')m='Browser je blokirao GPS (stranica je http://, nije HTTPS). Zalijepi koordinate u polje (npr. 44.81234, 17.12345) — automatski se razdvoje.';
      else if(err==='timeout')m='GPS nije odgovorio na vrijeme. Probaj ponovo ili zalijepi koordinate.';
      else m='GPS nije dostupan na ovom uređaju/browseru. Zalijepi koordinate ručno.';
      el.wpGpsInfo.textContent=m;toast('GPS nedostupan','err');return;
    }
    myPos={lat:pos.lat,lon:pos.lon};
    localStorage.setItem('msha_pos',JSON.stringify(myPos));
    el.wpGpsInfo.textContent='GPS: '+pos.lat.toFixed(5)+', '+pos.lon.toFixed(5)+(pos.acc?(' (±'+Math.round(pos.acc)+' m)'):'');
    if(!el.wpLat.value&&!el.wpLon.value){el.wpLat.value=pos.lat.toFixed(6);el.wpLon.value=pos.lon.toFixed(6);}
    renderWp();toast('Lokacija učitana sa telefona');
  });
});
attachPairPaste(el.wpMyLat,el.wpMyLon);
attachPairPaste(el.wpLat,el.wpLon);
el.wpAdd.addEventListener('click',function(){
  const name=el.wpName.value.trim();
  const lat=parseCoord(el.wpLat.value),lon=parseCoord(el.wpLon.value);
  if(!name){toast('Unesi naziv tačke','err');return;}
  if(isNaN(lat)||isNaN(lon)||lat<-90||lat>90||lon<-180||lon>180||(lat===0&&lon===0)){toast('Neispravne koordinate','err');return;}
  if(!send({type:'wp_add',name:name,lat:lat,lon:lon})){toast('Nema veze sa serverom.','err');return;}
  el.wpName.value='';el.wpLat.value='';el.wpLon.value='';
});

// ---------- SOS ----------
function handleSos(d){
  const wasActive=sosState&&sosState.active;
  sosState=d||{active:false};
  renderSosBanner();updateSiren();
  if(d&&d.active&&!d.handled){
    if(!wasActive&&navigator.vibrate){try{navigator.vibrate([150,80,150]);}catch(e){}}
    if(!audioCtx)toast('Dodirni ekran da uključiš alarm zvuk','err');
  }
}
function renderSosBanner(){
  const old=document.getElementById('sosBanner');if(old)old.remove();
  if(!sosState||!sosState.active)return;
  const d=sosState;
  const box=document.createElement('div');box.id='sosBanner';box.className='banner sosb'+(d.handled?' handled':'');
  const r1=document.createElement('div');r1.className='brow';
  const t=document.createElement('div');t.className='btitle';t.textContent='🆘 SOS · '+(SOS_LABEL[d.sosType]||'Pomoć');
  const w=document.createElement('div');w.className='bwho';w.textContent=d.by||'anon';
  r1.appendChild(t);r1.appendChild(w);
  const tx=document.createElement('div');tx.className='btext';tx.textContent=d.text||'SOS';
  const acks=Array.isArray(d.acks)?d.acks:[];
  const meta=document.createElement('div');meta.className='bmeta';
  meta.textContent=d.handled?('Preuzeo: '+acks.join(', ')):'Alarm traje — niko nije preuzeo';
  const btns=document.createElement('div');btns.className='bbtns';
  if(!d.handled&&acks.indexOf(nick)<0){
    const b=document.createElement('button');b.type='button';b.className='bbtn primary';b.dataset.sosAct='ack';b.textContent='Preuzimam';btns.appendChild(b);
  }
  const b2=document.createElement('button');b2.type='button';b2.className='bbtn';b2.dataset.sosAct='close';b2.textContent='Zatvori SOS';btns.appendChild(b2);
  box.appendChild(r1);box.appendChild(tx);box.appendChild(meta);box.appendChild(btns);
  box.addEventListener('click',function(e){
    const b=e.target.closest('button[data-sos-act]');if(!b)return;
    if(b.dataset.sosAct==='ack')send({type:'sos_ack',id:sosState.id});
    else if(b.dataset.sosAct==='close')send({type:'sos_clear',id:sosState.id});
  });
  el.alerts.appendChild(box);
}
function openSosModal(){ensureAudio();el.sosText.value='';openModal(el.sosModal);}
function sendSos(type){
  const label=SOS_LABEL[type]||'SOS';
  const txt=el.sosText.value.trim()||label;
  if(!send({type:'msg',text:txt,sos:true,sosType:type})){toast('Nema veze sa serverom.','err');return;}
  closeModal(el.sosModal);el.sosText.value='';
}
document.querySelectorAll('#sosModal .sbtn').forEach(b=>b.addEventListener('click',()=>sendSos(b.dataset.sos)));
el.sosCancel.addEventListener('click',()=>closeModal(el.sosModal));

// ---------- prozivka ----------
function rollLeftSec(){
  if(!rollState||!rollState.active)return 0;
  const el2=Date.now()-rollLeftAt;
  return Math.max(0,rollLeftBase-el2/1000);
}
function stopRollTick(){if(rollTick){clearInterval(rollTick);rollTick=null;}}
function handleRoll(d){
  rollState=d||null;
  if(!rollState)return;
  if(rollState.active){
    rollDismissedId=0;
    rollLeftBase=rollState.left||0;rollLeftAt=Date.now();
    if(!rollTick)rollTick=setInterval(rollTickFn,300);
  }else{
    stopRollTick();
  }
  renderRollBanner();
  updateRollToolBtn();
}
function rollTickFn(){
  const s=document.getElementById('rollCountdown');
  if(s){const l=rollLeftSec();s.textContent=Math.floor(l/60)+':'+pad(Math.floor(l%60));}
  if(rollState&&rollState.active&&rollLeftSec()<=0)stopRollTick();
}
function updateRollToolBtn(){
  el.rollBtn.classList.toggle('hot',!!(rollState&&rollState.active));
}
function renderRollBanner(){
  const old=document.getElementById('rollBanner');if(old)old.remove();
  if(!rollState)return;
  if(!rollState.active&&(!rollState.finished||rollState.id===rollDismissedId))return;
  const d=rollState;
  const box=document.createElement('div');box.id='rollBanner';box.className='banner rollb';
  const r1=document.createElement('div');r1.className='brow';
  const t=document.createElement('div');t.className='btitle';
  const resps=Array.isArray(d.responses)?d.responses:[];
  if(d.active){
    t.textContent='📢 PROZIVKA — Jesi li OK?';
    const cd=document.createElement('div');cd.className='bwho';cd.id='rollCountdown';
    const l=rollLeftSec();cd.textContent=Math.floor(l/60)+':'+pad(Math.floor(l%60));
    r1.appendChild(t);r1.appendChild(cd);
    const mine=resps.find(x=>x.nick===nick);
    const answered=mine&&mine.ok>=0;
    const answeredCount=resps.filter(x=>x.ok>=0).length;
    const meta=document.createElement('div');meta.className='bmeta';
    meta.textContent='Pokrenuo: '+(d.by||'?')+' · odgovorilo '+answeredCount+'/'+resps.length+(answered?' · tvoj odgovor: '+(mine.ok===1?'OK':'Trebam pomoć'):'');
    box.appendChild(r1);box.appendChild(meta);
    const btns=document.createElement('div');btns.className='bbtns';
    if(!answered){
      const b1=document.createElement('button');b1.type='button';b1.className='bbtn primary';b1.dataset.rollAct='ok';b1.textContent='OK sam';btns.appendChild(b1);
      const b2=document.createElement('button');b2.type='button';b2.className='bbtn warn';b2.dataset.rollAct='help';b2.textContent='Trebam pomoć';btns.appendChild(b2);
    }
    const b3=document.createElement('button');b3.type='button';b3.className='bbtn';b3.dataset.rollAct='end';b3.textContent='Završi';btns.appendChild(b3);
    box.appendChild(btns);
  }else{
    t.textContent='📢 Prozivka završena';
    r1.appendChild(t);
    const okList=resps.filter(x=>x.ok===1).map(x=>x.nick);
    const helpList=resps.filter(x=>x.ok===0).map(x=>x.nick);
    const noList=resps.filter(x=>x.ok<0).map(x=>x.nick);
    const meta=document.createElement('div');meta.className='bmeta';
    meta.textContent='OK: '+(okList.join(', ')||'—')+' · Pomoć: '+(helpList.join(', ')||'—')+' · Bez odgovora: '+(noList.join(', ')||'—');
    box.appendChild(r1);box.appendChild(meta);
    const btns=document.createElement('div');btns.className='bbtns';
    const b=document.createElement('button');b.type='button';b.className='bbtn';b.dataset.rollAct='dismiss';b.textContent='Zatvori';btns.appendChild(b);
    box.appendChild(btns);
  }
  box.addEventListener('click',function(e){
    const b=e.target.closest('button[data-roll-act]');if(!b)return;
    const a=b.dataset.rollAct;
    if(a==='ok')send({type:'roll_answer',ok:true});
    else if(a==='help')send({type:'roll_answer',ok:false});
    else if(a==='end')send({type:'roll_end'});
    else if(a==='dismiss'){rollDismissedId=rollState.id||0;renderRollBanner();}
  });
  el.alerts.appendChild(box);
}
el.rollBtn.addEventListener('click',function(){
  if(!nick){openNick();return;}
  if(rollState&&rollState.active){toast('Prozivka je već u toku');return;}
  if(confirm('Pokreni prozivku (2 minute)? Svi povezani dobiju pitanje "Jesi li OK?".')){
    send({type:'roll_start',minutes:2});
  }
});

// ---------- nadimak ----------
function openNick(){el.nickInput.value=nick;el.charCount.textContent=nick.length+'/18';openModal(el.nickModal);setTimeout(()=>el.nickInput.focus(),80);}
function saveNick(){
  const v=el.nickInput.value.trim().slice(0,18);
  if(!v){toast('Unesi nadimak.','err');el.nickInput.focus();return;}
  nick=v;localStorage.setItem('msha_nick',nick);
  el.nickLabel.textContent=nick;closeModal(el.nickModal);el.nickInput.blur();
  renderBoard();renderRollBanner();renderSosBanner();
  if(ws&&ws.readyState===1)send({type:'hello',nick:nick,room:room,now:Date.now()});
}
el.nickInput.addEventListener('input',()=>{el.charCount.textContent=el.nickInput.value.length+'/18';});
el.nickInput.addEventListener('keydown',e=>{if(e.key==='Enter'){e.preventDefault();saveNick();}});
el.nickSave.addEventListener('click',saveNick);
el.nickChip.addEventListener('click',openNick);

// ---------- WebSocket ----------
function send(obj){if(ws&&ws.readyState===1){try{ws.send(JSON.stringify(obj));return true;}catch(e){return false;}}return false;}
function setConn(state){el.connDot.className='dot '+state;el.connText.textContent=state==='online'?'Uživo':state==='connecting'?'Povezujem...':'Prekinuto — pokušavam ponovo';}
function connect(){
  if(ws&&(ws.readyState===0||ws.readyState===1))return;
  setConn('connecting');
  let sock;
  try{sock=new WebSocket('ws://'+location.hostname+':'+WS_PORT+'/');}catch(e){setConn('offline');setTimeout(connect,1200);return;}
  ws=sock;
  sock.onopen=function(){
    if(ws!==sock)return;
    retry=0;setConn('online');lastIncoming=Date.now();
    if(nick)send({type:'hello',nick:nick,room:room,now:Date.now()});
    startPing();
  };
  sock.onmessage=function(ev){
    if(ws!==sock)return;
    lastIncoming=Date.now();
    let d;try{d=JSON.parse(ev.data);}catch(e){return;}
    handle(d);
  };
  sock.onclose=function(){
    if(ws!==sock)return;
    stopPing();ws=null;setConn('offline');
    adminUnlocked=false;adminPinVal='';
    el.adminPanel.classList.add('hidden');el.adminLock.classList.remove('hidden');
    retry++;const delay=Math.min(4000,400+retry*500);
    setTimeout(connect,delay);
  };
  sock.onerror=function(){};
}
function handle(d){
  if(!d||!d.type)return;
  if(d.type==='welcome'){
    if(typeof d.oldestId==='number')oldestId=d.oldestId;
    updateOlderBtn();
  }else if(d.type==='msg'){onIncomingMsg(d);}
  else if(d.type==='older_done'){
    olderLoading=false;
    if(typeof d.oldestId==='number')oldestId=d.oldestId;
    if(olderAdded>0){
      const beforeH=document.documentElement.scrollHeight,y=window.scrollY;
      renderRoom();
      const afterH=document.documentElement.scrollHeight;
      window.scrollTo(0,y+(afterH-beforeH));
    }
    olderAdded=0;updateOlderBtn();
  }
  else if(d.type==='presence'){presenceData=d;renderPresence();}
  else if(d.type==='board'){
    boardItems=Array.isArray(d.items)?d.items:[];renderBoard();
    if(el.boardModal.classList.contains('open'))renderBoardModalOpen();
  }
  else if(d.type==='waypoints'){waypoints=Array.isArray(d.items)?d.items:[];renderWp();}
  else if(d.type==='sos'){handleSos(d);}
  else if(d.type==='roll'){handleRoll(d);}
  else if(d.type==='hello'){if(d.ok&&d.nick){el.nickLabel.textContent=nick;}}
  else if(d.type==='cleared'){
    ROOMS.forEach(r=>{store[r.id]=[];unread[r.id]=0;});
    seen.clear();minSeenId=Infinity;oldestId=0;olderLoading=false;olderAdded=0;
    updateTabs();renderRoom();updateOlderBtn();
    if(d.what==='all'){boardItems=[];waypoints=[];renderBoard();renderWp();}
    toast(d.what==='all'?'Svi podaci obrisani':'Chat obrisan');
  }
  else if(d.type==='admin'){
    if(d.auth&&d.ok){
      adminUnlocked=true;adminPinVal=el.adminPin.value.trim();
      el.adminLock.classList.add('hidden');el.adminPanel.classList.remove('hidden');
      toast('Admin otključan');
    }else if(d.ok===false){toast(d.msg||'Admin greška','err');}
    else if(d.msg){toast(d.msg);}
  }
  else if(d.type==='error'){toast(d.msg||'Greška servera','err');}
}
function renderBoardModalOpen(){/* renderBoard already called */}
function startPing(){
  stopPing();
  pingTimer=setInterval(function(){
    if(!ws||ws.readyState!==1)return;
    if(Date.now()-lastIncoming>55000){try{ws.close();}catch(e){}return;}
    send({type:'ping',t:Date.now(),now:Date.now()});
  },15000);
}
function stopPing(){if(pingTimer){clearInterval(pingTimer);pingTimer=null;}}

// ---------- slanje ----------
function sendChatText(text,opts){
  opts=opts||{};
  if(!nick){openNick();return false;}
  if(room==='dm'&&!dmTarget&&!opts.noTo){toast('Odaberi primaoca u 👥 Online','err');return false;}
  const payload={type:'msg',text:text,sos:!!opts.sos};
  if(opts.sosType)payload.sosType=opts.sosType;
  if(!opts.noTo&&room==='dm'&&dmTarget)payload.to=dmTarget;
  if(replyTarget&&!opts.noReply)payload.replyTo=replyTarget.id;
  if(!send(payload)){toast('Nema veze sa serverom.','err');return false;}
  if(!opts.noReply){replyTarget=null;updateCtxStrips();}
  return true;
}
function sendNormal(){
  const t=el.input.value.trim();if(!t)return;
  if(sendChatText(t)){el.input.value='';el.input.focus();}
}
el.send.addEventListener('click',sendNormal);
el.sos.addEventListener('click',openSosModal);
el.input.addEventListener('keydown',function(e){if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();sendNormal();}});

// ---------- modali (zatvaranje klikom van) ----------
[el.usersModal,el.boardModal,el.wpModal,el.sosModal,el.moreModal].forEach(m=>{
  m.addEventListener('click',function(e){if(e.target===m)closeModal(m);});
});
el.usersBtn.addEventListener('click',()=>{renderPresence();openModal(el.usersModal);});
el.boardBtn.addEventListener('click',()=>{renderBoard();openModal(el.boardModal);});
el.myStatusBtn.addEventListener('click',()=>{renderBoard();openModal(el.boardModal);});
el.wpBtn.addEventListener('click',()=>{renderWp();prefillAddFromMyPos();openModal(el.wpModal);});
el.moreBtn.addEventListener('click',()=>{renderInfo();openModal(el.moreModal);fetchInfo();});
el.usersList.addEventListener('click',function(e){const b=e.target.closest('button[data-dm]');if(!b)return;setDmTarget(b.dataset.dm);});
el.dmStripClear.addEventListener('click',()=>setDmTarget(null));
el.replyStripClear.addEventListener('click',()=>{replyTarget=null;updateCtxStrips();});
el.searchBtn.addEventListener('click',function(){const hidden=el.searchBar.classList.toggle('hidden');if(!hidden)el.searchInput.focus();else if(searchQuery){searchQuery='';el.searchInput.value='';renderRoom();}});
el.searchInput.addEventListener('input',function(){searchQuery=el.searchInput.value.trim();renderRoom();});
el.searchClear.addEventListener('click',function(){el.searchInput.value='';searchQuery='';renderRoom();el.searchBar.classList.add('hidden');});
el.adminAuth.addEventListener('click',function(){
  const pin=el.adminPin.value.trim();
  if(!pin){toast('Unesi admin PIN','err');return;}
  adminPinVal=pin;
  if(!send({type:'admin_auth',pin:pin}))toast('Nema veze sa serverom.','err');
});
el.adminPin.addEventListener('keydown',e=>{if(e.key==='Enter'){e.preventDefault();el.adminAuth.click();}});
el.adminClear.addEventListener('click',function(){if(!adminUnlocked)return;if(confirm('Obrisati sve poruke u chatu?'))send({type:'admin_cmd',cmd:'clear'});});
el.adminPanic.addEventListener('click',function(){if(!adminUnlocked)return;if(confirm('PANIC WIPE: obrisati poruke, statuse i tačke?'))send({type:'admin_cmd',cmd:'panic'});});
el.adminRestart.addEventListener('click',function(){if(!adminUnlocked)return;if(confirm('Restartovati uređaj?'))send({type:'admin_cmd',cmd:'restart'});});
el.adminSetPin.addEventListener('click',function(){
  if(!adminUnlocked)return;
  const np=el.adminNewPin.value.trim();
  if(!/^\d{4,8}$/.test(np)){toast('PIN: 4–8 cifara','err');return;}
  if(send({type:'admin_cmd',cmd:'setpin',pin:np})){adminPinVal=np;el.adminNewPin.value='';}
});
el.adminSetAp.addEventListener('click',function(){
  if(!adminUnlocked)return;
  const np=el.adminNewAp.value;
  if(np.length<8||np.length>32){toast('AP šifra: 8–32 znaka','err');return;}
  if(!confirm('Promijeniti WiFi (AP) šifru na novu?\n\nSvi uređaji se odspajaju i moraju se ponovo spojiti sa novom šifrom.'))return;
  if(send({type:'admin_cmd',cmd:'setap',pass:np})){el.adminNewAp.value='';toast('AP šifra mijenja se za ~2s...');}
});
el.otaForm.addEventListener('submit',function(e){
  if(!adminUnlocked||!adminPinVal){e.preventDefault();toast('Prvo otključaj admin PIN','err');return;}
  if(!el.otaFile.files||!el.otaFile.files.length){e.preventDefault();toast('Izaberi firmware .bin fajl','err');return;}
  el.otaPin.value=adminPinVal;
  el.otaForm.action='/update?pin='+encodeURIComponent(adminPinVal);
  el.otaBtn.disabled=true;el.otaBtn.textContent='Upload u toku...';
});
el.statusSave.addEventListener('click',()=>{setMyStatus(el.statusInput.value.trim());el.statusInput.value='';});
el.statusClear.addEventListener('click',()=>setMyStatus(''));
el.statusInput.addEventListener('keydown',e=>{if(e.key==='Enter'){e.preventDefault();setMyStatus(el.statusInput.value.trim());el.statusInput.value='';}});

// ---------- info / battery / export ----------
function renderInfo(){
  el.moreInfo.innerHTML='';
  if(!sysInfo){const p=document.createElement('div');p.className='hint';p.textContent='Nema podataka.';el.moreInfo.appendChild(p);return;}
  const rows=[['SSID',sysInfo.ssid||'-'],['IP',sysInfo.ip||'-'],['Uptime',Math.floor((sysInfo.uptime||0)/60)+' min'],['Klijenti',String(sysInfo.clients||0)+' / '+String(sysInfo.softapStations||0)+' na AP'],['Poruke',String(sysInfo.messages||0)],['Heap',Math.round((sysInfo.heap||0)/1024)+' KB']];
  if(sysInfo.battery){rows.push(['Baterija',sysInfo.battery.pct+'% ('+Number(sysInfo.battery.v).toFixed(2)+' V)']);}
  rows.forEach(r=>{
    const b=document.createElement('div');b.className='ibox';
    const k=document.createElement('div');k.className='k';k.textContent=r[0];
    const v=document.createElement('div');v.className='v';v.textContent=r[1];
    b.appendChild(k);b.appendChild(v);el.moreInfo.appendChild(b);
  });
}
function updateBattery(bat){
  if(!bat){el.battChip.classList.add('hidden');return;}
  el.battChip.classList.remove('hidden');
  el.battChip.className='chipmini'+(bat.low?' low':'');
  el.battChip.textContent=(bat.low?'🪫 ':'🔋 ')+bat.pct+'%';
}
async function fetchInfo(){
  try{
    const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw new Error('http');
    const d=await r.json();sysInfo=d;renderInfo();updateBattery(d.battery||null);
  }catch(e){}
}
el.refreshInfo.addEventListener('click',fetchInfo);
function exportChat(){
  const all=[];
  Object.keys(store).forEach(r=>store[r].forEach(m=>all.push(m)));
  all.sort((a,b)=>a.id-b.id);
  if(!all.length){toast('Nema poruka za izvoz','err');return;}
  const lines=[];
  all.forEach(m=>{
    const d=new Date(m._ts||Date.now());
    const dt=pad(d.getDate())+'.'+pad(d.getMonth()+1)+'.'+d.getFullYear()+' '+pad(d.getHours())+':'+pad(d.getMinutes());
    lines.push('['+dt+'] '+ROOM_LABEL[m.room||'opsti']+' | '+(m.nick||'anon')+(m.sos?' [SOS:'+(SOS_LABEL[m.sosType]||'SOS')+']':'')+': '+(m.text||''));
  });
  const blob=new Blob([lines.join('\r\n')],{type:'text/plain;charset=utf-8'});
  const a=document.createElement('a');a.href=URL.createObjectURL(blob);a.download='mshanet-chat.txt';document.body.appendChild(a);a.click();setTimeout(()=>{URL.revokeObjectURL(a.href);a.remove();},1500);
  toast('Chat izvezen ('+all.length+' poruka)');
}
el.exportBtn.addEventListener('click',exportChat);

document.addEventListener('visibilitychange',function(){
  if(!document.hidden&&(!ws||ws.readyState===1||ws.readyState===3))connect();
  if(!document.hidden)fetchInfo();
});
window.addEventListener('beforeunload',function(){stopPing();stopSiren();stopRollTick();if(ws){try{ws.close();}catch(e){}}});

// ---------- start ----------
buildTabs();buildQuick();buildStatusPresets();updateSoundBtn();
el.nickLabel.textContent=nick||'anon';
if(nick){closeModal(el.nickModal);}else{openNick();}
renderRoom();renderBoard();renderWp();
fetchInfo();setInterval(fetchInfo,30000);
connect();
})();
</script>
</body>
</html>
)HTML";

static const char MANIFEST_JSON[] PROGMEM = R"JSON({"name":"mShaNET","short_name":"mShaNET","description":"Off-grid realtime chat preko ESP8266 WiFi mreže","start_url":"/","scope":"/","display":"standalone","orientation":"portrait","background_color":"#070b11","theme_color":"#070b11","icons":[{"src":"/icon.svg","sizes":"any","type":"image/svg+xml","purpose":"any"}]})JSON";

static const char ICON_SVG[] PROGMEM = R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 512 512"><rect width="512" height="512" rx="112" fill="#0b1220"/><path d="M96 148c0-26 21-47 47-47h226c26 0 47 21 47 47v148c0 26-21 47-47 47H246l-92 80v-80h-11c-26 0-47-21-47-47z" fill="#45d39a"/><circle cx="196" cy="222" r="22" fill="#0b1220"/><circle cx="256" cy="222" r="22" fill="#0b1220"/><circle cx="316" cy="222" r="22" fill="#0b1220"/></svg>)SVG";

// ---------------- HTTP ----------------
static void handleRoot() {
  server.sendHeader("Cache-Control", "no-store, max-age=0");
  server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}
static void handleManifest() {
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "application/manifest+json; charset=utf-8", MANIFEST_JSON);
}
static void handleIcon() {
  server.sendHeader("Cache-Control", "max-age=86400");
  server.send_P(200, "image/svg+xml; charset=utf-8", ICON_SVG);
}
static void handleStatus() {
  uint8_t active = 0;
  for (uint8_t i = 0; i < WS_SLOTS; i++) if (clients[i].active && clients[i].hasHello) active++;

  JsonDocument doc;
  doc["ok"]             = true;
  doc["name"]           = "mShaNET";
  doc["version"]        = 4;
  doc["ssid"]           = AP_SSID;
  doc["ip"]             = WiFi.softAPIP().toString();
  doc["wsPort"]         = WS_PORT;
  doc["clients"]        = active;
  doc["softapStations"] = WiFi.softAPgetStationNum();
  doc["messages"]       = msgCount;
  doc["stored"]         = storeCount;
  doc["nextId"]         = (unsigned long)nextId;
  doc["uptime"]         = (unsigned long)(millis() / 1000UL);
  doc["heap"]           = ESP.getFreeHeap();
  float bv; uint8_t bp;
  if (batteryRead(bv, bp)) {
    JsonObject b = doc["battery"].to<JsonObject>();
    b["v"]   = bv;
    b["pct"] = bp;
    b["low"] = (bv < BATTERY_LOW_V);
  }
  JsonArray rooms = doc["rooms"].to<JsonArray>();
  for (uint8_t i = 0; i < ROOM_COUNT; i++) {
    JsonObject r = rooms.add<JsonObject>();
    r["id"]    = ROOM_IDS[i];
    r["label"] = ROOM_LABELS[i];
  }
  String out;
  out.reserve(measureJson(doc) + 1);
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", out);
}

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  delay(150);
  Serial.println();
  Serial.println(F("mShaNET v4 boot (off-grid chat)..."));

  pinMode(LED_PIN, OUTPUT);
  ledWrite(false);
  memset(msgs, 0, sizeof(msgs));
  memset(clients, 0, sizeof(clients));
  memset(statuses, 0, sizeof(statuses));
  memset(wps, 0, sizeof(wps));
  memset(&sos, 0, sizeof(sos));
  memset(rollBy, 0, sizeof(rollBy));

  if (!LittleFS.begin()) {
    Serial.println(F("[FS] LittleFS mount fail, formatiram..."));
    LittleFS.format();
    LittleFS.begin();
  }
  loadStore();
  loadStatuses();
  loadWps();
  loadConfig();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  bool apOk = (strlen(apPassword) >= 8)
    ? WiFi.softAP(AP_SSID, apPassword, AP_CHANNEL, 0, AP_MAX_CLIENTS)
    : WiFi.softAP(AP_SSID, nullptr, AP_CHANNEL, 0, AP_MAX_CLIENTS);
  delay(100);
  Serial.printf("[WIFI] AP %s -> %s (ok=%d, heap=%u)\n", AP_SSID, WiFi.softAPIP().toString().c_str(), (int)apOk, ESP.getFreeHeap());

  webSocket.begin();
  webSocket.onEvent(onWsEvent);
  webSocket.enableHeartbeat(20000, 5000, 2);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/manifest.webmanifest", HTTP_GET, handleManifest);
  server.on("/icon.svg", HTTP_GET, handleIcon);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/favicon.ico", HTTP_GET, []() { server.send(204, "text/plain", ""); });
  server.onNotFound([]() { server.send(404, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"not found\"}"); });
  server.begin();

  Serial.printf("[HTTP] http://%s/  [WS] ws://%s:%u/\n", WiFi.softAPIP().toString().c_str(), WiFi.softAPIP().toString().c_str(), WS_PORT);
  Serial.println(F("Chat spreman (v4)."));
}

void loop() {
  server.handleClient();
  webSocket.loop();

  uint32_t now = millis();

  // mrtvi klijenti
  for (uint8_t i = 0; i < WS_SLOTS; i++) {
    if (clients[i].active && (now - clients[i].lastSeen) > STALE_MS) {
      Serial.printf("[WS] klijent %u ne odgovara, prekidam\n", i + 1);
      clients[i].active   = false;
      clients[i].hasHello = false;
      webSocket.disconnect(i);
      broadcastPresence();
    }
  }

  // prozivka istekla
  if (rollActive && (now - rollStartMs) >= rollDurationMs) rollEnd();

  // SOS istekao (sigurnosni)
  if (sos.active && (now - sos.startedMs) > SOS_TIMEOUT_MS) {
    sos.active = false;
    sendSos(-1);
    Serial.println(F("[SOS] istekao"));
  }

  // odloženi upis poruka
  if (storeDirty && (now - storeDirtyAt) > SAVE_IDLE_MS) saveStore();

  // odgođena primjena nove AP šifre
  if (apApplyAt && (int32_t)(now - apApplyAt) >= 0) {
    apApplyAt = 0;
    Serial.println(F("[WIFI] primjenjujem novu AP šifru"));
    WiFi.softAP(AP_SSID, (strlen(apPassword) >= 8) ? apPassword : nullptr, AP_CHANNEL, 0, AP_MAX_CLIENTS);
  }

  // restart (admin ili nakon OTA)
  if (otaRebootAt && (int32_t)(now - otaRebootAt) >= 0) {
    Serial.println(F("[SYS] restart..."));
    ledWrite(false);
    delay(120);
    ESP.restart();
  }

  ledUpdate();
}
