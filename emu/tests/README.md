# Unit tests for the firmware's C code

Each `test_*.c` here is a small program that `#include`s one of the
firmware's sources, so it reaches that file's `static` functions and state,
and is linked with the rest of the firmware as EmuMD builds it for this
computer (`build/mdfw`). There is no Hatari and no TOS image in it: the whole
set builds and runs in a few seconds.

```bash
emu/tests/run.py                 # build the firmware for this computer, run all
emu/tests/run.py gemdrive http   # only the tests whose name has these
emu/tests/run.py --no-build      # with build/mdfw as it is
```

The exit code is the number of tests that failed or did not build.
`tools/dev/check.sh` runs these with the CLI's tests and the ST test programs.

| Test | What it holds in place |
| --- | --- |
| `test_gemdrive.c` | GEMDRIVE's handlers, driven with the payload the ST sends and read back where the ST reads the answer: open modes, GEMDOS error codes, names too long, `..`, searches and their attribute mask, seeks, read chunks, what a process leaves open |
| `test_api.c` | The HTTP API, a whole request at a time, against `docs/api.md`: status codes, error codes and headers of the file, folder, rom4 and status endpoints, uploads in pieces and cut short, ranges, answers larger than the send buffer, no card, the debug-log stream and its keepalive, idle connections |
| `test_http.c` | How a request is read: percent-encoding, query strings, JSON bodies, and the rules that keep a path inside the GEMDRIVE folder and its names 8.3 |
| `test_chandler.c` | Commands from the ST: frames, the checksum, one command at a time, and a command sent again answered without running twice |
| `test_emul.c` | The menu's check of a typed address; the Runner's memory snapshot and busy state; the reset of the ST on the way out to the Booster |
| `test_runner.c` | The Runner's memory report: the bank sizes of a 512 KB and a 2 MB ST |
| `test_settings.c` | Settings: defaults, what is saved and read back, a stored key with no terminator, and the refusals that keep a save from erasing flash that is not its own |
| `test_aconfig.c` | Finding the app's settings sector, and not following one outside the settings area |
| `test_debugcap.c` | The debug ring and its readers: order, each reader's own place, and what a reader left behind loses |
| `test_sdcard.c` | When the microSD card counts as gone, and how it comes back. Device-only code, so the SD driver is faked (`diskio.h`) |

## What they cannot see

- **The ST side.** The loader, the GEMDOS hooks, the Runner and the accessory
  are m68k code: `LOADTEST.TOS`, `GDTEST.TOS` and `IOSTRESS.TOS` test them, in
  EmuMD (`tools/dev/check.sh`, `tools/dev/emu_check.py`).
- **Timing, the bus, USB, the radio.** Those are checked on the device.
- **The Runner's endpoints with a Runner behind them.** `test_api.c` gives
  the server whole requests, but nothing answers as the ST: it checks what
  the Runner's endpoints say with no Runner started, and no more.
  `emu_check.py` drives the Runner through the real server.
  (`cli/test_sidecart.py` tests the CLI against a fake server, not the
  firmware.)
- **The network.** `test_api.c` stands in for lwIP at the server's own calls
  (`tcp_write` and five more): the bytes are the server's, the TCP is not.
- **FatFs itself.** The card here is EmuMD's stand-in, a folder: it keeps no
  lock table and no FAT dates, and lets a read-only file be deleted, so the
  answers that depend on those (a file open twice, Fdatime, deleting a
  read-only file) are the device's to show.

## Writing one

```c
/* What the test is about.
 * UNITS: rp/src/thing.c
 */
#include "thing.c"

#include "unit.h"

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  CHECK_INT(thing_answer("x"), -34);
  return UNIT_RESULT();
}
```

- `UNITS:` names the sources the test includes. Their objects are left out of
  its link; everything else in the firmware is linked as it is.
- `unit_power_on()` gives the test blank flash, cleared RAM and an empty
  folder as the microSD card (`build/tests/<test>.card`, made new for each
  run). `unit_card_dir()` and `unit_card_file()` put things on it.
- The firmware's `main()` does not run. Call what the test needs
  (`gemdrive_init()`, `chandler_init()`, ...).
- To stand in for something the source calls, `#define` its name to a
  function of the test's before the `#include` (`test_api.c` does it for
  lwIP, `test_sdcard.c` for the watchdog).
- `CHECK`, `CHECK_INT` and `CHECK_STR` report the line and both values and go
  on, so one run shows every failure.
- Test what the ST or a client can observe (an answer, a file, a count)
  before reaching for a `static`: those tests survive a rewrite.
- A fix comes with the check that fails without it.

## Seeing a test fail

A check that has never failed proves little. `--override DIR` uses the sources
in `DIR` in place of the tree's, so a test can be run against an older
version, or one broken on purpose. With the SD card's code as it was before a
pulled card was noticed at once, `test_sdcard.c` fails 5 of its 51 checks:

```bash
mkdir /tmp/old && git show 2e0e9a0:rp/src/sdcard.c > /tmp/old/sdcard.c
emu/tests/run.py --no-build --override /tmp/old sdcard
```

An older version only compiles while the statics the test names still have
the same shape; a copy of today's file with one rule broken always does.

## How it is built

`run.py` loads EmuMD's `mdfw` (`emu/emumd/tools/mdfw`) for the compiler flags
it gives the firmware, and links the objects `tools/dev/mdfw.sh build` leaves
in `build/mdfw`. It uses `mdfw`'s internal functions (`compile_flags`,
`object_for`, `lwip_source`, `slirp_flags`), so it goes with the EmuMD the
submodule pins: after moving the pin, run it. It needs what the EmuMD build
needs (a C compiler, libslirp), and nothing else. Do not run it while
`emu_check.py` is building: both write `build/mdfw`.
