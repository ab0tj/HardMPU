#!/usr/bin/env python3
"""mpuloop.py - MIDI side of MPUTEST.COM.

Wire the MPU's MIDI OUT to this PC's MIDI IN and this PC's MIDI OUT to the
MPU's MIDI IN. Run this first, then MPUTEST on the PC-98.

MPUTEST sends a marker F0 7D 01 nn F7 at the start of test nn. This script
then sends the MIDI IN data for that test (STIM[nn], starting 200 ms after
the marker) and logs everything that comes from the MPU's MIDI OUT.

    python3 mpuloop.py [/dev/snd/midiCxDy] [log file]
    python3 mpuloop.py --loopback [/dev/snd/midiCxDy]

Stop with Ctrl-C after MPUTEST ends. Every 2 s it shows how many bytes
came in from the MPU (and how many of them were not F8) and how many test
markers were seen, so a missing cable shows at once.

--loopback checks the MIDI interface alone: connect its MIDI OUT to its
own MIDI IN with one cable.

    python3 mpuloop.py --sysexf8 [/dev/snd/midiCxDy]

--sysexf8 (same one cable) checks whether the MIDI interface keeps an
EXCLUSIVE that has a MIDI CLOCK (F8) inside it. It sends 240 messages
F0 7D 02 nn mm F7, five in six with an F8 at one place inside, and counts
what comes back for each place.

In the normal mode, test 48 (MPUTEST X) is the same check through the
MPU: MPUTEST sends 200 messages F0 7D 02 nn F7 with $DF, and at the end
this script prints how many came back whole, with an F8 inside, broken
or not at all.
"""
import os, select, signal, sys, time

LOOPBACK = "--loopback" in sys.argv
SYSEXF8 = "--sysexf8" in sys.argv
sys.argv = [a for a in sys.argv if a not in ("--loopback", "--sysexf8")]

DEV = sys.argv[1] if len(sys.argv) > 1 else "/dev/snd/midiC4D0"
LOG = sys.argv[2] if len(sys.argv) > 2 else "mpuloop.log"
START_MS = 200


def h(s):
    return bytes.fromhex(s)


# MIDI IN data per test: list of (ms after start, bytes)
NOTES = [(0, h("90 3C 40")), (100, h("90 40 40")), (300, h("80 3C 40")),
         (400, h("90 40 00"))]
STIM = {
    10: [(0, h("90 3C 40")), (100, h("3E 40")),         # running status
         (200, h("FE")),                                 # active sensing
         (300, h("3C 00")),
         (400, h("90 40 F8 40")),                        # clock inside a message
         (500, h("40 00")),
         (600, h("91 3C 40 3C 00"))],
    11: [(0, h("E0 00 50")), (100, h("B0 01 40")), (200, h("B0 07 64")),
         (300, h("B0 40 7F")), (400, h("B0 40 00")), (500, h("B0 60 01")),
         (600, h("D0 40")), (700, h("A0 3C 20")), (800, h("C0 05"))],
    13: [(0, h("90 3C 40")), (100, h("91 3E 40")), (300, h("80 3C 40")),
         (400, h("81 3E 40"))],
    16: [(0, h("90 3C 40")), (100, h("90 40 40")), (200, h("B0 7B 00")),
         (400, h("B0 7B 00")), (500, h("91 43 40")), (600, h("B1 7B 00"))],
    17: [(0, h("B0 7C 00")), (100, h("B0 7E 01")), (200, h("B0 7A 00")),
         (300, h("B0 79 00")), (400, h("B0 78 00"))],
    19: [(0, h("F0 41 10 42 12 40 00 7F 00 41 F7")), (300, h("90 3C 40")),
         (400, h("80 3C 40"))],
    20: [(0, h("F0 41 10 42 12 40 00 7F 00 41 F7")),
         (300, h("F0 01 02 03 90 3C 40")),               # ended by a status
         (400, h("80 3C 40"))],
    22: NOTES + [(600, h("C1 05")), (700, h("E0 00 50"))],
    24: [(0, h("90 3C 40")), (200, h("FA")), (400, h("90 40 40")),
         (600, h("80 40 40")), (800, h("FC")), (1000, h("90 43 40"))],
    26: [(0, h("C1 05")), (100, h("C2 07")), (200, h("C1 06"))],
    28: [(0, h("F2 10 20")), (100, h("F3 05")), (200, h("F6")),
         (300, h("90 3C 40"))],
    30: [(0, h("90 3C 40")), (100, h("FE")), (200, h("F0 01 02 F7")),
         (300, h("90 3E 40"))],    # a USB MIDI interface drops data
                                   # bytes with no status after EXCLUSIVE
}
# FULL TEST (MPUTEST F)
STIM[31] = STIM[16]                                     # $30
STIM[32] = NOTES                                        # $32
STIM[33] = NOTES                                        # $89, $8A
STIM[34] = [(0, h("90 3C 40")), (100, h("80 3C 40"))]   # $8C
STIM[35] = STIM[24]                                     # $90
STIM[37] = STIM[19]                                     # $96
STIM[38] = STIM[26]                                     # $B9
STIM[40] = NOTES                                        # $E4, $E6
STIM[42] = NOTES                                        # $03
STIM[43] = NOTES                                        # tempo 50
STIM[44] = NOTES                                        # timebase 192
STIM[45] = NOTES                                        # $2A
# T46: 40 short notes, 20 ms apart, while the host does not read
STIM[46] = [(i * 20, bytes([0x90, 0x30 + i, 0x40, 0x80, 0x30 + i, 0x40]))
            for i in range(40)]
# T47: 40 notes held (more than HardMPU's 32-note table), then ALL NOTES OFF
STIM[47] = [(i * 10, bytes([0x90, 0x30 + i, 0x40])) for i in range(40)] + \
           [(600, h("B0 7B 00"))]
STIM[12] = STIM[11]
STIM[14] = STIM[13]
STIM[15] = STIM[13]
STIM[18] = STIM[17]
STIM[21] = STIM[19]
STIM[23] = STIM[22]
STIM[25] = STIM[24]
STIM[27] = STIM[26]


def loopback():
    fd = os.open(DEV, os.O_RDWR | os.O_NONBLOCK)
    t = time.monotonic()
    while time.monotonic() - t < 0.3:   # drop anything already waiting
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            os.read(fd, 256)
    pattern = h("90 3C 40 80 3C 40 F0 7D 01 63 F7")
    os.write(fd, pattern)
    got = b""
    t = time.monotonic()
    while time.monotonic() - t < 1.0 and len(got) < len(pattern):
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:   # MIDI clocks and active sensing don't count
            got += bytes(b for b in os.read(fd, 256) if b not in (0xF8, 0xFE))
    print("sent", pattern.hex(" ").upper())
    print("got ", got.hex(" ").upper() or "(nothing)")
    print("OK" if got == pattern else "NG")


def drain(fd, sec):
    got = b""
    t = time.monotonic()
    while time.monotonic() - t < sec:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            got += os.read(fd, 4096)
    return got


def sysex_scan(data):
    """EXCLUSIVEs in a byte stream: list of (payload without F8, F8 count
    inside, broken). An EXCLUSIVE cut by another status byte is broken."""
    out = []
    cur = None
    f8 = 0
    for b in data:
        if cur is not None:
            if b == 0xF8:
                f8 += 1
            elif b >= 0xF8:
                pass
            elif b == 0xF7:
                out.append((bytes(cur), f8, False))
                cur = None
            elif b & 0x80:
                out.append((bytes(cur), f8, True))
                cur = [b] if b == 0xF0 else None
                f8 = 0
            else:
                cur.append(b)
        elif b == 0xF0:
            cur = [b]
            f8 = 0
    if cur is not None:
        out.append((bytes(cur), f8, True))
    return out


PLACES = ["none", "after F0", "after 7D", "after 02", "after nn", "before F7"]


def sysexf8():
    fd = os.open(DEV, os.O_RDWR | os.O_NONBLOCK)
    drain(fd, 0.3)
    sent = {}
    for i in range(240):
        msg = [0xF0, 0x7D, 0x02, i & 0x7F, i >> 7, 0xF7]
        place = i % 6
        if place:
            msg.insert(place, 0xF8)
        sent[bytes([0xF0, 0x7D, 0x02, i & 0x7F, i >> 7])] = place
        os.write(fd, bytes(msg))
        time.sleep(0.015)
    got = drain(fd, 1.0)
    found = {}
    broken = 0
    for payload, f8, bad in sysex_scan(got):
        if bad:
            broken += 1
        elif payload in sent:
            found[payload] = f8
    print("sent 240 EXCLUSIVEs, got back %d bytes, %d broken" % (len(got), broken))
    print("%-10s %5s %6s %10s %8s" % ("F8 place", "sent", "whole", "F8 inside", "lost"))
    for place in range(6):
        keys = [k for k, v in sent.items() if v == place]
        whole = [k for k in keys if k in found]
        inside = [k for k in whole if found[k]]
        print("%-10s %5d %6d %10d %8d" % (PLACES[place], len(keys), len(whole),
                                          len(inside), len(keys) - len(whole)))
    os.close(fd)


def main():
    if LOOPBACK:
        return loopback()
    if SYSEXF8:
        return sysexf8()
    fd = os.open(DEV, os.O_RDWR | os.O_NONBLOCK)
    log = open(LOG, "w")
    t0 = time.monotonic()
    pending = []        # (time, bytes)
    line = []           # bytes from MPU MIDI OUT, not yet written
    line_t = None
    f8 = 0              # MIDI clocks, counted instead of listed
    sysex = None

    def now_ms():
        return (time.monotonic() - t0) * 1000

    def flush():
        nonlocal line, line_t, f8
        if line or f8:
            s = " ".join("%02X" % b for b in line)
            if f8:
                s += "  (F8 x%d)" % f8
            log.write("%9.1f out %s\n" % (line_t if line_t is not None else now_ms(), s))
            log.flush()
        line, line_t, f8 = [], None, 0

    def stop(signum, frame):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGHUP, stop)

    rx = tx = nonf8 = markers = 0
    cur_test = None
    t48raw = bytearray()        # every byte while test 48 runs, F8 too

    def report48():
        sent = {bytes([0xF0, 0x7D, 0x02, i & 0x7F, i >> 7]) for i in range(200)}
        whole = inside = broken = 0
        seen = set()
        for payload, f8, bad in sysex_scan(t48raw):
            if bad:
                broken += 1
            elif payload in sent:
                seen.add(payload)
                whole += 1
                inside += 1 if f8 else 0
        lost = sorted(p[3] | p[4] << 7 for p in sent - seen)
        msg = ("--- test 48: of 200 EXCLUSIVEs, %d whole (%d with F8 inside), "
               "%d broken, %d lost%s" % (whole, inside, broken, len(lost),
               (": " + " ".join(map(str, lost))) if lost else ""))
        print("\n" + msg)
        log.write("%9.1f %s\n" % (now_ms(), msg))
        log.flush()
    last_status = 0
    print("listening on", DEV, "log", LOG)
    log.write("start %s\n" % time.strftime("%Y-%m-%d %H:%M:%S"))
    log.flush()
    try:
        while True:
            t = now_ms()
            if t - last_status >= 2000:
                last_status = t
                sys.stderr.write("\r%7.1f s  from MPU %d bytes (%d not F8), markers %d, to MPU %d bytes "
                                 % (t / 1000, rx, nonf8, markers, tx))
                sys.stderr.flush()
            # send due MIDI IN data
            due = [p for p in pending if p[0] <= t]
            for p in due:
                pending.remove(p)
                os.write(fd, p[1])
                tx += len(p[1])
                flush()
                log.write("%9.1f in  %s\n" % (t, p[1].hex(" ").upper()))
                log.flush()
            timeout = 0.05
            if pending:
                timeout = max(0, min(timeout, (min(p[0] for p in pending) - t) / 1000))
            r, _, _ = select.select([fd], [], [], timeout)
            if not r:
                if (line or f8) and now_ms() - line_t > 30:
                    flush()
                continue
            # F8 comes every 25 ms or so and never leaves a 30 ms gap, so
            # also write the line out once it is 500 ms old
            if line_t is not None and now_ms() - line_t > 500 and sysex is None:
                flush()
            data = os.read(fd, 256)
            rx += len(data)
            nonf8 += sum(1 for b in data if b != 0xF8)
            for b in data:
                if cur_test == 48:
                    t48raw.append(b)
                if b == 0xF8:
                    f8 += 1
                    if line_t is None:
                        line_t = now_ms()
                    continue
                if sysex is not None and 0x80 <= b < 0xF8 and b != 0xF7:
                    # a status byte ends an unfinished EXCLUSIVE (also a
                    # stray F0 at power on), so the next marker is not lost
                    if line_t is None:
                        line_t = now_ms()
                    line.extend(sysex)
                    sysex = None
                if sysex is not None:
                    sysex.append(b)
                    if b == 0xF7:
                        if len(sysex) == 5 and sysex[1:3] == [0x7D, 0x01]:
                            n = sysex[3]
                            markers += 1
                            if cur_test == 48:
                                report48()
                            cur_test = n
                            flush()
                            msg = "--- test %d (marker) ---" % n
                            print("\n" + msg)
                            log.write("%9.1f %s\n" % (now_ms(), msg))
                            base = now_ms() + START_MS
                            for ms, data in STIM.get(n, []):
                                pending.append((base + ms, data))
                        else:
                            if line_t is None:
                                line_t = now_ms()
                            line.extend(sysex)
                        sysex = None
                    continue
                if b == 0xF0:
                    sysex = [b]
                    continue
                if line_t is None:
                    line_t = now_ms()
                line.append(b)
    except KeyboardInterrupt:
        pass
    flush()
    if cur_test == 48:
        report48()
    log.write("end, from MPU %d bytes, to MPU %d bytes\n" % (rx, tx))
    log.close()
    print("\nfrom MPU %d bytes, to MPU %d bytes, log %s" % (rx, tx, LOG))
    os.close(fd)


if __name__ == "__main__":
    main()
