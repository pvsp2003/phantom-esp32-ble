// PHANTOM — ESP32 BLE broadcasting station
// Dynamic messages, compact encodings, fragmentation, modes A-E,
// serial configuration with settings persisted in flash (NVS).
// (Arduino needs the main file named after its folder; this is "main.cpp".)

#include <Preferences.h>
#include "ble_broadcaster.h"
#include "message_encoder.h"
#include "esp_bt_device.h"
#include "esp_random.h"

#define FW_VERSION "1.0.0"

// ------------------------------------------------------------- config/state
struct Config {
  char name[30];
  char message[MSG_MAX_CHARS + 1];
  Mode mode;
  uint16_t intervalMs;
  int8_t txDbm;
  uint16_t rotateMs;  // modes B/E: time between messages
  bool enabled;       // advertising on/off (START/STOP), survives reboot
};
static const Config DEFAULTS = {"PHANTOM_01", "PHANTOM ONLINE", MODE_DYNAMIC, 200, 3, 5000, true};
static const uint8_t CFG_VERSION = 1;  // bump when Config layout changes
static Config cfg = DEFAULTS;
static Preferences prefs;

static const char *const PLAYLIST[] = {
    "PHANTOM ONLINE", "SYSTEM ACTIVE", "HELLO WORLD", "SECRET MESSAGE", "EXPERIMENTAL MODE"};
static const uint8_t PLAYLIST_LEN = sizeof(PLAYLIST) / sizeof(PLAYLIST[0]);

struct Encoded {
  char text[MSG_MAX_CHARS + 1];
  uint8_t data[MSG_MAX_ENCODED];
  uint8_t len;
  BodyEncoding enc;
  uint8_t frags;
  uint8_t msgId;
};
static Encoded cur = {};

static uint8_t seq = 0;
static uint16_t nodeId = 0;
static uint8_t playlistIdx = 0;
static uint8_t fragCursor = 0;
static uint32_t frameCount = 0;
static uint32_t lastRotate = 0;
static uint8_t lastBody[1 + FRAME_MAX_BODY];  // [type|enc] + body of last frame pushed
static uint8_t lastBodyLen = 0;
static uint32_t restarts = 0;

// PHANTOM service UUID 50484e54-4f4d-4b00-8000-0000000000a1 ("PHNTOM").
// AD fields carry 128-bit UUIDs little-endian, i.e. byte-reversed.
static const uint8_t SERVICE_UUID128[16] = {
    0xa1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x4b, 0x4d, 0x4f, 0x54, 0x4e, 0x48, 0x50};
static const uint8_t NAME_ROOM = ADV_MAX_LEN - (2 + 16) - 2;  // 11 chars beside the UUID

// ------------------------------------------------------------- persistence
static bool validName(const char *s) {
  size_t n = strlen(s);
  if (n < 1 || n > sizeof(cfg.name) - 1) return false;
  for (size_t i = 0; i < n; i++)
    if (s[i] < 0x21 || s[i] > 0x7E) return false;  // printable, no spaces
  return true;
}

static bool validConfig(const Config &c) {
  char err[48];
  return validName(c.name) && validateMessage(c.message, err, sizeof(err)) &&
         c.mode >= MODE_STATIC && c.mode <= MODE_RANDOM &&
         c.intervalMs >= 100 && c.intervalMs <= 10240 &&
         c.txDbm >= -12 && c.txDbm <= 9 && c.rotateMs >= 1000 && c.rotateMs <= 60000;
}

static void saveConfig() {
  prefs.putUChar("ver", CFG_VERSION);
  prefs.putBytes("cfg", &cfg, sizeof(cfg));
}

static void loadConfig() {
  Config c;
  if (prefs.getUChar("ver", 0) == CFG_VERSION &&
      prefs.getBytes("cfg", &c, sizeof(c)) == sizeof(c)) {
    c.name[sizeof(c.name) - 1] = 0;
    c.message[MSG_MAX_CHARS] = 0;
    if (validConfig(c)) {
      cfg = c;
      Serial.println("[cfg] loaded saved settings");
      return;
    }
    Serial.println("[cfg] saved settings invalid, using defaults");
  } else {
    Serial.println("[cfg] no saved settings, using defaults");
  }
  cfg = DEFAULTS;
}

// ------------------------------------------------------------- helpers
static void binDump(const uint8_t *d, uint8_t n) {
  Serial.print("[msg]   bin:");
  for (uint8_t i = 0; i < n && i < 8; i++) {
    Serial.print(' ');
    for (int b = 7; b >= 0; b--) Serial.print((d[i] >> b) & 1);
  }
  Serial.println(n > 8 ? " ..." : "");
}

static bool buildScanResponse(AdvPacket &rsp) {
  rsp.clear();
  uint8_t nameLen = strlen(cfg.name);
  if (nameLen <= NAME_ROOM) rsp.add(AD_NAME_COMPLETE, (const uint8_t *)cfg.name, nameLen);
  else rsp.add(AD_NAME_SHORT, (const uint8_t *)cfg.name, NAME_ROOM);  // standard truncation
  return rsp.add(AD_UUID128_LIST, SERVICE_UUID128, 16);
}

static bool buildAdvert(AdvPacket &adv, const uint8_t *frame, uint8_t frameLen) {
  uint8_t mfr[2 + FRAME_MAX];
  mfr[0] = PHANTOM_COMPANY_ID & 0xFF;
  mfr[1] = PHANTOM_COMPANY_ID >> 8;
  memcpy(mfr + 2, frame, frameLen);
  adv.clear();
  return adv.addByte(AD_FLAGS, 0x06) && adv.add(AD_MANUFACTURER, mfr, 2 + frameLen);
}

// ------------------------------------------------------------- messages
static bool loadMessage(const char *text) {
  char err[48];
  if (!validateMessage(text, err, sizeof(err))) {
    Serial.printf("[msg] REJECTED: %s\n", err);
    return false;
  }
  Encoded e = {};
  int n;
  if (cfg.mode == MODE_STATIC || cfg.mode == MODE_MESSAGE) {
    e.enc = ENC_ASCII;  // human-readable in any BLE scanner app
    n = encodeAscii(text, e.data, sizeof(e.data));
  } else {
    n = encodeSmallest(text, e.data, sizeof(e.data), &e.enc);
  }
  if (n < 0) {
    Serial.println("[msg] REJECTED: cannot encode");
    return false;
  }
  strncpy(e.text, text, MSG_MAX_CHARS);
  e.len = n;
  e.frags = n == 0 ? 1 : (n + FRAG_CHUNK - 1) / FRAG_CHUNK;
  e.msgId = (cur.msgId + 1) & 0x0F;
  cur = e;
  fragCursor = 0;

  size_t ascii = strlen(text);
  Serial.printf("[msg] #%u \"%s\" -> %s %u B (ASCII %u B, %+d%%), %u frag(s)\n",
                cur.msgId, cur.text, encodingName(cur.enc), cur.len, (unsigned)ascii,
                (int)((int)cur.len * 100 / (int)ascii) - 100, cur.frags);
  Serial.print("[msg]   hex:");
  for (uint8_t i = 0; i < cur.len; i++) Serial.printf(" %02X", cur.data[i]);
  Serial.println();
  binDump(cur.data, cur.len);
  return true;
}

static void makeRandomMessage(char *out, size_t cap) {
  static const char *const subj[] = {"SYSTEM", "NODE", "SIGNAL", "BEACON", "LINK",
                                     "SECTOR", "GRID", "STATION", "GHOST", "AGENT"};
  static const char *const call[] = {"ALPHA", "BRAVO", "CHARLIE", "DELTA", "ECHO", "FOXTROT"};
  static const char *const state[] = {"ACTIVE", "NOMINAL", "ONLINE", "STANDBY", "LOCKED",
                                      "CRITICAL", "READY", "LOST", "FOUND", "STEALTH", "CLEAR"};
  snprintf(out, cap, "%s %s %u %s", subj[esp_random() % 10], call[esp_random() % 6],
           (unsigned)(esp_random() % 100), state[esp_random() % 11]);
}

static void reloadForMode() {
  char buf[MSG_MAX_CHARS + 1];
  switch (cfg.mode) {
    case MODE_DYNAMIC: loadMessage(PLAYLIST[playlistIdx]); break;
    case MODE_RANDOM: makeRandomMessage(buf, sizeof(buf)); loadMessage(buf); break;
    default: loadMessage(cfg.message); break;
  }
  lastRotate = millis();
}

// ------------------------------------------------------------- frame scheduler
static uint32_t dwellMs() {  // how long each frame stays on air
  uint32_t d = 3u * cfg.intervalMs;
  return d < 1000 ? 1000 : d;
}

static void pushFrame(PacketType type, BodyEncoding enc, const uint8_t *body, uint8_t bodyLen) {
  // unchanged content -> leave the radio alone, keep the same seq (static beacon)
  uint8_t key = (type << 4) | enc;
  if (lastBodyLen == bodyLen + 1 && lastBody[0] == key && memcmp(lastBody + 1, body, bodyLen) == 0)
    return;
  uint8_t frame[FRAME_MAX];
  uint8_t n = buildFrame(frame, type, ++seq, cfg.mode, enc, body, bodyLen);
  AdvPacket adv;
  if (!n || !buildAdvert(adv, frame, n)) {
    Serial.println("[adv] ERROR frame does not fit, not sent");
    return;
  }
  if (!Broadcaster.setPayload(adv)) {
    Serial.println("[adv] ERROR payload update failed");
    return;
  }
  lastBody[0] = key;
  memcpy(lastBody + 1, body, bodyLen);
  lastBodyLen = bodyLen + 1;
}

static void sendTelemetry() {
  Telemetry t = {nodeId, millis() / 1000, (uint16_t)(ESP.getFreeHeap() / 1024),
                 Broadcaster.txPowerDbm(), Broadcaster.intervalMs(), Broadcaster.errors()};
  uint8_t body[FRAME_MAX_BODY];
  pushFrame(PKT_TELEMETRY, ENC_RAW, body, encodeTelemetry(t, body));
}

static void sendNextFragment() {
  uint8_t idx = fragCursor % cur.frags;
  uint8_t body[FRAME_MAX_BODY];
  body[0] = (cur.msgId << 4) | (idx << 2) | ((cur.frags - 1) & 0x03);
  uint8_t off = idx * FRAG_CHUNK;
  uint8_t chunk = cur.len - off < FRAG_CHUNK ? cur.len - off : FRAG_CHUNK;
  memcpy(body + 1, cur.data + off, chunk);
  pushFrame(PKT_MESSAGE, cur.enc, body, 1 + chunk);
  fragCursor++;
}

static void tick() {
  uint32_t now = millis();
  bool rotating = cfg.mode == MODE_DYNAMIC || cfg.mode == MODE_RANDOM;
  // rotate only after every fragment of the current message went out
  if (rotating && now - lastRotate >= cfg.rotateMs && fragCursor >= cur.frags) {
    if (cfg.mode == MODE_DYNAMIC) playlistIdx = (playlistIdx + 1) % PLAYLIST_LEN;
    reloadForMode();
  }
  frameCount++;
  bool telemetrySlot = (cfg.mode == MODE_DYNAMIC || cfg.mode == MODE_RANDOM ||
                        cfg.mode == MODE_MESSAGE) && frameCount % 4 == 0;
  if (telemetrySlot) sendTelemetry();
  else sendNextFragment();
}

// ------------------------------------------------------------- serial commands
// Every command gets exactly one reply line starting with "OK" or "ERR".
static void printStatus(const char *prefix = "OK") {
  char mac[18];
  Broadcaster.macString(mac);
  Serial.printf("%s STATUS fw=%s state=%s enabled=%d mode=%s name=%s mac=%s interval=%u tx=%d "
                "rotate=%u enc=%s frags=%u seq=%u updates=%lu errors=%lu restarts=%lu "
                "heap=%u uptime=%lu msg=\"%s\"\n",
                prefix, FW_VERSION, Broadcaster.stateName(), cfg.enabled, modeName(cfg.mode), cfg.name,
                mac, cfg.intervalMs, Broadcaster.txPowerDbm(), cfg.rotateMs,
                encodingName(cur.enc), cur.frags, seq, Broadcaster.payloadUpdates(),
                Broadcaster.errors(), restarts, ESP.getFreeHeap(), millis() / 1000, cur.text);
}

static void printHelp() {
  Serial.println("[help] SET_NAME <1-29 chars, no spaces>   SET_MESSAGE <1-64 printable chars>");
  Serial.println("[help] SET_MODE <A|B|C|D|E>  A=static B=dynamic C=message D=binary E=random");
  Serial.println("[help] SET_INTERVAL <100-10240 ms>  SET_TX <-12..9 dBm>  SET_ROTATE <1000-60000 ms>");
  Serial.println("[help] START  STOP  STATUS  RESET (factory defaults)  PING  HELP");
  Serial.println("OK HELP");
}

static bool parseInt(const char *s, long lo, long hi, long *out) {
  if (!*s) return false;
  char *end;
  long v = strtol(s, &end, 10);
  if (*end || v < lo || v > hi) return false;
  *out = v;
  return true;
}

static void handleLine(char *line) {
  while (*line == ' ') line++;
  char *arg = strchr(line, ' ');
  if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
  else arg = line + strlen(line);
  long v;

  if (!strcasecmp(line, "PING")) {
    Serial.println("OK PONG PHANTOM " FW_VERSION);
  } else if (!strcasecmp(line, "HELP")) {
    printHelp();
  } else if (!strcasecmp(line, "STATUS")) {
    printStatus();
  } else if (!strcasecmp(line, "SET_NAME")) {
    if (!validName(arg)) { Serial.println("ERR name must be 1-29 printable chars, no spaces"); return; }
    strncpy(cfg.name, arg, sizeof(cfg.name) - 1);
    AdvPacket rsp;
    buildScanResponse(rsp);
    if (!Broadcaster.setScanResponse(rsp)) { Serial.println("ERR radio rejected scan response"); return; }
    saveConfig();
    if (strlen(cfg.name) > NAME_ROOM)
      Serial.printf("OK name %s (sent as shortened name, first %u chars)\n", cfg.name, NAME_ROOM);
    else
      Serial.printf("OK name %s\n", cfg.name);
  } else if (!strcasecmp(line, "SET_MESSAGE")) {
    char err[48];
    if (!validateMessage(arg, err, sizeof(err))) { Serial.printf("ERR %s\n", err); return; }
    strncpy(cfg.message, arg, MSG_MAX_CHARS);
    cfg.message[MSG_MAX_CHARS] = 0;
    if (cfg.mode == MODE_DYNAMIC || cfg.mode == MODE_RANDOM) cfg.mode = MODE_MESSAGE;
    reloadForMode();
    saveConfig();
    Serial.printf("OK message (mode %s, %s %u B, %u frag)\n", modeName(cfg.mode),
                  encodingName(cur.enc), cur.len, cur.frags);
  } else if (!strcasecmp(line, "SET_MODE")) {
    char m = toupper(arg[0]);
    if (m < 'A' || m > 'E' || arg[1]) { Serial.println("ERR mode must be A..E"); return; }
    Mode newMode = (Mode)(0xA + (m - 'A'));
    if (newMode != cfg.mode) {  // same mode again: keep the current message
      cfg.mode = newMode;
      reloadForMode();
      saveConfig();
    }
    Serial.printf("OK mode %s\n", modeName(cfg.mode));
  } else if (!strcasecmp(line, "SET_INTERVAL")) {
    if (!parseInt(arg, 100, 10240, &v)) { Serial.println("ERR interval must be 100-10240 ms"); return; }
    if (!Broadcaster.setIntervalMs(v)) { Serial.println("ERR radio rejected interval"); return; }
    cfg.intervalMs = v;
    saveConfig();
    Serial.printf("OK interval %u ms (each frame held %lu ms)\n", cfg.intervalMs, dwellMs());
  } else if (!strcasecmp(line, "SET_TX")) {
    if (!parseInt(arg, -12, 9, &v)) { Serial.println("ERR tx must be -12..9 dBm"); return; }
    cfg.txDbm = Broadcaster.setTxPowerDbm(v);
    saveConfig();
    Serial.printf("OK tx %d dBm%s\n", cfg.txDbm, cfg.txDbm != v ? " (nearest supported level)" : "");
  } else if (!strcasecmp(line, "SET_ROTATE")) {
    if (!parseInt(arg, 1000, 60000, &v)) { Serial.println("ERR rotate must be 1000-60000 ms"); return; }
    cfg.rotateMs = v;
    saveConfig();
    Serial.printf("OK rotate %u ms\n", cfg.rotateMs);
  } else if (!strcasecmp(line, "START")) {
    cfg.enabled = true;
    saveConfig();
    if (Broadcaster.start()) Serial.println("OK advertising started");
    else Serial.println("ERR advertising failed to start (will retry)");
  } else if (!strcasecmp(line, "STOP")) {
    cfg.enabled = false;
    saveConfig();
    if (Broadcaster.stop()) Serial.println("OK advertising stopped");
    else Serial.println("ERR advertising failed to stop");
  } else if (!strcasecmp(line, "RESET")) {
    prefs.clear();
    Serial.println("OK factory defaults restored, rebooting");
    Serial.flush();
    delay(100);
    ESP.restart();
  } else if (*line) {
    Serial.printf("ERR unknown command '%s' (try HELP)\n", line);
  }
}

static void readSerial() {
  static char buf[96];
  static uint8_t len = 0;
  static bool overflow = false;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      buf[len] = 0;
      if (overflow) Serial.println("ERR line too long");
      else handleLine(buf);
      len = 0;
      overflow = false;
    } else if (len < sizeof(buf) - 1) {
      buf[len++] = c;
    } else {
      overflow = true;
    }
  }
}

// ------------------------------------------------------------- main
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n[sys] PHANTOM " FW_VERSION " booting");
  prefs.begin("phantom", false);
  loadConfig();

  if (!Broadcaster.begin()) {
    Serial.println("[sys] BLE init failed, rebooting in 5 s");
    delay(5000);
    ESP.restart();
  }
  const uint8_t *mac = esp_bt_dev_get_address();
  nodeId = mac ? (mac[4] << 8 | mac[5]) : 0;
  Serial.printf("[sys] node id 0x%04X, name %s, mode %s, dictionary %u words\n",
                nodeId, cfg.name, modeName(cfg.mode), DICT_SIZE);

  cfg.txDbm = Broadcaster.setTxPowerDbm(cfg.txDbm);
  Broadcaster.setIntervalMs(cfg.intervalMs);

  reloadForMode();
  AdvPacket rsp;
  buildScanResponse(rsp);
  // Install the scan response (with a placeholder advert), put the real first
  // frame in place, and only then switch the radio on: nothing partial goes out.
  AdvPacket placeholder;
  placeholder.addByte(AD_FLAGS, 0x06);
  bool ok = Broadcaster.setPayload(placeholder, &rsp);
  tick();
  if (!cfg.enabled) Serial.println("[sys] advertising disabled (send START)");
  else if (!ok || !Broadcaster.start()) Serial.println("[sys] advertising failed to start, will retry");
}

void loop() {
  static uint32_t lastFrame = 0, lastStatus = 0, lastCheck = 0;
  readSerial();
  uint32_t now = millis();
  if (cfg.enabled && now - lastFrame >= dwellMs()) { lastFrame = now; tick(); }

  // self-healing: if advertising should be on but isn't, restart it
  if (now - lastCheck >= 5000) {
    lastCheck = now;
    if (cfg.enabled && Broadcaster.state() != AdvState::Advertising) {
      Serial.printf("[sys] advertising is %s, restarting\n", Broadcaster.stateName());
      Broadcaster.stop();
      if (Broadcaster.start()) restarts++;
    }
  }
  if (now - lastStatus >= 60000) { lastStatus = now; printStatus("[sys]"); }
  delay(10);
}
