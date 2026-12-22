#!/usr/bin/env python3
"""Serve a receiver's AVR stream over TCP for ADS-B software.

The nRF52 boards print each accepted reply as "*<HEX>;" after "stream avr".
dump1090, readsb and Virtual Radar Server read that format from a TCP
socket, not from a serial port. This bridge reads the receiver's USB serial
port and forwards only well-formed AVR lines:

  * as a raw-output server (default 127.0.0.1:30002, like dump1090's port
    30002), for VRS ("AVR or Beast raw feed") or readsb
    --net-connector 127.0.0.1,30002,raw_in;
  * optionally pushed to a raw-input port, such as dump1090's 30001.

On opening the port it sends "stream avr", which the receiver saves in flash.
Send "stream sx" in a serial terminal to restore the usual SX output.

With --record DIR it also keeps the receiver's 18-capture bench trace running
through the same connection: arm, dump, save the dump when a capture looks
like a strong reply (--min-db above the floor and active for --min-us), and
arm again. It asks for "status" once a
minute into DIR/status.log. The AVR stream keeps flowing throughout.

For long unattended runs:
  * --log DIR appends every forwarded message, with the time it arrived,
    to DIR/messages-YYYYMMDD.tsv (host/summarize.py reports on these);
  * --logfile FILE sends the bridge's own log to FILE instead of stderr,
    which pythonw (no console) needs;
  * a port of "auto" picks the first USB serial port with the Adafruit
    nRF52 vendor ID (239A), used by the RAK4630 and the T-Echo, so the
    bridge follows the board if Windows gives it a new COM number.
host/install_bridge_task.ps1 starts it this way at every Windows log-on.
Requires pyserial: python -m pip install pyserial
"""
import os
import argparse
import datetime
import re
import socket
import sys
import threading
import time

try:
    import serial
except ImportError:
    sys.exit("avr_bridge needs pyserial: python -m pip install pyserial")

AVR = re.compile(rb"^\*(?:[0-9A-Fa-f]{14}|[0-9A-Fa-f]{28});$")
NRF52_VID = 0x239A
LOG = sys.stderr   # None under pythonw; then the log is dropped unless --logfile.


def log(text):
    if LOG is not None:
        print(f"{time.strftime('%H:%M:%S')} {text}", file=LOG, flush=True)


def find_port(spec):
    if spec.lower() != "auto":
        return spec
    from serial.tools import list_ports
    for info in sorted(list_ports.comports(), key=lambda p: p.device):
        if info.vid == NRF52_VID:
            return info.device
    raise serial.SerialException("no nRF52 receiver (USB vendor 239A) is plugged in")


class MessageLog:
    """One tab-separated line per forwarded message, in a file per day:
    local time to the millisecond, ICAO address, downlink format, message."""

    def __init__(self, folder):
        self.folder = folder
        os.makedirs(folder, exist_ok=True)

    def send(self, data):
        now = datetime.datetime.now()
        word = data.strip().decode()[1:-1]
        df = int(word[:2], 16) >> 3
        path = os.path.join(self.folder, f"messages-{now:%Y%m%d}.tsv")
        try:
            new = not os.path.exists(path)
            with open(path, "a") as f:
                if new:
                    f.write("# time\taddress\tdf\tmessage\n")
                f.write(f"{now:%Y-%m-%d %H:%M:%S}.{now.microsecond // 1000:03d}\t"
                        f"{word[2:8]}\t{df}\t{word}\n")
        except OSError as e:  # A full or locked disk must not stop the stream.
            log(f"message log: {e}")


def address(text, default_host):
    host, _, port = text.rpartition(":")
    return (host or default_host, int(port))


class Clients:
    """Connections accepted by the raw-output server."""

    def __init__(self):
        self.lock = threading.Lock()
        self.socks = []

    def serve(self, server):
        while True:
            sock, peer = server.accept()
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.settimeout(2)  # A stalled reader must not hold up the others.
            with self.lock:
                self.socks.append(sock)
            log(f"client {peer[0]}:{peer[1]} connected")

    def send(self, data):
        with self.lock:
            for sock in list(self.socks):
                try:
                    sock.sendall(data)
                except OSError:
                    self.socks.remove(sock)
                    sock.close()
                    log("client disconnected")


class Pusher:
    """One outgoing connection to a raw-input port, retried every 5 s."""

    def __init__(self, where):
        self.where = where
        self.sock = None
        self.next_try = 0.0

    def send(self, data):
        if self.sock is None:
            if time.monotonic() < self.next_try:
                return
            self.next_try = time.monotonic() + 5
            try:
                self.sock = socket.create_connection(self.where, timeout=2)
                log(f"pushing AVR to {self.where[0]}:{self.where[1]}")
            except OSError as e:
                log(f"push to {self.where[0]}:{self.where[1]} failed: {e}")
                return
        try:
            self.sock.sendall(data)
        except OSError:
            self.sock.close()
            self.sock = None
            log("push connection lost")


class Recorder:
    """Cycles "trace arm" / "trace dump" and keeps the strong dumps.

    The firmware fills its 18 trace slots with the next captures after
    arming, often within a second, then stops until the dump. Each SXTRACE
    line reads: block first_ms last_ms floor outcome raw_hex. The floor and
    raw readings are half-dB codes, lower meaning stronger.
    """

    HOLD = 1.5        # Seconds between arming and dumping.
    TIMEOUT = 10.0    # Give up on a dump that never ends (board reset).

    def __init__(self, folder, min_db, min_us, status_every):
        self.folder = folder
        self.min_db = min_db
        self.min_us = min_us
        self.status_every = status_every
        os.makedirs(folder, exist_ok=True)
        self.reset()

    def reset(self):
        self.state = "idle"
        self.since = 0.0
        self.next_status = 0.0
        self.lines = []
        self.cycles = self.saved = 0

    def tick(self, port, now):
        if self.status_every and now >= self.next_status:
            port.write(b"status\n")
            self.next_status = now + self.status_every
        if self.state == "idle":
            port.write(b"trace arm\n")
            self.state, self.since = "armed", now
        elif self.state == "armed" and now - self.since >= self.HOLD:
            port.write(b"trace dump\n")
            self.state, self.since, self.lines = "dumping", now, []
        elif self.state == "dumping" and now - self.since >= self.TIMEOUT:
            log("trace dump did not finish; arming again")
            self.state = "idle"

    def line(self, text):
        """Consume a receiver line. Return True if it belonged to us."""
        if text.startswith("SXTRACE ") and self.state == "dumping":
            self.lines.append(text)
        elif text == "SXEND" and self.state == "dumping":
            self.finish()
            self.state = "idle"
        elif text.startswith("SXSTATUS "):
            with open(os.path.join(self.folder, "status.log"), "a") as f:
                f.write(f"{datetime.datetime.now():%Y-%m-%d %H:%M:%S} {text}\n")
        elif text.startswith("SXARMED"):
            pass
        else:
            return False
        return True

    @staticmethod
    def sustained_us(floor, raw):
        """Longest stretch, in microseconds, in which every 16-sample window
        has at least half its samples 6 dB (12 codes) above the floor. A
        112-bit reply spans about 130 us; noise bursts here stay under 75 us."""
        above = [v < floor - 12 for v in raw]
        best = run = 0
        for i in range(len(raw) - 16):
            run = run + 1 if sum(above[i:i + 16]) >= 8 else 0
            best = max(best, run)
        return (best + 16) * 0.75 if best else 0.0

    def finish(self):
        self.cycles += 1
        peaks, strong = [], []
        for text in self.lines:
            fields = text.split()
            if len(fields) != 7 or len(fields[6]) != 512:
                continue
            floor, raw = int(fields[4]), bytes.fromhex(fields[6])
            peak = (floor - min(raw)) / 2
            peaks.append(peak)
            if peak >= self.min_db and self.sustained_us(floor, raw) >= self.min_us:
                strong.append(peak)
        if not strong:
            return
        stamp = f"{datetime.datetime.now():%Y%m%d-%H%M%S}"
        base = os.path.join(self.folder, f"trace-{stamp}")
        with open(base + ".txt", "w") as f:
            f.write(f"# {stamp} {len(peaks)} captures, peaks (dB above floor): "
                    + " ".join(f"{p:.1f}" for p in peaks) + "\n")
            f.write("\n".join(self.lines) + "\n")
        with open(base + ".tsv", "w") as f:  # host/build/replay < trace-....tsv
            for text in self.lines:
                block, first, last, floor, _, raw = text.split()[1:7]
                f.write(f"{block}\t{first}\t{last}\t{floor}\t{raw}\n")
        self.saved += 1
        log(f"saved {os.path.basename(base)}: {len(strong)} of {len(peaks)} captures look like "
            f"replies (>= {self.min_db:g} dB for >= {self.min_us:g} us), strongest {max(strong):.1f} dB "
            f"({self.saved} saved in {self.cycles} cycles)")


def bridge(args, sinks):
    recorder = (Recorder(args.record, args.min_db, args.min_us, args.status_every)
                if args.record else None)
    last_error = None
    while True:
        try:
            name = find_port(args.port)
            # pyserial raises DTR on opening. The firmware prints only while
            # a terminal holds it.
            with serial.Serial(name, args.baud, timeout=0.2) as port:
                log(f"opened {name}")
                last_error = None
                if not args.keep_mode:
                    port.write(b"stream avr\n")
                if recorder:
                    recorder.reset()
                pending = b""
                while True:
                    if recorder:
                        recorder.tick(port, time.monotonic())
                    pending += port.read(port.in_waiting or 1)
                    *lines, pending = pending.split(b"\n")
                    if len(pending) > 4096:  # A long SX line; nothing to forward.
                        pending = b""
                    for raw in lines:
                        line = raw.strip()
                        if AVR.match(line):
                            message = line.upper() + b"\n"
                            for sink in sinks:
                                sink.send(message)
                            if not args.quiet:
                                print(message.decode().strip(), flush=True)
                        elif recorder and recorder.line(line.decode(errors="replace")):
                            pass
                        elif line and args.echo:
                            log(line[:200].decode(errors="replace"))
        except (serial.SerialException, OSError) as e:
            # An unplugged board would otherwise log every 2 s for hours.
            if str(e) != last_error:
                log(f"{args.port}: {e}; retrying every 2 s")
                last_error = str(e)
            time.sleep(2)
        except Exception as e:  # Keep an unattended run alive; note what broke.
            log(f"unexpected {type(e).__name__}: {e}; restarting in 5 s")
            last_error = None
            time.sleep(5)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("port", help="serial port, e.g. COM6 or /dev/ttyACM0, or auto")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--listen", default="127.0.0.1:30002",
                        help="HOST:PORT for the raw-output server (default %(default)s)")
    parser.add_argument("--push", metavar="HOST:PORT",
                        help="also push to a raw-input port, e.g. dump1090's 30001")
    parser.add_argument("--keep-mode", action="store_true",
                        help="do not send 'stream avr' on opening the port")
    parser.add_argument("--echo", action="store_true",
                        help="log the receiver's other lines to stderr")
    parser.add_argument("--quiet", action="store_true",
                        help="do not print forwarded messages to stdout")
    parser.add_argument("--record", metavar="DIR",
                        help="keep the bench trace running and save strong captures here")
    parser.add_argument("--min-db", type=float, default=15,
                        help="a saved capture must peak this far above the floor "
                             "(default %(default)s)")
    parser.add_argument("--min-us", type=float, default=90,
                        help="and stay 6 dB above it this long; a 112-bit reply spans "
                             "about 130 us, a 56-bit one about 70 (default %(default)s)")
    parser.add_argument("--status-every", type=float, default=60,
                        help="seconds between status lines in DIR/status.log; 0 turns them off "
                             "(default %(default)s)")
    parser.add_argument("--log", metavar="DIR",
                        help="append each message with its arrival time to DIR/messages-YYYYMMDD.tsv")
    parser.add_argument("--logfile", metavar="FILE",
                        help="write the bridge's own log to FILE instead of stderr")
    args = parser.parse_args()

    global LOG
    if args.logfile:
        LOG = open(args.logfile, "a", buffering=1)
    clients = Clients()
    sinks = [clients]
    if args.log:
        sinks.append(MessageLog(args.log))
    where = address(args.listen, "127.0.0.1")
    try:
        server = socket.create_server(where)  # Fail here if the port is taken.
    except OSError as e:
        log(f"cannot listen on {where[0]}:{where[1]}: {e} (is another bridge running?)")
        sys.exit(1)
    log(f"serving AVR on {where[0]}:{where[1]}")
    threading.Thread(target=clients.serve, args=(server,), daemon=True).start()
    if args.push:
        sinks.append(Pusher(address(args.push, "127.0.0.1")))
    try:
        bridge(args, sinks)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
