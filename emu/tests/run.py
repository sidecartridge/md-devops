#!/usr/bin/env python3
"""Build and run the firmware's host unit tests (emu/tests/test_*.c).

Each test is a C program that #includes the firmware source it tests, so it
reaches that file's static functions, and is linked with the rest of the
firmware as EmuMD builds it for this computer (build/mdfw). No Hatari, no TOS
image: the whole set runs in a few seconds.

    emu/tests/run.py                 # build the firmware for the host, run all
    emu/tests/run.py gemdrive http   # only the tests whose name has these
    emu/tests/run.py --no-build      # the objects in build/mdfw as they are
    emu/tests/run.py --override DIR  # sources in DIR instead of the tree's,
                                     # to see a test fail on an older version

Exit code: the number of tests that failed (or did not build); 1 when no test
has the name given.
"""
import argparse
import importlib.machinery
import importlib.util
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
OUT = ROOT / "build" / "tests"


def load_mdfw():
    """EmuMD's mdfw, for the flags it compiles the firmware with."""
    path = str(ROOT / "emu" / "emumd" / "tools" / "mdfw")
    loader = importlib.machinery.SourceFileLoader("mdfw", path)
    spec = importlib.util.spec_from_loader("mdfw", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


def units_of(test):
    """The firmware sources a test includes: "UNITS: rp/src/a.c rp/src/b.c"
    in its first comment. Their objects are left out of its link."""
    match = re.search(r"UNITS:([^\n*]*)", test.read_text())
    return match.group(1).split() if match else []


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("names", nargs="*", help="only tests whose name has one of these")
    ap.add_argument("--no-build", action="store_true",
                    help="do not rebuild the firmware for the host first")
    ap.add_argument("--override", metavar="DIR",
                    help="a folder of firmware sources to use instead of the tree's")
    ap.add_argument("-v", "--verbose", action="store_true", help="show the commands")
    args = ap.parse_args()

    os.chdir(ROOT)
    if not args.no_build:
        # The same build emu_check.py runs: the tests link its objects, so
        # stale ones would test yesterday's firmware.
        if subprocess.run([str(ROOT / "tools" / "dev" / "mdfw.sh"), "build"]).returncode:
            sys.exit("the firmware does not build for the host")

    mdfw = load_mdfw()
    proj = mdfw.Project("mdfw.ini")
    libs = []
    if proj.wifi:
        proj.lwip_dir = mdfw.lwip_source(proj)
        libs = mdfw.slirp_flags()[1]
    flags = mdfw.compile_flags(proj) + mdfw.std_flags(proj, "x.c")
    flags += ["-I" + str(HERE)]
    if args.override:
        flags = ["-I" + os.path.abspath(args.override)] + flags
    cc = mdfw.compiler()
    objects = sorted(str(p) for p in (ROOT / "build" / "mdfw").rglob("*.o"))
    if not objects:
        sys.exit("build/mdfw has no objects: run without --no-build")

    OUT.mkdir(parents=True, exist_ok=True)
    tests = sorted(HERE.glob("test_*.c"))
    if args.names:
        tests = [t for t in tests if any(n in t.stem for n in args.names)]
    if not tests:
        sys.exit("no test has that name" if args.names else "no tests in " + str(HERE))
    failed = 0
    for test in tests:
        # The firmware's own main() always stays out: the test has one.
        skip = {mdfw.object_for(proj, proj.path(src))
                for src in units_of(test) + ["rp/src/main.c"]}
        skip = {os.path.abspath(s) for s in skip}
        exe = OUT / test.stem
        compile_cmd = cc + flags + ["-c", str(test), "-o", str(exe) + ".o"]
        link_cmd = (cc + ["-o", str(exe), str(exe) + ".o"]
                    + [o for o in objects if os.path.abspath(o) not in skip]
                    + libs + ["-lm", "-lpthread"])
        ok, detail = True, ""
        card = OUT / (test.stem + ".card")  # this test's microSD card, empty
        shutil.rmtree(card, ignore_errors=True)
        card.mkdir()
        for cmd in (compile_cmd, link_cmd, [str(exe), str(card)]):
            if args.verbose:
                print(shlex.join(cmd))
            run = subprocess.run(cmd, capture_output=True, text=True)
            detail = (run.stdout + run.stderr).strip()
            if run.returncode:
                ok = False
                break
        print(f"{'PASS' if ok else 'FAIL'}  {test.stem[5:]:<18} "
              f"{detail.splitlines()[-1] if detail and ok else ''}")
        if not ok:
            failed += 1
            print("\n".join("      " + line for line in detail.splitlines()[-25:]))
    print(f"\n{len(tests) - failed} of {len(tests)} tests pass")
    return failed


if __name__ == "__main__":
    sys.exit(main())
