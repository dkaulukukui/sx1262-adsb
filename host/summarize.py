#!/usr/bin/env python3
"""Hour-by-hour report on an unattended avr_bridge run.

Point it at the folder the bridge was given as both --log and --record:

  py host/avr_bridge.py auto --log RUN --record RUN --quiet
  py host/summarize.py RUN --ref 21.3,-157.8

It reads RUN/messages-*.tsv (each forwarded message with its arrival time),
RUN/status.log (the receiver's counters once a minute) and RUN/trace-*.txt
(saved strong captures), and prints one row per hour followed by every
aircraft heard. --ref is the receiver's latitude and longitude. It decodes
airborne positions from single messages, which is valid within about 300 km
of it. Without --ref, position messages are counted but not placed.

Columns:
  min        minutes of the hour with a status line (bridge and board up)
  triggers   captures the radio started (status "bursts")
  full       captures turned away because the queue was full ("queue_full")
  evict      waiting captures that gave up their slot ("evicted")
  filt       captures the shape check skipped ("filtered")
  traces     strong captures the bridge saved
  msgs       messages decoded and forwarded
  ac         distinct ICAO addresses
  pos        airborne position messages
  km         farthest decoded position
"""
import argparse
import csv
import datetime
import glob
import math
import os
import re
import sys
from collections import defaultdict

CHARS = "#ABCDEFGHIJKLMNOPQRSTUVWXYZ##### ###############0123456789######"
COUNTERS = ("bursts", "queue_full", "evicted", "filtered")


def nl(lat):
    """Number of CPR longitude zones at this latitude."""
    if abs(lat) >= 87:
        return 1
    a = 1 - math.cos(math.pi / 30)
    return math.floor(2 * math.pi / math.acos(1 - a / math.cos(math.radians(lat)) ** 2))


def local_cpr(ref, odd, lat_cpr, lon_cpr):
    dlat = 360 / (60 - odd)
    j = math.floor(ref[0] / dlat) + math.floor(0.5 + (ref[0] % dlat) / dlat - lat_cpr)
    lat = dlat * (j + lat_cpr)
    dlon = 360 / max(nl(lat) - odd, 1)
    m = math.floor(ref[1] / dlon) + math.floor(0.5 + (ref[1] % dlon) / dlon - lon_cpr)
    return lat, dlon * (m + lon_cpr)


def km_between(a, b):
    la1, lo1, la2, lo2 = map(math.radians, (a[0], a[1], b[0], b[1]))
    h = math.sin((la2 - la1) / 2) ** 2 + math.cos(la1) * math.cos(la2) * math.sin((lo2 - lo1) / 2) ** 2
    return 6371 * 2 * math.asin(min(1, math.sqrt(h)))


def baro_ft(code):
    """12-bit altitude field; only the 25 ft (Q bit set) encoding."""
    if not code & 0x10:
        return None
    return ((code >> 5) << 4 | (code & 0xF)) * 25 - 1000


def decode(word, ref):
    """What an extended squitter says: a dict with any of
    callsign, position, alt_ft, km. Empty for other formats."""
    msg = bytes.fromhex(word)
    if len(msg) != 14 or msg[0] >> 3 not in (17, 18):
        return {}
    me = int.from_bytes(msg[4:11], "big")
    tc = me >> 51
    out = {}
    if 1 <= tc <= 4:
        out["callsign"] = "".join(CHARS[(me >> (42 - 6 * i)) & 63] for i in range(8)).strip("# ")
    elif 9 <= tc <= 18 or 20 <= tc <= 22:
        out["position"] = True
        code = (me >> 36) & 0xFFF
        out["alt_ft"] = baro_ft(code) if tc <= 18 else round(code * 3.28084)
        if ref:
            odd = (me >> 34) & 1
            lat, lon = local_cpr(ref, odd, ((me >> 17) & 0x1FFFF) / 131072, (me & 0x1FFFF) / 131072)
            km = km_between(ref, (lat, lon))
            if km < 300:  # A single message only resolves the zone near ref.
                out["km"] = km
    return out


def read_messages(folder):
    for path in sorted(glob.glob(os.path.join(folder, "messages-*.tsv"))):
        with open(path) as f:
            for line in f:
                if line.startswith("#") or not line.strip():
                    continue
                stamp, address, df, word = line.rstrip("\n").split("\t")
                yield datetime.datetime.strptime(stamp, "%Y-%m-%d %H:%M:%S.%f"), address, int(df), word


def read_status(folder):
    """Yield (time, boot id, counters) from status.log."""
    path = os.path.join(folder, "status.log")
    if not os.path.exists(path):
        return
    with open(path) as f:
        for line in f:
            m = re.match(r"(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d) SXSTATUS (\w+) ", line)
            if not m:
                continue
            values = dict(re.findall(r"(\w+)=(\d+)", line))
            yield (datetime.datetime.strptime(m.group(1), "%Y-%m-%d %H:%M:%S"), m.group(2),
                   {k: int(values.get(k, 0)) for k in COUNTERS})


def read_traces(folder):
    for path in glob.glob(os.path.join(folder, "trace-*.txt")):
        m = re.search(r"trace-(\d{8}-\d{6})\.txt$", path)
        if m:
            yield datetime.datetime.strptime(m.group(1), "%Y%m%d-%H%M%S")


def parse_time(text):
    for form in ("%Y-%m-%d %H:%M", "%Y-%m-%d"):
        try:
            return datetime.datetime.strptime(text, form)
        except ValueError:
            pass
    raise argparse.ArgumentTypeError(f"expected YYYY-MM-DD [HH:MM], got {text!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=__doc__.split("\n\n", 1)[1])
    parser.add_argument("folder", help="the bridge's --log/--record folder")
    parser.add_argument("--ref", help="receiver LAT,LON in decimal degrees")
    parser.add_argument("--since", type=parse_time, help="start, YYYY-MM-DD [HH:MM]")
    parser.add_argument("--until", type=parse_time, help="end, YYYY-MM-DD [HH:MM]")
    parser.add_argument("--csv", metavar="FILE", help="also write the hourly rows to FILE")
    args = parser.parse_args()
    ref = tuple(float(v) for v in args.ref.split(",")) if args.ref else None

    def wanted(t):
        return (not args.since or t >= args.since) and (not args.until or t < args.until)

    hours = defaultdict(lambda: defaultdict(int))
    hour_aircraft = defaultdict(set)
    aircraft = {}

    def hour(t):
        return t.replace(minute=0, second=0, microsecond=0)

    for t, address, df, word in read_messages(args.folder):
        if not wanted(t):
            continue
        h = hours[hour(t)]
        h["msgs"] += 1
        hour_aircraft[hour(t)].add(address)
        a = aircraft.setdefault(address, {"first": t, "last": t, "msgs": 0, "pos": 0, "km": 0.0,
                                          "callsign": "", "alts": []})
        a["last"] = t
        a["msgs"] += 1
        info = decode(word, ref)
        if "callsign" in info:
            a["callsign"] = info["callsign"]
        if info.get("position"):
            h["pos"] += 1
            a["pos"] += 1
            if info.get("alt_ft") is not None:
                a["alts"].append(info["alt_ft"])
        if "km" in info:
            h["km"] = max(h["km"], info["km"])
            a["km"] = max(a["km"], info["km"])

    previous = None
    for t, boot, counters in read_status(args.folder):
        if wanted(t):
            h = hours[hour(t)]
            h["min"] += 1
            # The first line only sets the starting point. After that, a new
            # boot id or a counter that went down means the board restarted
            # and counted from zero since.
            for k in COUNTERS if previous else ():
                same = previous[0] == boot and counters[k] >= previous[1][k]
                h[k] += counters[k] - previous[1][k] if same else counters[k]
        previous = (boot, counters)

    for t in read_traces(args.folder):
        if wanted(t):
            hours[hour(t)]["traces"] += 1

    if not hours:
        sys.exit(f"nothing to report in {args.folder}")
    columns = ("min", "triggers", "full", "evict", "filt", "traces", "msgs", "ac", "pos", "km")
    keys = ("min", "bursts", "queue_full", "evicted", "filtered", "traces", "msgs", "ac", "pos", "km")
    rows = []
    for h in sorted(hours):
        v = hours[h]
        v["ac"] = len(hour_aircraft[h])
        rows.append([h.strftime("%Y-%m-%d %H:00")] + [v[k] for k in keys])
    total = ["total"] + [sum(r[i + 1] for r in rows) for i in range(len(keys))]
    total[keys.index("ac") + 1] = len(aircraft)
    total[keys.index("km") + 1] = max(r[keys.index("km") + 1] for r in rows)

    def show(row):
        cells = [f"{c:.0f}" if isinstance(c, float) else str(c) for c in row]
        return f"{cells[0]:<17}" + "".join(f"{c:>9}" for c in cells[1:])

    print(show(["hour"] + list(columns)))
    for row in rows:
        print(show(row))
    print(show(total))
    expected = len(rows) * 60
    if total[1] < expected:
        print(f"\nStatus lines cover {total[1]} of {expected} minutes: the bridge or board was down "
              "for the rest, or the hour is only partly inside the report.")

    if aircraft:
        print(f"\n{'address':<8} {'callsign':<9} {'first':<17} {'last':<8} {'msgs':>5} {'pos':>4} "
              f"{'km':>5}  altitude ft")
        for address, a in sorted(aircraft.items(), key=lambda kv: kv[1]["first"]):
            alts = f"{min(a['alts'])}-{max(a['alts'])}" if a["alts"] else ""
            km = f"{a['km']:.1f}" if a["km"] else ""
            print(f"{address:<8} {a['callsign']:<9} {a['first']:%Y-%m-%d %H:%M} {a['last']:%H:%M}   "
                  f"{a['msgs']:>5} {a['pos']:>4} {km:>5}  {alts}")

    if args.csv:
        with open(args.csv, "w", newline="") as f:
            writer = csv.writer(f)
            writer.writerow(["hour"] + list(columns))
            writer.writerows(rows)


if __name__ == "__main__":
    main()
