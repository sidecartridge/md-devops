#!/bin/bash

# Fail fast. Without this a failed step was stepped over and the RP build went
# on to embed the committed target_firmware.h, which no longer matches these
# sources. `-u` is deliberately not set; the argument checks test unset
# positional arguments.
set -Eeo pipefail
trap 'echo "ERROR: ${BASH_SOURCE[0]}: failed at line ${LINENO}" >&2' ERR

# Ensure an argument is provided
if [ -z "$1" ]; then
    echo "Usage: $0 <working_folder> all|release"
    exit 1
fi

if [ -z "$2" ]; then
    echo "Usage: $0 <working_folder> all|release"
    exit 1
fi

working_folder=$1
build_type=$2
target_firmware="target_firmware.h"

# ST_WORKING_FOLDER=$working_folder/configurator stcmd make $build_type
# STCMD_NO_TTY=1 keeps docker working when invoked from non-TTY contexts
# (CI, sub-shells, build wrappers). Without it stcmd's `-it` flag aborts
# with "the input device is not a TTY" and the build silently keeps
# whatever BOOT.BIN was previously generated.
# The cartridge header carries a GEMDOS date and time. The Makefile takes them
# from the clock, so two builds of one commit differed in those four bytes and
# in everything derived from them (target_firmware.h, the UF2, its MD5). With
# RELEASE_DATE set ("YYYY-MM-DD", optionally " HH:MM:SS", as rp/build.sh
# takes it) they come from it instead, passed on make's command line, which
# overrides the Makefile's own.
date_args=()
if [ -n "${RELEASE_DATE:-}" ]; then
    if ! stamp=$(python3 - "$RELEASE_DATE" <<'PY'
import sys, datetime
text = sys.argv[1].strip()
for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%Y-%m-%d", "%Y%m%d"):
    try:
        t = datetime.datetime.strptime(text, fmt)
        break
    except ValueError:
        pass
else:
    sys.exit("RELEASE_DATE %r is not YYYY-MM-DD [HH:MM:SS]" % text)
print((t.year - 1980) << 9 | t.month << 5 | t.day,
      t.hour << 11 | t.minute << 5 | t.second // 2)
PY
    ); then
        echo "ERROR: RELEASE_DATE=\"$RELEASE_DATE\" is not YYYY-MM-DD [HH:MM:SS]"
        exit 1
    fi
    read -r gemdos_date gemdos_time <<<"$stamp"
    date_args=("GEMDOS_DATE_FORMATTED=$gemdos_date" "GEMDOS_TIME_FORMATTED=$gemdos_time")
    echo "Cartridge date from RELEASE_DATE: $RELEASE_DATE"
fi

make_status=0
STCMD_NO_TTY=1 ST_WORKING_FOLDER=$working_folder stcmd make $build_type "${date_args[@]}" || make_status=$?
if [ "$make_status" -ne 0 ]; then
    echo "ERROR: m68k make failed (status $make_status)"
    exit $make_status
fi

# Cartridge code budget: header + code must fit in 10 KB
# (CHANDLER_CARTRIDGE_CODE_SIZE in rp/src/include/chandler.h, mirrored as
# CARTRIDGE_CODE_SIZE in target/atarist/src/main.s). Enforce here so the
# build fails fast instead of silently overlapping the shared block.
# stat directly on the host to avoid the stcmd banner contaminating stdout.
boot_bin="$working_folder/dist/BOOT.BIN"
cartridge_max=10240
if [ ! -f "$boot_bin" ]; then
    echo "ERROR: $boot_bin not produced by stcmd make"
    exit 4
fi
if [ "$(uname)" = "Darwin" ]; then
    boot_size=$(stat -f %z "$boot_bin")
else
    boot_size=$(stat -c %s "$boot_bin")
fi
if [ "$boot_size" -gt "$cartridge_max" ]; then
    echo "ERROR: cartridge code is $boot_size bytes; limit is $cartridge_max"
    echo "       (CHANDLER_CARTRIDGE_CODE_SIZE in chandler.h /"
    echo "        CARTRIDGE_CODE_SIZE in main.s)"
    exit 5
fi
echo "Cartridge code: $boot_size / $cartridge_max bytes"

#filename_tos="./dist/SIDECART.TOS"

# Copy the SIDECART.TOS file for testing purposes
#ST_WORKING_FOLDER=$working_folder stcmd cp ./configurator/dist/SIDECART.TOS $filename_tos

filename="./dist/FIRMWARE.IMG"

# Copy the BOOT.BIN file to a ROM size file for testing
STCMD_NO_TTY=1 ST_WORKING_FOLDER=$working_folder stcmd cp ./dist/BOOT.BIN $filename

# Determine the file size accordingly
if [ "$(uname)" = "Darwin" ]; then
    filesize=$(stat -f %z "$working_folder/${filename#./}")
else
    filesize=$(stat -c %s "$working_folder/${filename#./}")
fi

# Size for 64Kbytes in bytes
targetsize=$((64 * 1024))

# Check if the file is larger than 64Kbytes
if [ "$filesize" -gt "$targetsize" ]; then
    echo "The file is already larger than 64Kbytes."
    exit 2
fi

# Resize the file to 64Kbytes
if ! STCMD_NO_TTY=1 ST_WORKING_FOLDER=$working_folder stcmd truncate -s $targetsize $filename; then
    echo "Failed to resize the file."
    exit 3
fi

echo "File has been resized."

echo "Creating the firmware.h file."
# Remove any header left by an earlier run, so the check below proves that
# this run generated it. python3 first: stock macOS has no `python`.
rm -f "$target_firmware"
python_bin=$(command -v python3 || command -v python)
"$python_bin" firmware.py --input=dist/FIRMWARE.IMG --output=$target_firmware --array_name=target_firmware
if [ ! -s "$target_firmware" ]; then
    echo "ERROR: firmware.py did not produce $target_firmware"
    exit 6
fi

cp $target_firmware ../../rp/src/include/$target_firmware
echo "Copied $target_firmware to rp/src/include/$target_firmware"

rm $target_firmware
echo "Removed $target_firmware"

# The TSR-mode desk accessory, embedded so the RP can write it to the
# GEMDRIVE folder when [G] starts with the GEMDRIVE Runner on. Byte for byte: a TOS executable
# ends with a zero that the word-array conversion above would trim.
acc_header="devops_acc.h"
rm -f "$acc_header"
"$python_bin" firmware.py --input=dist/DEVOPS.ACC --output=$acc_header --array_name=devops_acc --byte_array
if [ ! -s "$acc_header" ]; then
    echo "ERROR: firmware.py did not produce $acc_header"
    exit 7
fi
cp $acc_header ../../rp/src/include/$acc_header
echo "Copied $acc_header to rp/src/include/$acc_header"
rm $acc_header
