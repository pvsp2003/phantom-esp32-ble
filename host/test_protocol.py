"""Offline protocol tests: firmware/host tables in sync + encode/decode round trips.

    python test_protocol.py
"""
import os
import re
import sys

import decoder as d

HERE = os.path.dirname(os.path.abspath(__file__))
CPP = os.path.join(HERE, "..", "firmware", "message_encoder.cpp")

fails = 0


def check(cond, msg):
    global fails
    print(("  ok   " if cond else "  FAIL ") + msg)
    fails += 0 if cond else 1


src = open(CPP, encoding="utf-8").read()

# 1. tables identical in firmware and host
m = re.search(r'SIXBIT_CHARSET\[65\]\s*=\s*"((?:[^"\\]|\\.)*)"', src)
charset_c = m.group(1).encode().decode("unicode_escape")
check(charset_c == d.SIXBIT_CHARSET and len(charset_c) == 64, "SIXBIT charset matches firmware (64 symbols)")
block = re.search(r"DICT_WORDS\[\]\s*=\s*\{(.*?)\};", src, re.S).group(1)
block = re.sub(r"//.*", "", block)
words_c = re.findall(r'"([^"]*)"', block)
check(words_c == d.DICT_WORDS, f"dictionary matches firmware ({len(words_c)} words)")
check(len(set(d.DICT_WORDS)) == len(d.DICT_WORDS) <= 127, "dictionary unique and <= 127")

# 2. round trips
samples = ["PHANTOM ONLINE", "SYSTEM ACTIVE", "HELLO WORLD", "SECRET MESSAGE",
           "EXPERIMENTAL MODE", "SECTOR DELTA 42 NOMINAL", "Meet at gate 7, 21:30!",
           "x", "A" * 64, "PHANTOM node42 says hi to base"]
for s in samples:
    enc, data = d.encode_smallest(s)
    back = d.decode_message(enc, data)
    want = s.upper() if enc == d.ENC_SIXBIT else s
    if enc == d.ENC_DICT:  # dict words come back upper-case, spacing normalised
        want = " ".join(w.upper() if w.upper() in d.DICT_WORDS else w for w in s.split())
    check(back == want, f"{d.ENCODINGS[enc]:6} {len(s):2} chars -> {len(data):2} B  {s!r}")
    check(len(data) <= d.FRAG_CHUNK * d.MAX_FRAGS, "   fits in 4 fragments")

# 3. corrupted frame rejected
hdr = bytes([d.MAGIC, 0x12, 1, 0xC1, 0x10]) + b"HI"
good = hdr + bytes([d.crc8(hdr)])
check(d.decode_frame(good).fields["chunk"] == b"HI", "valid message frame decodes")
bad = bytearray(good); bad[5] ^= 0x01
try:
    d.decode_frame(bytes(bad)); check(False, "bit-flip detected")
except d.FrameError:
    check(True, "bit-flip detected by CRC")

# 4. reassembly out of order
text = "THIS IS A LONGER TEST MESSAGE FOR FRAGMENTATION 12345"
data = d.encode_ascii(text)
chunks = [data[i:i + 18] for i in range(0, len(data), 18)]
r = d.Reassembler()
out = None
for idx in reversed(range(len(chunks))):
    body = bytes([(5 << 4) | (idx << 2) | (len(chunks) - 1)]) + chunks[idx]
    h = bytes([d.MAGIC, 0x12, idx, 0xC1]) + body
    out = r.feed("AA", d.decode_frame(h + bytes([d.crc8(h)]))) or out
check(out is not None and out.text == text, f"{len(chunks)} fragments reassembled out of order")

print("\nALL PASSED" if not fails else f"\n{fails} FAILED")
sys.exit(1 if fails else 0)
