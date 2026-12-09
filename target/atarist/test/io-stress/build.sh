#!/usr/bin/env bash
# — IOSTRESS.TOS build wrapper.
#
# Mirrors target/atarist/build.sh's pattern: invoke `make` inside
# stcmd's docker so vasm/vlink come from the same image the main
# cartridge uses. Output: dist/IOSTRESS.TOS.
#
# Usage:
#   ./build.sh             # builds dist/IOSTRESS.TOS

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$script_dir"

# STCMD_NO_TTY=1 keeps docker working when invoked from non-TTY
# contexts (CI, sub-shells). Without it stcmd's `-it` flag aborts
# with "the input device is not a TTY".
STCMD_NO_TTY=1 ST_WORKING_FOLDER="$script_dir" stcmd make release
make_status=$?
if [ "$make_status" -ne 0 ]; then
    echo "ERROR: m68k make failed (status $make_status)"
    exit "$make_status"
fi

echo
echo "Built: $script_dir/dist/IOSTRESS.TOS"
echo
echo "Try it:"
echo "  tools/dev/emu_check.py --run $script_dir/dist/IOSTRESS.TOS"
echo "  python3 cli/sidecart.py gemdrive put $script_dir/dist/IOSTRESS.TOS"
echo "  python3 cli/sidecart.py runner run IOSTRESS.TOS   # exit code = bad passes"
