#!/usr/bin/env python3
"""Judge what DBGBYTES.TOS sent: judge.py [--emulator] debug.txt [...]

For each series, in the older form ($FBFF00 + c) and the even one
($FBFC00 + 2 * c): how many bytes arrived of those sent, and whether they are
the sent ones, the sent ones without bit 0, or the sent ones with some missing.
Between the marks of the file test nothing may arrive.
Exit code: the number of series that did not arrive as expected. The older form
is expected to lose bit 0 with a Mega STE's cache on, and only there; in EmuMD
(--emulator), which passes the whole address, nowhere.
"""
import re
import sys
from collections import Counter

SENT = {"U": bytes(range(256)), "D": bytes(range(255, -1, -1)),
        "O": bytes(range(1, 256, 2)), "R": b"A" * 16}
SENT.update({k.lower(): v for k, v in SENT.items()})
NAMES = {"0": "8 MHz, cache off", "2": "16 MHz, cache off", "3": "16 MHz, cache on",
         "x": "as the machine is"}


def is_part_of(got: bytes, whole: bytes) -> bool:
    left = iter(whole)
    return all(b in left for b in got)


def verdict(got: bytes, sent: bytes) -> str:
    even = bytes(b & 0xFE for b in sent)
    if got == sent:
        return "as sent"
    if got == even:
        return "bit 0 lost, nothing missing"
    if is_part_of(got, even):
        return "bit 0 lost, and bytes missing"
    if is_part_of(got, sent):
        return "bytes missing"
    return "other: " + got[:24].hex(" ")


def main() -> int:
    paths = [a for a in sys.argv[1:] if a != "--emulator"]
    emulator = len(paths) < len(sys.argv) - 1
    data = b"".join(open(p, "rb").read() for p in paths)
    found = re.findall(rb"\[([023x])([UDORudor])<\](.*?)\[\1\2>\]", data, re.S)
    bad = 0
    for setting, series, got in found:
        sent = SENT[series.decode()]
        text = verdict(got, sent)
        lossy = setting == b"3" and series.isupper() and not emulator
        bad += text != ("bit 0 lost, nothing missing" if lossy else "as sent")
        print(f"{NAMES[setting.decode()]:18s} "
              f"{'older' if series.isupper() else 'even '}  {series.decode()}  "
              f"{len(got):3d} of {len(sent):3d}  {text}")
    files = re.findall(rb"\[Ff<\](.*?)\[Ff>\]", data, re.S)
    for got in files:
        bad += len(got) > 0
        print(f"file of look-alikes: {len(got)} stray bytes")
    # Every run sends each series once for each setting, three on a Mega STE,
    # and one file test.
    count = Counter((setting.decode(), series.decode()) for setting, series, _ in found)
    settings = "x" if ("x", "U") in count else "023"
    if not files or count != {(s, k): len(files) for s in settings for k in SENT}:
        print(f"{len(found)} series and {len(files)} file tests found: the capture is not complete")
        bad += 1
    return bad


if __name__ == "__main__":
    sys.exit(main())
