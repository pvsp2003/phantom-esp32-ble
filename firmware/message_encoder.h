// PHANTOM frame format — lives inside the manufacturer-specific AD structure.
//
//   off  size  field
//   0    1     magic 0x50 ('P')
//   1    1     version (hi nibble) | packet type (lo nibble)
//   2    1     sequence number, +1 every time the frame content changes
//   3    1     mode (hi nibble)    | body encoding (lo nibble)
//   4    n     body, n <= FRAME_MAX_BODY
//   4+n  1     CRC-8 (poly 0x07, init 0x00) over bytes 0 .. 3+n
//
// The whole frame is preceded on air by company ID 0xFFFF (little-endian),
// which the Bluetooth SIG reserves for internal use / testing.
//
// MESSAGE body:  [msg_id:4 | frag_idx:2 | frag_total-1:2] [chunk <= 18 bytes]
// The chunks of all fragments concatenated = the encoded message.
#pragma once
#include <stdint.h>
#include <stddef.h>

static const uint16_t PHANTOM_COMPANY_ID = 0xFFFF;
static const uint8_t PHANTOM_MAGIC = 0x50;
static const uint8_t PHANTOM_VERSION = 1;

static const uint8_t FRAME_HEADER = 4;
static const uint8_t FRAME_MAX_BODY = 19;  // 31 - flags(3) - AD hdr(2) - company(2) - hdr(4) - crc(1)
static const uint8_t FRAME_MAX = FRAME_HEADER + FRAME_MAX_BODY + 1;

static const uint8_t MSG_MAX_CHARS = 64;                         // user-facing limit
static const uint8_t FRAG_CHUNK = FRAME_MAX_BODY - 1;            // 18
static const uint8_t MAX_FRAGS = 4;
static const uint8_t MSG_MAX_ENCODED = FRAG_CHUNK * MAX_FRAGS;   // 72

enum PacketType : uint8_t {
  PKT_TELEMETRY = 0x1,  // node identity + health counters
  PKT_MESSAGE   = 0x2,  // a (possibly fragmented) text message
};

enum Mode : uint8_t {
  MODE_STATIC  = 0xA,
  MODE_DYNAMIC = 0xB,
  MODE_MESSAGE = 0xC,
  MODE_BINARY  = 0xD,
  MODE_RANDOM  = 0xE,
};

enum BodyEncoding : uint8_t {
  ENC_RAW    = 0x0,  // opaque binary struct (telemetry)
  ENC_ASCII  = 0x1,  // 1 byte / char, printable ASCII 0x20..0x7E
  ENC_SIXBIT = 0x2,  // 6 bits / char from SIXBIT_CHARSET, MSB-first, upper-case
  ENC_DICT   = 0x3,  // 0x80|i = DICT word i, 0x20..0x7E = literal char
};

// 64 symbols; index 0 (space) doubles as padding and is trimmed on decode.
extern const char SIXBIT_CHARSET[65];
extern const char *const DICT_WORDS[];
extern const uint8_t DICT_SIZE;

uint8_t crc8(const uint8_t *data, size_t len);

// Writes a complete frame into out (>= FRAME_MAX bytes). Returns its length,
// or 0 if the body is too large.
uint8_t buildFrame(uint8_t *out, PacketType type, uint8_t seq, Mode mode,
                   BodyEncoding enc, const uint8_t *body, uint8_t bodyLen);

// --- message encoders: return encoded length, or -1 if the text can't be
// --- represented in that encoding or doesn't fit in `cap` bytes.
int encodeAscii(const char *msg, uint8_t *out, size_t cap);
int encodeSixbit(const char *msg, uint8_t *out, size_t cap);
int encodeDict(const char *msg, uint8_t *out, size_t cap);
// Tries all encodings, keeps the shortest. Returns length, sets *enc.
int encodeSmallest(const char *msg, uint8_t *out, size_t cap, BodyEncoding *enc);

// Checks length (1..MSG_MAX_CHARS) and characters (printable ASCII).
// On failure writes a reason into err and returns false.
bool validateMessage(const char *msg, char *err, size_t errLen);

const char *encodingName(BodyEncoding e);
const char *modeName(Mode m);

// Telemetry body (12 bytes, little-endian):
//   node_id u16 | uptime_s u32 | free_heap_kb u16 | tx_dbm i8 | interval_ms u16 | errors u8
struct Telemetry {
  uint16_t nodeId;
  uint32_t uptimeS;
  uint16_t freeHeapKb;
  int8_t txDbm;
  uint16_t intervalMs;
  uint32_t errors;
};
uint8_t encodeTelemetry(const Telemetry &t, uint8_t *body);
