# The firmware in Hatari (EmuMD)

[EmuMD](https://github.com/neilrackett/emumd) builds this firmware's own C code for this computer as
a `.mdfw` and runs it in its fork of Hatari, with a Multi-device on the cartridge port: the ST boots
the DevOps cartridge, the firmware's `main()` runs beside it, a folder stands in for the microSD
card, and the firmware's Wi-Fi goes through this computer's network, so the HTTP API and
`cli/sidecart.py` work against it. It is the fast bench for GEMDRIVE, the Runner, the setup menu,
the HTTP API and the ST side, on an ST, an STE and a Mega STE.

It times nothing (the emulated Multi-device is infinitely fast) and has no PIO, DMA, USB or radio,
so the bus, timing, USB CDC, the radio and sign-off stay on the device, with the tools in
`tools/dev/`.

It also skips what TOS 2, 3 and 4 do on a cold start after the cartridge has run: test the memory.
`emu_check.py --memory-test` lets them.

## Set-up

macOS: `brew install cmake sdl2 libpng libslirp pkg-config`. Linux and WSL2: see EmuMD's README.

```sh
git submodule update --init emu/emumd
tools/dev/build_hatari_fork.sh                    # EmuMD's Hatari, once (about 3 minutes)
mkdir -p emu/tos emu/sd
ln -s "/path/to/tos104uk.img" emu/tos/tos104uk.img                          # ST
ln -s "/path/to/TOS v1.62 (1990)(Atari Corp)(STE)(UK)[a].img" emu/tos/tos162uk.img      # STE
ln -s "/path/to/TOS v2.06 (1991)(Atari Corp)(Mega-STE)(UK)[b].img" emu/tos/tos206uk.img # Mega STE
ln -s "/path/to/TOS v4.04 (19xx)(Atari Corp)(Falcon).img" emu/tos/tos404.img # Falcon, --machine falcon
ln -s "/path/to/TOS v3.06 (1991)(Atari Corp)(UK)(TT).img" emu/tos/tos306uk.img # TT, --machine tt
```

`emu/tos/` and `emu/sd/` (the emulated card) are not committed. `build_hatari_fork.sh` builds the
fork that `emu/emumd` pins into `tools/dev/builds/emumd-cache/`, not `~/.cache/emumd`, which other
projects on this computer share at other EmuMD versions; run it again after moving the pin.

## Build and run

```sh
tools/dev/mdfw.sh build                           # build/devops.mdfw
tools/dev/mdfw.sh run --no-user-config            # a window, an ST with TOS 1.04
tools/dev/mdfw.sh run --headless --no-user-config --frames 600 --screenshot menu.png
```

After changing `target/atarist/`, rebuild it first (`cd target/atarist && ./build.sh "$(pwd)"
release`): the plugin takes the cartridge image from `rp/src/include/target_firmware.h`.

`mdfw.ini` builds `rp/src` as `rp/src/CMakeLists.txt` does, with lwIP from `pico-sdk/lib/lwip` and
the firmware's `lwipopts.h`. Pointer truncation fails the build: addresses are 64 bits here, so what
derives from the cartridge window or the flash is kept in `uintptr_t` in the firmware.

## The check

```sh
tools/dev/emu_check.py                                    # ST, STE and Mega STE, about 40 s
tools/dev/emu_check.py --machine ste --run target/atarist/test/gemdos-io/dist/GDTEST.TOS
tools/dev/emu_check.py --mode g --run GDTEST.TOS          # [G]: GEM, DEVOPS.ACC, the Runner from it
tools/dev/emu_check.py --mode g --menu-keys n             # [N] then [G]: the GEMDRIVE Runner off
tools/dev/emu_check.py --mode g --auto PROG.TOS           # a program in GEMDRIVE's C:\AUTO
tools/dev/emu_check.py --run QUESTION.TOS@42 --reset cold # expect exit 42, then a cold reset
```

For each machine it makes a card and a flash in `tools/dev/logs/emu/<time>-<machine>/`, turns
Wi-Fi on in the Booster's settings, boots, and checks that GEMDRIVE's folder is ready, the HTTP API
answers, the countdown starts the Runner (or `[G]` installs GEMDRIVE and GEM loads `DEVOPS.ACC`,
the GEMDRIVE Runner's accessory), each `--run` program exits with 0 (or `PROG@N`'s N) through
`sidecart.py runner run`, `--auto` programs run from `C:\AUTO`, and `--reset` boots the firmware
again. It keeps
`run.log` (Hatari and the firmware's `DPRINTF`), `screen.png`, the debug channel in `debug.txt` and
the card in `sd/`. A PASS only says the milestones were reached: look at `screen.png` for what a
program showed.

`target/atarist/test/gemdos-io/` builds `GDTEST.TOS`, which checks GEMDOS reads and seeks on the
GEMDRIVE drive and leaves its report in `GDTEST.LOG` next to it on the card; its exit code is the
number of failed checks.

## By hand

The firmware's port 80 is reachable from this computer with `-O wifi_forward=tcp:8080:80`, but the
firmware only joins a network when the Booster's settings say so (`WIFI_MODE` 1), which a blank
flash does not. Make a flash once and turn it on with `tools/dev/md_settings.py`:

```sh
tools/dev/mdfw.sh run --headless --no-user-config --frames 300 -O flash=$PWD/seed.bin
python3 tools/dev/md_settings.py seed.bin --global -o wifi.bin WIFI_MODE=1
tools/dev/mdfw.sh run --no-user-config -V -O wifi_forward=tcp:8080:80 -O flash=$PWD/wifi.bin
SIDECART_HOST=127.0.0.1:8080 python3 cli/sidecart.py health
```

The device is 10.0.2.15 on EmuMD's network, and this computer is 10.0.2.2.

## What `emu/` adds

- `standins.c`: what the firmware needs from the files `mdfw.ini` leaves out, hardware only:
  `health.c` (the watchdog, fault handlers and stack guard), `usbcdc.c` (TinyUSB), the microSD
  card's remount logic (a folder is never pulled), and `commemul_getOverruns()` on EmuMD's ROM3 ring.
- `prefix.h`, `shim/`: names newlib gives the RP2040, the generated `build_id.h`, and
  `hardware/structs/watchdog.h` for `health.h`.
- `fw_sdcard_logic.c` (generated by `tools/dev/emu_sdcard_logic.py` on every build, not committed):
  the logic half of `rp/src/sdcard.c`, unchanged.
- `tests/`: unit tests for the firmware's C code, linked with this same host build and run with no
  Hatari (`emu/tests/run.py`, see `emu/tests/README.md`).

## Gotchas

- **Never give Hatari a GEMDOS drive** (`--harddrive`): it takes the first 1 KB of the cartridge.
- **Paths in `-O` must be absolute** (`flash=$PWD/...`): Hatari runs from another folder.
- **Hatari ignores SIGTERM.** Quit it through its command FIFO (`hatari-shortcut quit`, with
  `--confirm-quit false`) or kill its process group; a leftover keeps its forwarded port, and the
  next run's requests then reach the old firmware. `emu_check.py` refuses to start on a taken port.
- **`mdfw run --headless` stops after 500 frames** unless `--frames` says otherwise.
- **Without `--no-user-config`** Hatari reads your own `hatari.cfg`.
- **Stand-ins are for hardware only**: a stand-in for firmware logic hides the bugs the bench is for.
- **Health and USB numbers are zeros** here: the health report has no heap or stack figures, and
  no USB host is ever attached.
- **EmuMD's FatFs is a thin layer over this computer's files**: no file locks, no hidden bit.
- **Other sessions may run Hatari on this computer**: keep concurrent runs few.
