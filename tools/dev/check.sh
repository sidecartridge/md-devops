#!/usr/bin/env bash
#
# check.sh: everything that can be checked on this computer, with one exit
# code. Run it before a merge.
#
#   1. cli/test_sidecart.py    the host CLI's unit tests
#   2. emu/tests/run.py        the firmware's unit tests, built for this computer
#                              (and that building again rebuilds nothing)
#   3. tools/dev/emu_check.py  the ST's test programs in EmuMD: LOADTEST,
#                              GDTEST and CONTERM on an ST, an STE and a Mega
#                              STE under [U] and [G], and LOADTEST and GDTEST
#                              on TOS 1.00 and 1.02; the first three and
#                              SCRMODE on a Falcon, SCRMODE, NOFLAG and LOADTEST
#                              on one with a VGA monitor, the first two on a TT; the menu of a
#                              Falcon that starts in ST medium; [G] with TOS
#                              testing the memory on a Falcon, a Mega STE and
#                              a TT; the RAM of an
#                              ST with 512 KB and 2 MB;
#                              LOADTEST on a TT with TT RAM;
#                              IOSTRESS with a Runner command repeated beside it;
#                              every byte value on the debug channel (DBGBYTES);
#                              the menu bar of a Falcon's wide desktops, also
#                              after LEAVEMOD and after HELLODBG in steps
#                              (runner load, exec)
#
# 3 rebuilds the cartridge and the test programs first (stcmd, so Docker), and
# needs EmuMD's Hatari (tools/dev/build_hatari_fork.sh). It takes about an
# hour; 1 and 2 take about a minute. Like every build of the cartridge, it
# leaves rp/src/include/target_firmware.h with a new build time in it.
#
# Usage:  tools/dev/check.sh [--quick]      --quick: 1 and 2 only
#
# The exit code is the number of steps that failed. What it cannot check is
# the device's own: the bus, timing, USB, the radio, the SD card's hardware.

set -uo pipefail

DEV="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$DEV/../.." && pwd)"
cd "$ROOT"

quick=0
case "${1:-}" in
  --quick) quick=1 ;;
  "") ;;
  *) echo "usage: tools/dev/check.sh [--quick]" >&2; exit 64 ;;
esac

failed=()
step() {
  local name="$1"
  shift
  echo
  echo "== $name"
  if "$@"; then
    echo "-- ok: $name"
  else
    echo "-- FAILED: $name"
    failed+=("$name")
  fi
}

emu() { python3 "$DEV/emu_check.py" --no-build --run-timeout 300 "$@"; }

# DBGBYTES sends, and its judge reads what arrived from each machine's capture.
debug_bytes() {
  local out bad=0 judged=0 dir
  out="$(emu --machine all --run target/atarist/test/debug-bytes/dist/DBGBYTES.TOS@0 "$@")" || bad=1
  echo "$out"
  for dir in $(echo "$out" | awk '$1 == "PASS" && $3 ~ /logs\/emu\// { print $3 }'); do
    echo "$dir"
    python3 target/atarist/test/debug-bytes/judge.py --emulator "$dir/debug.txt" || bad=1
    judged=$((judged + 1))
  done
  [ "$judged" -eq 3 ] || { echo "$judged of 3 machines judged"; bad=1; }
  return "$bad"
}

step "CLI unit tests" python3 -m unittest -q cli/test_sidecart.py

if [ "$quick" -eq 0 ]; then
  # First, so the firmware the next steps build carries this cartridge.
  step "cartridge" bash -c 'cd target/atarist && ./build.sh "$(pwd)" release'
  for t in hello-debug gemdos-io gemdos-more loader io-stress conterm hold-open debug-bytes mste-speed screen-modes no-flag; do
    step "test program: $t" "target/atarist/test/$t/build.sh"
  done
fi

step "firmware unit tests" python3 emu/tests/run.py
# Machines started together share the plugin: a start that relinks it takes it
# away from the others.
step "no rebuild without a change" bash -c \
  'old=$(ls -i build/devops.mdfw) && tools/dev/mdfw.sh build && [ "$old" = "$(ls -i build/devops.mdfw)" ]'

if [ "$quick" -eq 0 ]; then
  G=target/atarist/test/gemdos-io/dist/GDTEST.TOS
  L=target/atarist/test/loader/dist/LOADTEST.TOS
  I=target/atarist/test/io-stress/dist/IOSTRESS.TOS
  C=target/atarist/test/conterm/dist/CONTERM.TOS
  S=target/atarist/test/screen-modes/dist/SCRMODE.TOS
  V=target/atarist/test/screen-modes/dist/LEAVEMOD.TOS
  H=target/atarist/test/hello-debug/dist/HELLODBG.TOS
  N=target/atarist/test/no-flag/dist/NOFLAG.TOS
  # Each program more than once: some faults need a second or third launch.
  step "ST, STE, Mega STE under [U]" \
    emu --machine all --run "$L@0" --run "$G@0" --run "$G@0" --run "$G@0" --run "$C@0" --reset warm
  step "ST, STE, Mega STE under [G]" \
    emu --machine all --mode g --run "$L@0" --run "$G@0" --run "$C@0"
  step "debug bytes under [U]" debug_bytes
  step "debug bytes under [G]" debug_bytes --mode g
  step "TOS 1.00" emu --machine st100 --run "$L@0" --run "$L@0" --run "$G@0"
  step "TOS 1.02" emu --machine st102 --run "$L@0" --run "$L@0" --run "$G@0"
  step "ST with 512 KB" emu --machine st512
  step "ST with 2 MB" emu --machine st2m
  step "Falcon under [U]" \
    emu --machine falcon --run "$L@0" --run "$G@0" --run "$G@0" --run "$C@0" --run "$S@0" --reset warm
  EMU_CHECK_HATARI_ARGS="--monitor vga --mmu on" step "Falcon on a VGA monitor" \
    emu --machine falcon --run "$S@0" --run "$N@0" --run "$L@0"
  step "Falcon with 14 MB" emu --machine falcon14
  step "Falcon that starts in ST medium" emu --machine falconmed
  # TOS 2, 3 and 4 test the memory after the cartridge has started [G]; Hatari
  # skips that unless asked.
  step "Falcon under [G], TOS testing the memory" \
    emu --machine falcon --mode g --memory-test --run "$L@0" --run "$G@0" --run "$C@0" --run "$S@0" --reset warm
  # The accessory puts the menu bar back after a program: here on a desktop 640
  # wide, below (14 MB) on the widest, in true colour, after a program that ends
  # in another mode, and with the 16 KB under the screen, where a program that
  # is loaded first leaves no memory for it.
  step "Falcon under [G], a desktop 640 wide" \
    emu --machine falcon --mode g --desktop 2A --run "$L@0" --exec "$H"
  step "Falcon under [G], the memory test ended by a key" \
    emu --machine falcon --mode g --memory-test key --run "$L@0"
  # A boot sector runs between the cartridge and the test.
  step "Falcon under [G], a boot sector before the memory test" \
    emu --machine falcon --mode g --memory-test floppy --run "$L@0"
  step "Falcon under [G], no GEMDRIVE Runner, TOS testing the memory" \
    emu --machine falcon --mode g --menu-keys n --memory-test
  step "Falcon with 14 MB under [G], TOS testing the memory" \
    emu --machine falcon14 --mode g --desktop 6C --memory-test --run "$L@0" --run "$V@0"
  EMU_CHECK_HATARI_ARGS="--monitor vga" step "Falcon on a VGA monitor under [G], TOS testing the memory" \
    emu --machine falcon --mode g --memory-test --run "$L@0" --run "$S@0"
  step "Mega STE under [G], TOS testing the memory" \
    emu --machine megaste --mode g --memory-test --run "$L@0"
  # [R] with 2: as before the choice was there, and TOS refuses to change the
  # mode (SCRMODE's 50).
  step "Falcon with the 16 KB under the screen" \
    emu --machine falcon --mode g --menu-keys r2. --run "$S@50" --run "$L@0" --run "$G@0"
  step "TT under [U]" emu --machine tt --run "$L@0" --run "$G@0"
  step "Falcon with the 16 KB under the screen, TOS testing the memory" \
    emu --machine falcon --mode g --menu-keys r2. --memory-test --desktop 12A \
      --run "$L@0" --run "$V@0" --exec "$H"
  step "TT under [G]" emu --machine tt --mode g --run "$L@0"
  step "TT under [G], TOS testing the memory" \
    emu --machine tt --mode g --memory-test --run "$L@0" --run "$G@0"
  step "TT with TT RAM" emu --machine ttram --run "$L@0"
  step "TT with TT RAM under [G], TOS testing the memory" \
    emu --machine ttram --mode g --memory-test --run "$L@0"
  step "IOSTRESS beside a Runner command" \
    emu --machine all --run "$I@0" --during "runner adv meminfo" \
        --run-timeout 500 --timeout 1000
fi

echo
if [ "${#failed[@]}" -eq 0 ]; then
  echo "check.sh: all passed"
else
  echo "check.sh: ${#failed[@]} failed:"
  printf '  %s\n' "${failed[@]}"
fi
exit "${#failed[@]}"
