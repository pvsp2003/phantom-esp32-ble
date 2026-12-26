"""PHANTOM protocol — Python mirror of firmware/message_encoder.{h,cpp}.

Frame (inside manufacturer data, after company ID 0xFFFF):
    magic 'P' | ver<<4|type | seq | mode<<4|enc | body... | crc8

MESSAGE body:  [msg_id:4 | frag_idx:2 | frag_total-1:2] [chunk <= 18 bytes]
"""
from dataclasses import dataclass, field
import struct
import time

COMPANY_ID = 0xFFFF
MAGIC = 0x50
VERSION = 1
SERVICE_UUID = "50484e54-4f4d-4b00-8000-0000000000a1"
MSG_MAX_CHARS = 64
FRAG_CHUNK = 18
MAX_FRAGS = 4

PKT_TELEMETRY, PKT_MESSAGE = 0x1, 0x2
PACKET_TYPES = {PKT_TELEMETRY: "TELEMETRY", PKT_MESSAGE: "MESSAGE"}
MODES = {0xA: "A:STATIC", 0xB: "B:DYNAMIC", 0xC: "C:MESSAGE", 0xD: "D:BINARY", 0xE: "E:RANDOM"}
ENC_RAW, ENC_ASCII, ENC_SIXBIT, ENC_DICT = 0, 1, 2, 3
ENCODINGS = {ENC_RAW: "RAW", ENC_ASCII: "ASCII", ENC_SIXBIT: "SIXBIT", ENC_DICT: "DICT"}

# Must match firmware/message_encoder.cpp (test_protocol.py verifies this).
SIXBIT_CHARSET = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,!?-_:;'\"()/+*=#@&%$<>[]~^"
DICT_WORDS = [
    "PHANTOM", "ONLINE", "OFFLINE", "SYSTEM", "ACTIVE", "INACTIVE", "HELLO", "WORLD",
    "SECRET", "MESSAGE", "EXPERIMENTAL", "MODE", "NODE", "BEACON", "SIGNAL", "STATUS",
    "OK", "ERROR", "ALERT", "WARNING", "TEST", "DATA", "THE", "IS",
    "ARE", "AND", "OR", "NOT", "ON", "OFF", "IN", "OUT",
    "TO", "FROM", "OF", "FOR", "WITH", "AT", "THIS", "READY",
    "STANDBY", "BOOT", "START", "STOP", "RUNNING", "NOMINAL", "CRITICAL", "LOW",
    "HIGH", "POWER", "LINK", "UP", "DOWN", "CONNECTED", "LOST", "FOUND",
    "SCAN", "BROADCAST", "CHANNEL", "STATION", "BASE", "ZONE", "SECTOR", "GRID",
    "ALPHA", "BRAVO", "CHARLIE", "DELTA", "ECHO", "FOXTROT", "GHOST", "SHADOW",
    "STEALTH", "TARGET", "PING", "CODE", "KEY", "ACCESS", "GRANTED", "DENIED",
    "LOCKED", "UNLOCKED", "WELCOME", "GOODBYE", "YES", "NO", "HELP", "RANDOM",
    "DEMO", "VERSION", "UPDATE", "COMPLETE", "PENDING", "FAILED", "SUCCESS", "NEW",
    "NOW", "TIME", "NIGHT", "DAY", "RED", "GREEN", "BLUE", "QUIET",
    "TRANSMISSION", "INCOMING", "OUTGOING", "ENCRYPTED", "UNKNOWN", "DETECTED", "CLEAR", "STABLE",
    "PROTOCOL", "PACKET", "WIRELESS", "RADIO", "FREQUENCY", "ORBIT", "SATELLITE", "MISSION",
    "AGENT", "CONTROL", "COMMAND", "OVER", "ROGER", "COPY", "END",
]
_DICT_INDEX = {w: i for i, w in enumerate(DICT_WORDS)}


class FrameError(ValueError):
    pass


# ------------------------------------------------------------------ helpers
def crc8(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def text_to_hex(text: str) -> str:
    return text.encode("ascii", "replace").hex(" ").upper()


def text_to_binary(text: str) -> str:
    return " ".join(f"{b:08b}" for b in text.encode("ascii", "replace"))


def bytes_to_binary(data: bytes) -> str:
    return " ".join(f"{b:08b}" for b in data)


def validate_message(text: str):
    """Returns None if OK, else a human-readable reason (same rules as firmware)."""
    if not text:
        return "message is empty"
    if len(text) > MSG_MAX_CHARS:
        return f"message is {len(text)} chars, max {MSG_MAX_CHARS}"
    for i, c in enumerate(text):
        if not 0x20 <= ord(c) <= 0x7E:
            return f"non-printable / non-ASCII character {c!r} at {i}"
    return None


# ------------------------------------------------------------------ encoders (mirror firmware)
def encode_ascii(text: str) -> bytes:
    return text.encode("ascii")


def encode_sixbit(text: str) -> bytes:
    bits = 0
    nbits = 0
    for c in text.upper():
        i = SIXBIT_CHARSET.find(c)
        if i < 0:
            raise ValueError(f"{c!r} not in SIXBIT charset")
        bits = (bits << 6) | i
        nbits += 6
    pad = (-nbits) % 8
    return (bits << pad).to_bytes((nbits + pad) // 8, "big") if nbits else b""


def encode_dict(text: str) -> bytes:
    out = bytearray()
    prev_literal = False
    for word in text.split():
        i = _DICT_INDEX.get(word.upper())
        if i is not None:
            out.append(0x80 | i)
            prev_literal = False
        else:
            if prev_literal:
                out.append(0x20)
            out += word.encode("ascii")
            prev_literal = True
    return bytes(out)


def encode_smallest(text: str):
    best = None
    for enc, fn in ((ENC_ASCII, encode_ascii), (ENC_SIXBIT, encode_sixbit), (ENC_DICT, encode_dict)):
        try:
            data = fn(text)
        except ValueError:
            continue
        if best is None or len(data) < len(best[1]):
            best = (enc, data)
    return best


# ------------------------------------------------------------------ decoders
def decode_sixbit(data: bytes) -> str:
    bits = int.from_bytes(data, "big") if data else 0
    n = len(data) * 8 // 6
    total = len(data) * 8
    chars = [SIXBIT_CHARSET[(bits >> (total - 6 * (k + 1))) & 0x3F] for k in range(n)]
    return "".join(chars).rstrip(" ")


def decode_dict(data: bytes) -> str:
    out = []
    last = None
    for b in data:
        if b & 0x80:
            i = b & 0x7F
            if i >= len(DICT_WORDS):
                raise FrameError(f"dictionary index {i} out of range")
            if out and out[-1] != " ":
                out.append(" ")
            out.append(DICT_WORDS[i])
            last = "d"
        else:
            if last == "d":
                out.append(" ")
            out.append(chr(b))
            last = "l"
    return "".join(out)


def decode_message(enc: int, data: bytes) -> str:
    if enc == ENC_ASCII:
        return data.decode("ascii", "replace")
    if enc == ENC_SIXBIT:
        return decode_sixbit(data)
    if enc == ENC_DICT:
        return decode_dict(data)
    raise FrameError(f"unknown message encoding {enc}")


# ------------------------------------------------------------------ frames
@dataclass
class Frame:
    version: int
    ptype: int
    seq: int
    mode: int
    enc: int
    body: bytes
    raw: bytes
    fields: dict = field(default_factory=dict)

    type_name = property(lambda s: PACKET_TYPES.get(s.ptype, f"0x{s.ptype:X}"))
    mode_name = property(lambda s: MODES.get(s.mode, f"0x{s.mode:X}"))
    enc_name = property(lambda s: ENCODINGS.get(s.enc, f"0x{s.enc:X}"))

    def summary(self) -> str:
        f = self.fields
        if self.ptype == PKT_TELEMETRY and f:
            return (f"node {f['node_id']:04X}  up {f['uptime_s']}s  heap {f['free_heap_kb']}KB  "
                    f"tx {f['tx_dbm']}dBm  int {f['interval_ms']}ms  err {f['errors']}")
        if self.ptype == PKT_MESSAGE and f:
            return (f"msg #{f['msg_id']} frag {f['frag_idx'] + 1}/{f['frag_total']} "
                    f"{self.enc_name} chunk {f['chunk'].hex(' ')}")
        return self.body.hex(" ")


def decode_telemetry(body: bytes) -> dict:
    if len(body) != 12:
        raise FrameError(f"telemetry body must be 12 bytes, got {len(body)}")
    node, up, heap, tx, interval, err = struct.unpack("<HIHbHB", body)
    return dict(node_id=node, uptime_s=up, free_heap_kb=heap, tx_dbm=tx,
                interval_ms=interval, errors=err)


def decode_message_body(body: bytes) -> dict:
    if len(body) < 1:
        raise FrameError("message body empty")
    h = body[0]
    d = dict(msg_id=h >> 4, frag_idx=(h >> 2) & 3, frag_total=(h & 3) + 1, chunk=bytes(body[1:]))
    if d["frag_idx"] >= d["frag_total"]:
        raise FrameError("fragment index beyond total")
    return d


def decode_frame(data: bytes) -> Frame:
    """Decode the manufacturer-data payload (company ID already stripped)."""
    if len(data) < 5:
        raise FrameError("too short")
    if data[0] != MAGIC:
        raise FrameError(f"bad magic 0x{data[0]:02X}")
    if crc8(data[:-1]) != data[-1]:
        raise FrameError(f"CRC mismatch (got {data[-1]:02X}, want {crc8(data[:-1]):02X})")
    ver, ptype = data[1] >> 4, data[1] & 0x0F
    if ver != VERSION:
        raise FrameError(f"unsupported version {ver}")
    fr = Frame(ver, ptype, data[2], data[3] >> 4, data[3] & 0x0F, bytes(data[4:-1]), bytes(data))
    if ptype == PKT_TELEMETRY:
        fr.fields = decode_telemetry(fr.body)
    elif ptype == PKT_MESSAGE:
        fr.fields = decode_message_body(fr.body)
    return fr


def from_manufacturer_data(mfr: dict):
    """bleak AdvertisementData.manufacturer_data -> Frame or None."""
    data = mfr.get(COMPANY_ID)
    return decode_frame(data) if data is not None else None


# ------------------------------------------------------------------ reassembly
@dataclass
class Message:
    text: str
    msg_id: int
    enc: int
    mode: int
    encoded: bytes
    frags: int
    completed_at: float


class Reassembler:
    """Collects fragments per (device, msg_id) and emits complete messages."""

    def __init__(self):
        self._parts = {}   # (addr, msg_id) -> {"total", "enc", "chunks": {idx: bytes}}
        self.last = {}     # addr -> last Message

    def feed(self, addr: str, fr: Frame):
        """Returns a Message when this frame completes a new one, else None."""
        if fr.ptype != PKT_MESSAGE:
            return None
        f = fr.fields
        key = (addr, f["msg_id"])
        # a new msg_id from this device makes older partials stale
        for k in [k for k in self._parts if k[0] == addr and k != key]:
            del self._parts[k]
        p = self._parts.get(key)
        if p is None or p["total"] != f["frag_total"] or p["enc"] != fr.enc:
            p = self._parts[key] = {"total": f["frag_total"], "enc": fr.enc, "chunks": {}}
        p["chunks"][f["frag_idx"]] = f["chunk"]
        if len(p["chunks"]) < p["total"]:
            return None
        encoded = b"".join(p["chunks"][i] for i in range(p["total"]))
        text = decode_message(fr.enc, encoded)
        prev = self.last.get(addr)
        if prev and prev.msg_id == f["msg_id"] and prev.encoded == encoded:
            return None  # same message, already reported
        msg = Message(text, f["msg_id"], fr.enc, fr.mode, encoded, p["total"], time.time())
        self.last[addr] = msg
        return msg

    def progress(self, addr: str):
        """(received, total) for the in-flight message of a device, or None."""
        for (a, _), p in self._parts.items():
            if a == addr:
                return len(p["chunks"]), p["total"]
        return None
