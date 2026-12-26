"""PHANTOM live scanner — finds PHANTOM broadcasters and decodes them.

    python scanner.py              # live dashboard (Ctrl+C to quit)
    python scanner.py --log        # plain line-by-line output (good for piping/recording)
    python scanner.py --seconds 30 # stop after 30 s

Only PHANTOM devices are shown (company ID 0xFFFF + 'P' magic, or the PHANTOM
service UUID). Other nearby devices are ignored and never listed.
"""
import argparse
import asyncio
import collections
import time
from dataclasses import dataclass, field

from bleak import BleakScanner
from rich.console import Console, Group
from rich.live import Live
from rich.panel import Panel
from rich.table import Table
from rich.text import Text

import decoder as d

SPARK = "▁▂▃▄▅▆▇█"


@dataclass
class Node:
    address: str
    name: str = "?"
    rssi: int = 0
    rssi_hist: collections.deque = field(default_factory=lambda: collections.deque(maxlen=30))
    uuids: list = field(default_factory=list)
    mfr_hex: str = ""
    first_seen: float = 0.0
    last_seen: float = 0.0
    packets: int = 0
    frames: int = 0            # distinct seq numbers
    last_seq: int = -1
    lost: int = 0              # seq gaps (frames we never heard)
    crc_errors: int = 0
    mode: str = "?"
    telemetry: dict = field(default_factory=dict)
    message: d.Message = None
    times: collections.deque = field(default_factory=lambda: collections.deque(maxlen=50))


class Scanner:
    def __init__(self, log_mode=False):
        self.nodes = {}
        self.events = collections.deque(maxlen=12)
        self.reasm = d.Reassembler()
        self.log_mode = log_mode
        self.console = Console()
        self.started = time.time()

    # ------------------------------------------------------------ BLE callback
    def on_adv(self, dev, adv):
        mfr = adv.manufacturer_data.get(d.COMPANY_ID)
        is_phantom = (mfr is not None and len(mfr) > 0 and mfr[0] == d.MAGIC) or \
            d.SERVICE_UUID in [u.lower() for u in adv.service_uuids]
        if not is_phantom:
            return  # not ours: ignore completely
        now = time.time()
        n = self.nodes.get(dev.address)
        if n is None:
            n = self.nodes[dev.address] = Node(dev.address, first_seen=now)
            self.event(f"[green]NEW[/] PHANTOM node {dev.address}")
        n.packets += 1
        n.last_seen = now
        n.times.append(now)
        n.rssi = adv.rssi
        n.rssi_hist.append(adv.rssi)
        if adv.local_name and adv.local_name != n.name:
            if n.name != "?":
                self.event(f"[yellow]NAME[/] {n.name} → {adv.local_name}")
            n.name = adv.local_name
        if adv.service_uuids:
            n.uuids = adv.service_uuids
        if mfr is None:
            return
        n.mfr_hex = "FFFF " + mfr.hex(" ").upper()
        try:
            fr = d.decode_frame(mfr)
        except d.FrameError as e:
            n.crc_errors += 1
            self.event(f"[red]BAD FRAME[/] {dev.address}: {e}")
            return
        if fr.seq == n.last_seq:
            return  # same frame repeated (normal: each frame is sent several times)
        if n.last_seq >= 0:
            gap = (fr.seq - n.last_seq) % 256 - 1
            if 0 < gap < 50:
                n.lost += gap
        n.last_seq = fr.seq
        n.frames += 1
        if fr.mode_name != n.mode:
            if n.mode != "?":
                self.event(f"[magenta]MODE[/] {n.name if n.name != '?' else n.address}: {n.mode} → {fr.mode_name}")
            n.mode = fr.mode_name
        if fr.ptype == d.PKT_TELEMETRY:
            n.telemetry = fr.fields
        msg = self.reasm.feed(dev.address, fr)
        if msg:
            n.message = msg
            self.event(f"[cyan]MSG[/] {n.name if n.name != '?' else n.address} #{msg.msg_id} [{d.ENCODINGS[msg.enc]} "
                       f"{len(msg.encoded)}B/{msg.frags}f] [bold]{msg.text}[/]")

    def event(self, text):
        stamp = time.strftime("%H:%M:%S")
        self.events.append(f"[dim]{stamp}[/] {text}")
        if self.log_mode:
            self.console.print(f"[dim]{stamp}[/] {text}", highlight=False)

    # ------------------------------------------------------------ rendering
    @staticmethod
    def spark(hist):
        if not hist:
            return ""
        lo, hi = -100, -30
        return "".join(SPARK[min(7, max(0, int((v - lo) / (hi - lo) * 7)))] for v in hist)

    def render(self):
        now = time.time()
        tables = []
        for n in self.nodes.values():
            age = now - n.last_seen
            status = "[green]● LIVE[/]" if age < 5 else f"[red]○ silent {age:.0f}s[/]"
            rate = 0.0
            if len(n.times) > 1:
                rate = (len(n.times) - 1) / max(n.times[-1] - n.times[0], 1e-3)
            t = Table.grid(padding=(0, 2))
            t.add_column(style="bold cyan", justify="right")
            t.add_column()
            t.add_row("Device", f"[bold]{n.name}[/]  {status}")
            t.add_row("MAC", n.address)
            t.add_row("RSSI", f"{n.rssi} dBm  [blue]{self.spark(n.rssi_hist)}[/]")
            t.add_row("Service UUID", ", ".join(n.uuids) or "-")
            t.add_row("Manufacturer", n.mfr_hex or "-")
            t.add_row("Mode", n.mode)
            if n.message:
                m = n.message
                prog = self.reasm.progress(n.address)
                extra = f"  [dim](next: {prog[0]}/{prog[1]} parts)[/]" if prog and prog[0] < prog[1] else ""
                t.add_row("Message", Text(m.text, style="bold yellow"))
                t.add_row("", f"[dim]#{m.msg_id} {d.ENCODINGS[m.enc]} {len(m.encoded)} B in "
                              f"{m.frags} frag(s) · hex {m.encoded[:12].hex(' ').upper()}"
                              f"{'…' if len(m.encoded) > 12 else ''}[/]{extra}")
                t.add_row("", f"[dim]bin {d.bytes_to_binary(m.encoded[:4])}"
                              f"{' …' if len(m.encoded) > 4 else ''}[/]")
            else:
                t.add_row("Message", "[dim]waiting for a complete message…[/]")
            if n.telemetry:
                tm = n.telemetry
                t.add_row("Telemetry", f"node {tm['node_id']:04X} · up {tm['uptime_s']} s · "
                                       f"heap {tm['free_heap_kb']} KB · tx {tm['tx_dbm']} dBm · "
                                       f"interval {tm['interval_ms']} ms · err {tm['errors']}")
            t.add_row("Packets", f"{n.packets} adv ({rate:.1f} reports/s) · {n.frames} frames · "
                                 f"{n.lost} missed · {n.crc_errors} bad")
            t.add_row("Seen", f"first {time.strftime('%H:%M:%S', time.localtime(n.first_seen))} · "
                              f"last {time.strftime('%H:%M:%S', time.localtime(n.last_seen))}")
            tables.append(Panel(t, title=f"[bold magenta]PHANTOM[/] {n.address}", border_style="magenta"))
        if not tables:
            tables.append(Panel(f"Scanning for PHANTOM broadcasters… "
                                f"({now - self.started:.0f} s)", border_style="dim"))
        log = Panel("\n".join(self.events) or "[dim]no events yet[/]",
                    title="Advertisement changes", border_style="blue")
        return Group(*tables, log)


async def run(args):
    sc = Scanner(log_mode=args.log)
    async with BleakScanner(sc.on_adv):
        end = time.time() + args.seconds if args.seconds else None
        if args.log:
            sc.console.print("[bold magenta]PHANTOM scanner[/] (log mode) — Ctrl+C to stop")
            while not end or time.time() < end:
                await asyncio.sleep(0.25)
        else:
            with Live(sc.render(), console=sc.console, refresh_per_second=4, screen=False) as live:
                while not end or time.time() < end:
                    await asyncio.sleep(0.25)
                    live.update(sc.render())
    return sc


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--log", action="store_true", help="plain event log instead of dashboard")
    ap.add_argument("--seconds", type=float, default=0, help="stop after N seconds")
    args = ap.parse_args()
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        pass
    except OSError as e:
        print(f"Bluetooth error: {e}\nIs Bluetooth turned on?")


if __name__ == "__main__":
    main()
