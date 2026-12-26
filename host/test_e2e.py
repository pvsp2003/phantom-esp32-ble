"""End-to-end hardware test: configure over USB, verify over the air via BLE.

    python test_e2e.py            # needs the ESP32 on USB and laptop Bluetooth on

Leaves the board on factory defaults when done.
"""
import asyncio
import sys
import time

from bleak import BleakScanner

import controller as c
import decoder as d

results = []


def check(cond, msg):
    results.append(cond)
    print(("  PASS " if cond else "  FAIL ") + msg, flush=True)


class Air:
    """Collects what the laptop hears from PHANTOM."""

    def __init__(self):
        self.reasm = d.Reassembler()
        self.reset()

    def reset(self):
        self.packets = 0
        self.names = set()
        self.messages = []
        self.telemetry = None
        self.modes = set()
        self.bad = 0

    def cb(self, dev, adv):
        mfr = adv.manufacturer_data.get(d.COMPANY_ID)
        if mfr is None or not mfr or mfr[0] != d.MAGIC:
            return
        self.packets += 1
        if adv.local_name:
            self.names.add(adv.local_name)
        try:
            fr = d.decode_frame(mfr)
        except d.FrameError:
            self.bad += 1
            return
        self.modes.add(fr.mode_name)
        if fr.ptype == d.PKT_TELEMETRY:
            self.telemetry = fr.fields
        m = self.reasm.feed(dev.address, fr)
        if m:
            self.messages.append(m)


async def wait_for(pred, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        await asyncio.sleep(0.25)
    return False


async def main():
    board = c.Board()
    air = Air()
    print(f"board on {board.port}: {board.command('PING')}\n")
    async with BleakScanner(air.cb):
        print("1. baseline broadcast")
        check(await wait_for(lambda: air.packets > 0, 10), "PHANTOM heard over the air")

        print("2. SET_MESSAGE (mode C, ASCII, multi-fragment)")
        text = "Meet at gate 7, 21:30! Bring the long antenna"
        board.command(f"SET_MESSAGE {text}")
        air.reset()
        ok = await wait_for(lambda: any(m.text == text for m in air.messages), 15)
        check(ok, f'decoded "{text}" from 3 fragments')

        print("3. SET_MODE D (smallest encoding)")
        board.command("SET_MESSAGE SECRET MESSAGE")
        board.command("SET_MODE D")
        air.reset()
        ok = await wait_for(lambda: any(m.enc == d.ENC_DICT and m.text == "SECRET MESSAGE"
                                        for m in air.messages), 10)
        check(ok, "decoded DICT-encoded 'SECRET MESSAGE' (2 bytes on air)")

        print("4. SET_MODE E (random) — expect changing messages")
        board.command("SET_ROTATE 2000")
        board.command("SET_MODE E")
        air.reset()
        ok = await wait_for(lambda: len({m.text for m in air.messages}) >= 3, 20)
        check(ok, f"{len({m.text for m in air.messages})} distinct random messages received")

        print("5. SET_INTERVAL / SET_TX reflected in telemetry")
        board.command("SET_INTERVAL 300")
        board.command("SET_TX -6")
        air.reset()
        ok = await wait_for(lambda: air.telemetry and air.telemetry["interval_ms"] == 300
                            and air.telemetry["tx_dbm"] == -6, 20)
        check(ok, f"telemetry says interval/tx = {air.telemetry and (air.telemetry['interval_ms'], air.telemetry['tx_dbm'])}")

        print("6. SET_NAME")
        board.command("SET_NAME PHANTOM_T1")
        air.reset()
        ok = await wait_for(lambda: "PHANTOM_T1" in air.names, 15)
        check(ok, f"scan response name now {sorted(air.names)}")

        print("7. STOP / START")
        board.command("STOP")
        await asyncio.sleep(2)
        air.reset()
        await asyncio.sleep(6)
        check(air.packets == 0, f"silent while stopped ({air.packets} packets in 6 s)")
        board.command("START")
        check(await wait_for(lambda: air.packets > 0, 10), "broadcasting again after START")

        print("8. settings survive a reboot")
        board.command("SET_MODE C")
        board.command("SET_MESSAGE persist test 42")
        board.ser.rts = True  # pulse EN: hardware reset, like unplugging
        time.sleep(0.1)
        board.ser.rts = False
        time.sleep(3)
        st = c.parse_status(board.command("STATUS"))
        check(st["msg"] == "persist test 42" and st["name"] == "PHANTOM_T1" and st["interval"] == "300",
              f"after reset: name={st['name']} msg=\"{st['msg']}\" interval={st['interval']}")
        air.reset()
        ok = await wait_for(lambda: any(m.text == "persist test 42" for m in air.messages), 15)
        check(ok, "saved message broadcast after reboot")

        check(air.bad == 0, "no corrupt frames received")

    print("\n9. restore factory defaults")
    try:
        board.command("RESET")
    except c.BoardError:
        pass
    time.sleep(3)
    st = c.parse_status(board.command("STATUS"))
    check(st["name"] == "PHANTOM_01" and st["mode"] == "B:DYNAMIC", f"defaults back: {st['name']} {st['mode']}")
    board.close()

    print(f"\n{sum(results)}/{len(results)} passed")
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    asyncio.run(main())
