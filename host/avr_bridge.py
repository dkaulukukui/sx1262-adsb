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
Requires pyserial: python -m pip install pyserial
"""
import argparse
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


def log(text):
    print(f"{time.strftime('%H:%M:%S')} {text}", file=sys.stderr, flush=True)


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


def bridge(args, sinks):
    while True:
        try:
            # pyserial raises DTR on opening. The firmware prints only while
            # a terminal holds it.
            with serial.Serial(args.port, args.baud, timeout=1) as port:
                log(f"opened {args.port}")
                if not args.keep_mode:
                    port.write(b"stream avr\n")
                pending = b""
                while True:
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
                        elif line and args.echo:
                            log(line[:200].decode(errors="replace"))
        except (serial.SerialException, OSError) as e:
            log(f"{args.port}: {e}; retrying in 2 s")
            time.sleep(2)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("port", help="serial port, e.g. COM6 or /dev/ttyACM0")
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
    args = parser.parse_args()

    clients = Clients()
    sinks = [clients]
    where = address(args.listen, "127.0.0.1")
    server = socket.create_server(where)  # Fail here if the port is taken.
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
