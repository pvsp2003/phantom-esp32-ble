#include "message_encoder.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>

// Keep in sync with host/decoder.py (host/test_protocol.py checks this).
const char SIXBIT_CHARSET[65] =
    " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,!?-_:;'\"()/+*=#@&%$<>[]~^";

const char *const DICT_WORDS[] = {
    // 0x00
    "PHANTOM", "ONLINE", "OFFLINE", "SYSTEM", "ACTIVE", "INACTIVE", "HELLO", "WORLD",
    "SECRET", "MESSAGE", "EXPERIMENTAL", "MODE", "NODE", "BEACON", "SIGNAL", "STATUS",
    // 0x10
    "OK", "ERROR", "ALERT", "WARNING", "TEST", "DATA", "THE", "IS",
    "ARE", "AND", "OR", "NOT", "ON", "OFF", "IN", "OUT",
    // 0x20
    "TO", "FROM", "OF", "FOR", "WITH", "AT", "THIS", "READY",
    "STANDBY", "BOOT", "START", "STOP", "RUNNING", "NOMINAL", "CRITICAL", "LOW",
    // 0x30
    "HIGH", "POWER", "LINK", "UP", "DOWN", "CONNECTED", "LOST", "FOUND",
    "SCAN", "BROADCAST", "CHANNEL", "STATION", "BASE", "ZONE", "SECTOR", "GRID",
    // 0x40
    "ALPHA", "BRAVO", "CHARLIE", "DELTA", "ECHO", "FOXTROT", "GHOST", "SHADOW",
    "STEALTH", "TARGET", "PING", "CODE", "KEY", "ACCESS", "GRANTED", "DENIED",
    // 0x50
    "LOCKED", "UNLOCKED", "WELCOME", "GOODBYE", "YES", "NO", "HELP", "RANDOM",
    "DEMO", "VERSION", "UPDATE", "COMPLETE", "PENDING", "FAILED", "SUCCESS", "NEW",
    // 0x60
    "NOW", "TIME", "NIGHT", "DAY", "RED", "GREEN", "BLUE", "QUIET",
    "TRANSMISSION", "INCOMING", "OUTGOING", "ENCRYPTED", "UNKNOWN", "DETECTED", "CLEAR", "STABLE",
    // 0x70
    "PROTOCOL", "PACKET", "WIRELESS", "RADIO", "FREQUENCY", "ORBIT", "SATELLITE", "MISSION",
    "AGENT", "CONTROL", "COMMAND", "OVER", "ROGER", "COPY", "END",
};
const uint8_t DICT_SIZE = sizeof(DICT_WORDS) / sizeof(DICT_WORDS[0]);
static_assert(sizeof(DICT_WORDS) / sizeof(DICT_WORDS[0]) <= 127, "dictionary must fit in 7 bits");

uint8_t crc8(const uint8_t *data, size_t len) {
  uint8_t crc = 0x00;
  while (len--) {
    crc ^= *data++;
    for (int i = 0; i < 8; i++) crc = (crc & 0x80) ? (crc << 1) ^ 0x07 : crc << 1;
  }
  return crc;
}

uint8_t buildFrame(uint8_t *out, PacketType type, uint8_t seq, Mode mode,
                   BodyEncoding enc, const uint8_t *body, uint8_t bodyLen) {
  if (bodyLen > FRAME_MAX_BODY) return 0;
  out[0] = PHANTOM_MAGIC;
  out[1] = (PHANTOM_VERSION << 4) | (type & 0x0F);
  out[2] = seq;
  out[3] = ((mode & 0x0F) << 4) | (enc & 0x0F);
  if (bodyLen) memcpy(&out[FRAME_HEADER], body, bodyLen);
  uint8_t n = FRAME_HEADER + bodyLen;
  out[n] = crc8(out, n);
  return n + 1;
}

// ------------------------------------------------------------- encoders
static bool printable(char c) { return c >= 0x20 && c <= 0x7E; }

bool validateMessage(const char *msg, char *err, size_t errLen) {
  size_t n = strlen(msg);
  if (n == 0) { snprintf(err, errLen, "message is empty"); return false; }
  if (n > MSG_MAX_CHARS) { snprintf(err, errLen, "message is %u chars, max %u", (unsigned)n, MSG_MAX_CHARS); return false; }
  for (size_t i = 0; i < n; i++)
    if (!printable(msg[i])) { snprintf(err, errLen, "non-printable byte 0x%02X at %u", (uint8_t)msg[i], (unsigned)i); return false; }
  return true;
}

int encodeAscii(const char *msg, uint8_t *out, size_t cap) {
  size_t n = strlen(msg);
  if (n > cap) return -1;
  for (size_t i = 0; i < n; i++) {
    if (!printable(msg[i])) return -1;
    out[i] = (uint8_t)msg[i];
  }
  return (int)n;
}

int encodeSixbit(const char *msg, uint8_t *out, size_t cap) {
  size_t n = strlen(msg);
  size_t bytes = (n * 6 + 7) / 8;
  if (bytes > cap) return -1;
  memset(out, 0, bytes);
  size_t bit = 0;
  for (size_t i = 0; i < n; i++) {
    const char *p = strchr(SIXBIT_CHARSET, toupper((unsigned char)msg[i]));
    if (!p || !*p) return -1;
    uint8_t v = p - SIXBIT_CHARSET;
    for (int b = 5; b >= 0; b--, bit++)
      if (v & (1 << b)) out[bit / 8] |= 0x80 >> (bit % 8);
  }
  return (int)bytes;
}

static int dictLookup(const char *word, size_t len) {
  for (uint8_t i = 0; i < DICT_SIZE; i++) {
    const char *w = DICT_WORDS[i];
    if (strlen(w) != len) continue;
    size_t k = 0;
    while (k < len && toupper((unsigned char)word[k]) == w[k]) k++;
    if (k == len) return i;
  }
  return -1;
}

int encodeDict(const char *msg, uint8_t *out, size_t cap) {
  size_t n = 0;
  bool prevLiteral = false;
  const char *p = msg;
  while (*p) {
    while (*p == ' ') p++;           // runs of spaces collapse to one
    if (!*p) break;
    const char *start = p;
    while (*p && *p != ' ') p++;
    size_t len = p - start;
    int idx = dictLookup(start, len);
    if (idx >= 0) {
      if (n + 1 > cap) return -1;
      out[n++] = 0x80 | idx;
      prevLiteral = false;
    } else {
      if (n + len + (prevLiteral ? 1 : 0) > cap) return -1;
      if (prevLiteral) out[n++] = ' ';  // separate two literal words
      for (size_t i = 0; i < len; i++) {
        if (!printable(start[i])) return -1;
        out[n++] = (uint8_t)start[i];
      }
      prevLiteral = true;
    }
  }
  return (int)n;
}

int encodeSmallest(const char *msg, uint8_t *out, size_t cap, BodyEncoding *enc) {
  uint8_t tmp[MSG_MAX_ENCODED];
  if (cap > sizeof(tmp)) cap = sizeof(tmp);
  int best = -1;
  struct { BodyEncoding e; int (*fn)(const char *, uint8_t *, size_t); } opts[] = {
      {ENC_ASCII, encodeAscii}, {ENC_SIXBIT, encodeSixbit}, {ENC_DICT, encodeDict}};
  for (auto &o : opts) {
    int n = o.fn(msg, tmp, cap);
    if (n >= 0 && (best < 0 || n < best)) {
      best = n;
      *enc = o.e;
      memcpy(out, tmp, n);
    }
  }
  return best;
}

const char *encodingName(BodyEncoding e) {
  switch (e) {
    case ENC_RAW: return "RAW";
    case ENC_ASCII: return "ASCII";
    case ENC_SIXBIT: return "SIXBIT";
    case ENC_DICT: return "DICT";
    default: return "?";
  }
}

const char *modeName(Mode m) {
  switch (m) {
    case MODE_STATIC: return "A:STATIC";
    case MODE_DYNAMIC: return "B:DYNAMIC";
    case MODE_MESSAGE: return "C:MESSAGE";
    case MODE_BINARY: return "D:BINARY";
    case MODE_RANDOM: return "E:RANDOM";
    default: return "?";
  }
}

// ------------------------------------------------------------- telemetry
static uint8_t putU16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; return 2; }
static uint8_t putU32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = v >> (8 * i);
  return 4;
}

uint8_t encodeTelemetry(const Telemetry &t, uint8_t *b) {
  uint8_t n = 0;
  n += putU16(b + n, t.nodeId);
  n += putU32(b + n, t.uptimeS);
  n += putU16(b + n, t.freeHeapKb);
  b[n++] = (uint8_t)t.txDbm;
  n += putU16(b + n, t.intervalMs);
  b[n++] = t.errors > 255 ? 255 : t.errors;
  return n;  // 12
}
