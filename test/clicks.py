#!/usr/bin/env python3
"""clicks.py - measure the tempo of MPUTEST M.

MPUTEST M plays 64 wood block clicks on channel 10 at tempo 120, so the
first to the last click should take 31.5 s (63 beats x 0.5 s).

    python3 clicks.py midi [/dev/snd/midiCxDy]   time NOTE ONs on MIDI IN
    python3 clicks.py wav FILE.wav                find clicks in a recording

midi: connect the MPU's MIDI OUT (or the sound module's MIDI THRU) to this
PC's MIDI IN, run this, then MPUTEST M. Stop with Ctrl-C after the last
click. Times come from this PC's clock, as the bytes arrive.

wav: the loudest channel of the file is used (or -c N). A click is where
the 1 ms peak level rises past a tenth of the loudest one, at least 0.3 s
after the last click.
"""
import os, select, signal, sys, time

BEATS_EXPECTED = 64
SPAN_EXPECTED = 31.5


def longest_run(times, lo=0.4, hi=0.6):
    """The longest run of clicks spaced lo..hi s apart (MPUTEST M's beats),
    so other sounds in a long recording are left out."""
    best = (0, 0)
    start = 0
    for i in range(1, len(times) + 1):
        if i == len(times) or not lo <= times[i] - times[i - 1] <= hi:
            if i - start > best[1] - best[0]:
                best = (start, i)
            start = i
    return times[best[0]:best[1]]


def report(times, unit="s"):
    run = longest_run(times)
    if len(run) != len(times):
        print("%d sounds, the longest run 0.4-0.6 s apart is %d clicks from %.3f s"
              % (len(times), len(run), run[0] if run else 0))
    times = run
    n = len(times)
    print("%d clicks" % n)
    if n < 2:
        return
    span = times[-1] - times[0]
    iv = [b - a for a, b in zip(times, times[1:])]
    mean = span / (n - 1)
    print("first to last  %.4f s   (%.4f s at the right tempo for %d clicks)"
          % (span, (n - 1) * 0.5, n))
    print("beat           %.5f s   min %.5f  max %.5f" % (mean, min(iv), max(iv)))
    print("tempo          %.3f   (120 expected, %+.2f %%)"
          % (60 / mean, (60 / mean / 120 - 1) * 100))


def midi(dev):
    fd = os.open(dev, os.O_RDONLY | os.O_NONBLOCK)

    def stop(signum, frame):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGHUP, stop)
    times = []
    status = 0
    data = []
    total = 0
    other = bytearray()     # bytes that are not F8, for a look afterwards
    print("waiting for NOTE ONs on", dev, "(Ctrl-C to stop)")
    try:
        while True:
            r, _, _ = select.select([fd], [], [], 0.5)
            if not r:
                continue
            t = time.monotonic()
            got = os.read(fd, 256)
            total += len(got)
            other += bytes(b for b in got if b != 0xF8)
            for b in got:
                if b >= 0xF8:
                    continue
                if b & 0x80:
                    status = b
                    data = []
                    continue
                data.append(b)
                if status & 0xF0 == 0x90 and len(data) == 2:
                    if data[1]:
                        times.append(t)
                        sys.stderr.write("\r%d clicks " % len(times))
                    data = []
                elif status & 0xF0 in (0x80, 0xA0, 0xB0, 0xE0) and len(data) == 2:
                    data = []
                elif status & 0xF0 in (0xC0, 0xD0):
                    data = []
    except KeyboardInterrupt:
        pass
    print()
    print("%d bytes came in, %d of them not F8; first ones: %s"
          % (total, len(other), other[:48].hex(" ").upper()))
    report(times)


def wav(path):
    import numpy as np
    from scipy.io import wavfile
    rate, d = wavfile.read(path, mmap=True)
    if d.ndim == 1:
        d = d[:, None]
    ch = CHANNEL if CHANNEL is not None else int(np.argmax(np.abs(d).max(axis=0)))
    x = np.abs(d[:, ch].astype(np.float64))
    # envelope: 1 ms peak; a click is a rising edge past the threshold
    w = max(1, rate // 1000)
    env = x[: len(x) // w * w].reshape(-1, w).max(axis=1)
    thr = env.max() / 10
    times = []
    prev = False
    for i, v in enumerate(env):
        up = v >= thr
        if up and not prev and (not times or i * w / rate - times[-1] >= 0.3):
            seg = x[i * w:(i + 1) * w]
            j = int(np.argmax(seg >= thr))
            times.append((i * w + j) / rate)
        prev = up
    print("%s: %d Hz, channel %d of %d used" % (path, rate, ch, d.shape[1]))
    report(times)


CHANNEL = None
if "-c" in sys.argv:
    k = sys.argv.index("-c")
    CHANNEL = int(sys.argv[k + 1])
    del sys.argv[k:k + 2]

if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "midi":
        midi(sys.argv[2] if len(sys.argv) > 2 else "/dev/snd/midiC4D0")
    elif len(sys.argv) >= 3 and sys.argv[1] == "wav":
        wav(sys.argv[2])
    else:
        print(__doc__)
