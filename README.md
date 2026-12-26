# PHANTOM — ESP32 BLE Broadcasting Station

A programmable Bluetooth Low Energy broadcaster built from **one bare ESP32 board**. It transmits
custom, versioned, CRC-protected advertisement frames carrying text messages in compact encodings.
A Python scanner discovers and decodes them live; a Python CLI configures the board over USB.
After configuration the board runs on any USB power source with no laptop attached.

```
 ┌──────────────── ESP32 (firmware/) ────────────────┐        ┌──────── Laptop (host/) ────────┐
 │ serial cmds ─▶ config (NVS) ─▶ mode engine A–E     │        │ controller.py ── USB serial ───┼─▶ board
 │                    │              │               │  BLE   │                                │
 │            message_encoder ─▶ frame + CRC ─▶ ble_broadcaster ~~~~~▶ scanner.py ─▶ decoder.py   │
 │            (ASCII/SIXBIT/DICT, fragments)   (Bluedroid raw GAP)   │  (bleak)    (reassembly)  │
 └───────────────────────────────────────────────────┘        └────────────────────────────────┘
```

## Hardware

| Item | Detail |
|---|---|
| Chip | ESP32-D0WD-V3 rev 3.1 (classic ESP32), 4 MB flash, CP2102 USB-UART |
| Bluetooth | BLE **4.2** → **legacy advertising only** (31 B advert + 31 B scan response) |
| Not available | Extended advertising / BLE 5 (needs ESP32-C3/S3/C6/H2) |
| TX power | −12 … +9 dBm in 3 dB steps |
| Extra parts | none |

## Air format

```
ADVERTISEMENT (≤31 B)                          SCAN RESPONSE (≤31 B)
02 01 06            flags                      0B 09 "PHANTOM_01"       complete name (≤11 chars)
LL FF FF FF         manufacturer, company      11 07 <16 B UUID>        PHANTOM service UUID
                    0xFFFF (SIG test ID)                                50484e54-4f4d-4b00-8000-0000000000a1
  50                magic 'P'
  VT                version(4) | packet type(4)    1 = TELEMETRY, 2 = MESSAGE
  SS                sequence, +1 per content change
  ME                mode(4) | encoding(4)          A–E | 0 RAW, 1 ASCII, 2 SIXBIT, 3 DICT
  body ≤19 B
  CC                CRC-8 (poly 0x07) over magic..body
```

* **MESSAGE body:** `[msg_id:4 | frag_idx:2 | frag_total-1:2]` + chunk ≤18 B. Up to 4 fragments (72 B).
* **TELEMETRY body (12 B LE):** node_id u16, uptime_s u32, free_heap_kb u16, tx_dbm i8, interval_ms u16, errors u8.
* **Encodings:** ASCII (1 B/char) · SIXBIT (64-symbol alphabet, 6 bit/char, upper-case) ·
  DICT (127 shared words → 1 byte each, literal ASCII otherwise). `"EXPERIMENTAL MODE"` is 17 B in ASCII, 2 B in DICT.
* **Reliability on air:** BLE advertising has no acknowledgements, so every frame is held for
  `max(1 s, 3 × interval)` (several transmissions × 3 channels) before the next one.

## Modes

| Mode | Behaviour | Encoding | Telemetry interleaved |
|---|---|---|---|
| A Static | one fixed message; frame never changes | ASCII | – |
| B Dynamic | rotates the 5 built-in messages | smallest | every 4th frame |
| C Message | your message | ASCII (readable in phone apps) | every 4th frame |
| D Binary | your message, packed | smallest | – |
| E Random | random demo messages, e.g. `SECTOR DELTA 42 NOMINAL` | smallest | every 4th frame |

## Setup

```bash
# firmware (Arduino core esp32 ≥ 3.x; tested on 4.0.0)
arduino-cli compile --fqbn esp32:esp32:esp32 -u -p COM6 firmware

# host
pip install -r requirements.txt
cd host
```

## Usage

```bash
python scanner.py                       # live dashboard of PHANTOM nodes (Ctrl+C to quit)
python scanner.py --log                 # plain event log

python controller.py status
python controller.py message "Meet at gate 7"
python controller.py mode D             # A static, B dynamic, C message, D binary, E random
python controller.py name PHANTOM_02    # 1-29 chars; >11 is sent as a shortened name
python controller.py interval 500       # 100-10240 ms
python controller.py tx -3              # -12..9 dBm, rounded to a supported level
python controller.py rotate 3000        # B/E message change period
python controller.py stop | start | reset
python controller.py encode "SYSTEM ACTIVE"   # compare encodings offline
python controller.py shell              # type raw firmware commands
```

Settings are stored in flash: configure, unplug, power from a phone charger / power bank,
and PHANTOM resumes with the same settings. On a phone, **nRF Connect** shows it as
`PHANTOM_01` with manufacturer data `0xFFFF 50 1…`.

### Serial protocol (115200 baud)

`SET_NAME` `SET_MESSAGE` `SET_MODE` `SET_INTERVAL` `SET_TX` `SET_ROTATE` `START` `STOP`
`STATUS` `RESET` `PING` `HELP` — each answered by exactly one `OK …` or `ERR …` line;
lines starting `[` are logs.

## Tests

```bash
python host/test_protocol.py   # offline: firmware/host tables in sync, round trips, CRC, reassembly
python host/test_e2e.py        # hardware: configure over USB, verify every feature over the air
```

Last run: protocol tests all pass; end-to-end 12/12 (message, fragments, modes D/E,
interval/TX via telemetry, rename, stop/start, persistence across reset, factory reset).

## Engineering notes

* Uses Bluedroid's raw GAP API instead of the Arduino BLE wrapper: byte-exact packets, fixed
  buffers, no heap allocation per update, payload updates while advertising (no stop/start gap).
* The Arduino core frees BLE controller memory at boot unless `bleInUse()` returns true; the
  firmware overrides that weak hook because it bypasses the BLE library.
* `AdvPacket::add` refuses any AD structure that would overflow 31 bytes, so a malformed packet
  can never reach the radio. Config loaded from flash is validated and falls back to defaults.
* A watchdog in `loop()` restarts advertising if it should be on but isn't.

## Limitations

* Legacy advertising only: 19 bytes of message data per frame, 64-char message limit.
* No delivery guarantee — scanners hear a subset of packets (Windows reports ~1/s); the
  repetition + sequence numbers handle this, and the scanner shows a "missed" counter.
* SIXBIT and DICT return upper case; use mode A/C for exact case.
* `msg_id` is 4 bits and wraps after 16 messages (stale fragments are dropped on change).
* Messages are **not encrypted** — anyone with a BLE scanner can read them.
* Uses the public Bluetooth MAC, so the node is identifiable by design (it is a beacon).

## Responsible use

Non-connectable, scannable advertising at ≥100 ms intervals (the BLE spec minimum for this PDU
type); a single identity; the SIG test company ID instead of any real vendor's. The scanner shows
PHANTOM nodes only and ignores every other device. No spoofing, flooding or tracking features.

## License

MIT. See [LICENSE](LICENSE).
