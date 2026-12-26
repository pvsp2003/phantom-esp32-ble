"""PHANTOM controller — configure the ESP32 over USB serial.

    python controller.py status
    python controller.py name PHANTOM_02
    python controller.py message "Meet at gate 7"
    python controller.py mode D
    python controller.py interval 500
    python controller.py tx -3
    python controller.py rotate 3000
    python controller.py start | stop | reset | ping | help
    python controller.py encode "SYSTEM ACTIVE"      # preview encodings offline (no board needed)
    python controller.py shell                       # interactive: type raw commands

Options: --port COM6 (auto-detected if omitted), --verbose (show board logs)
Settings are saved on the ESP32 and survive power cycles.
"""
import argparse
import sys
import time

import serial
from serial.tools import list_ports
from rich.console import Console
from rich.table import Table

import decoder as d

console = Console(highlight=False)
USB_UART_VIDS = {0x10C4: "CP210x", 0x1A86: "CH34x", 0x0403: "FTDI", 0x303A: "Espressif USB"}
MODES = {"A": "static", "B": "dynamic", "C": "message", "D": "binary", "E": "random"}


class BoardError(Exception):
    pass


# ------------------------------------------------------------ connection
def find_port():
    cands = [p for p in list_ports.comports() if p.vid in USB_UART_VIDS]
    if len(cands) == 1:
        return cands[0].device
    ports = ", ".join(f"{p.device} ({p.description})" for p in list_ports.comports()) or "none"
    if not cands:
        raise BoardError(f"no ESP32 USB-serial adapter found. Ports: {ports}")
    raise BoardError(f"several adapters found, pick one with --port. Ports: {ports}")


class Board:
    def __init__(self, port=None, verbose=False):
        self.port = port or find_port()
        self.verbose = verbose
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = self.port, 115200, 0.1
        s.dtr = False  # don't reset the ESP32 on open
        s.rts = False
        try:
            s.open()
        except serial.SerialException as e:
            if "denied" in str(e).lower() or "busy" in str(e).lower():
                raise BoardError(f"{self.port} is in use — close Arduino Serial Monitor or other "
                                 f"programs using it") from e
            raise BoardError(f"cannot open {self.port}: {e}") from e
        self.ser = s

    def command(self, cmd, timeout=3.0, retries=1):
        """Send one command, return the reply text after 'OK '. Raises on ERR/timeout."""
        for attempt in range(retries + 1):
            self.ser.reset_input_buffer()
            self.ser.write((cmd + "\n").encode("ascii"))
            deadline = time.time() + timeout
            pending = b""
            while time.time() < deadline:
                try:
                    chunk = self.ser.readline()
                except serial.SerialException as e:
                    raise BoardError(f"connection lost: {e}") from e
                pending += chunk
                if not pending.endswith(b"\n"):
                    continue  # readline timed out mid-line: wait for the rest
                line = pending.decode("ascii", "replace").strip()
                pending = b""
                if not line:
                    continue
                if line.startswith("OK"):
                    return line[2:].strip()
                if line.startswith("ERR"):
                    raise BoardError(line[3:].strip())
                if self.verbose or line.startswith("[help]"):
                    console.print(f"[dim]  board> {line}[/]")
            if attempt < retries:
                console.print("[yellow]no reply, retrying…[/]")
        raise BoardError(f"no reply to '{cmd}' after {retries + 1} tries — is PHANTOM firmware running?")

    def close(self):
        self.ser.close()


def parse_status(text):
    """'STATUS k=v k=v msg="..."' -> dict"""
    body = text.split(" ", 1)[1] if text.startswith("STATUS") else text
    out = {}
    # msg is last and may contain any printable char (quotes too): split it off first
    if ' msg="' in body:
        body, msg = body.split(' msg="', 1)
        out["msg"] = msg[:-1] if msg.endswith('"') else msg
    for tok in body.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    if "state" not in out:
        raise BoardError(f"unexpected STATUS reply: {text!r}")
    return out


def show_status(st):
    t = Table(title="PHANTOM status", show_header=False, border_style="magenta")
    t.add_column(style="bold cyan", justify="right")
    t.add_column()
    state = st.get("state", "?")
    color = "green" if state == "ADVERTISING" else "red"
    rows = [
        ("State", f"[{color}]{state}[/]" + ("" if st.get("enabled") == "1" else "  (stopped by user)")),
        ("Name", st.get("name")), ("MAC", st.get("mac")),
        ("Mode", st.get("mode")), ("Message", f"[yellow]{st.get('msg')}[/]"),
        ("Encoding", f"{st.get('enc')} in {st.get('frags')} fragment(s)"),
        ("Interval", f"{st.get('interval')} ms"), ("TX power", f"{st.get('tx')} dBm"),
        ("Rotate", f"{st.get('rotate')} ms (modes B/E)"),
        ("Counters", f"seq {st.get('seq')} · updates {st.get('updates')} · errors {st.get('errors')} "
                     f"· restarts {st.get('restarts')}"),
        ("System", f"fw {st.get('fw')} · heap {int(st.get('heap', 0)) // 1024} KB · up {st.get('uptime')} s"),
    ]
    for k, v in rows:
        t.add_row(k, str(v))
    console.print(t)


# ------------------------------------------------------------ validation (before touching the board)
def validate(cmd, arg):
    if cmd == "name":
        if not arg or len(arg) > 29 or any(not 0x21 <= ord(c) <= 0x7E for c in arg):
            return "name must be 1-29 printable ASCII characters, no spaces"
        if len(arg) > 11:
            console.print("[yellow]note: names over 11 chars are broadcast shortened "
                          "(no room next to the service UUID)[/]")
    elif cmd == "message":
        return d.validate_message(arg)
    elif cmd == "mode":
        if arg.upper() not in MODES:
            return "mode must be one of " + ", ".join(f"{k}={v}" for k, v in MODES.items())
    elif cmd in ("interval", "tx", "rotate"):
        lo, hi = {"interval": (100, 10240), "tx": (-12, 9), "rotate": (1000, 60000)}[cmd]
        try:
            v = int(arg)
        except (TypeError, ValueError):
            return f"{cmd} must be an integer"
        if not lo <= v <= hi:
            return f"{cmd} must be between {lo} and {hi}"
    return None


def preview_encoding(text):
    err = d.validate_message(text)
    if err:
        raise BoardError(err)
    t = Table(title=f'Encodings of "{text}"', border_style="cyan")
    for c in ("encoding", "bytes", "frags", "hex", "decodes as"):
        t.add_column(c)
    best = d.encode_smallest(text)
    for enc, fn in ((d.ENC_ASCII, d.encode_ascii), (d.ENC_SIXBIT, d.encode_sixbit), (d.ENC_DICT, d.encode_dict)):
        try:
            data = fn(text)
        except ValueError as e:
            t.add_row(d.ENCODINGS[enc], "-", "-", f"[red]{e}[/]", "")
            continue
        frags = max(1, -(-len(data) // d.FRAG_CHUNK))
        mark = " ★" if best and best[0] == enc else ""
        t.add_row(d.ENCODINGS[enc] + mark, str(len(data)), str(frags) if frags <= 4 else "[red]too long[/]",
                  data[:16].hex(" ").upper() + (" …" if len(data) > 16 else ""),
                  d.decode_message(enc, data))
    console.print(t)
    console.print(f"[dim]ASCII → binary: {d.text_to_binary(text[:6])}{' …' if len(text) > 6 else ''}[/]")
    console.print("[dim]★ = what modes B/D/E would send; modes A/C always send ASCII[/]")


# ------------------------------------------------------------ commands
SIMPLE = {"start": "START", "stop": "STOP", "ping": "PING", "help": "HELP", "reset": "RESET"}
SETTERS = {"name": "SET_NAME", "message": "SET_MESSAGE", "mode": "SET_MODE",
           "interval": "SET_INTERVAL", "tx": "SET_TX", "rotate": "SET_ROTATE"}


def run_command(board, cmd, arg):
    if cmd == "status":
        show_status(parse_status(board.command("STATUS")))
    elif cmd in SIMPLE:
        console.print(f"[green]✔[/] {board.command(SIMPLE[cmd])}")
    elif cmd in SETTERS:
        err = validate(cmd, arg)
        if err:
            raise BoardError(err)
        console.print(f"[green]✔[/] {board.command(f'{SETTERS[cmd]} {arg}')}")
    else:
        raise BoardError(f"unknown command {cmd}")


def shell(board):
    console.print(f"[bold magenta]PHANTOM shell[/] on {board.port} — raw firmware commands "
                  f"(HELP for list), 'quit' to exit")
    while True:
        try:
            line = input("phantom> ").strip()
        except (EOFError, KeyboardInterrupt):
            break
        if line.lower() in ("quit", "exit"):
            break
        if not line:
            continue
        try:
            reply = board.command(line)
            if reply.startswith("STATUS"):
                show_status(parse_status(reply))
            else:
                console.print(f"[green]OK[/] {reply}")
        except BoardError as e:
            console.print(f"[red]ERR[/] {e}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port")
    ap.add_argument("--verbose", "-v", action="store_true")
    ap.add_argument("command", choices=["status", "shell", "encode", *SIMPLE, *SETTERS])
    ap.add_argument("value", nargs="*", help="value for setters (messages may contain spaces)")
    args = ap.parse_args()
    arg = " ".join(args.value)
    try:
        if args.command == "encode":
            preview_encoding(arg)
            return
        board = Board(args.port, args.verbose)
        try:
            if args.command == "shell":
                shell(board)
            else:
                run_command(board, args.command, arg)
        finally:
            board.close()
    except BoardError as e:
        console.print(f"[red]✘ {e}[/]")
        sys.exit(1)


if __name__ == "__main__":
    main()
