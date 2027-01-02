# Changelog

## v1.2.2 (unreleased): the Falcon

DevOps now works on an Atari Falcon. Tested on a Falcon with TOS 4.04, 4 MB and
a VGA monitor. The TT was tested in an emulator only.

### Falcon and TT

- **Commands arrive on a 68030.** It can lose the lowest bit of what is sent to
  the cartridge, and then DevOps did not answer at all. Found and measured by
  [@theimann](https://github.com/theimann) (#55).
- **The setup menu is readable.** It came out four times across the screen, in
  the wrong colours. After a change by Neil Rackett
  ([@neilrackett](https://github.com/neilrackett)) for the app template.
- **`[G]` survives a cold start on a Falcon.** Started soon after a reset, it
  could end in bombs.
- **A program started by another program no longer crashes a Falcon.**
- **A Falcon can change its screen mode with DevOps running.** This leaves some
  600 KB less for the largest program; `[R]` offers the other place, with more
  memory and no mode changes. See "Where the 16 KB go on a Falcon" in the README.
- **The desktop comes back whole after a program,** with its menu bar and, on a
  Falcon, its screen mode.
- **The RAM is reported right,** 14 MB on a Falcon included.
- **Programs that ask for TT RAM are loaded there.**

### Every machine

- **`[X]` always restarts the ST on the way to the Booster.** The ST could miss
  the reset and stay on a dead screen.
- **SPACE and ESC bring the menu back** after a refused answer and from the
  folder picker.
- **No crash at start-up on TOS 1.00 to 1.04** after a program left a bad address
  where later versions of TOS keep the cookie jar.

### Good to know

- A program's own debug text needs the new way of sending, `$FBFC00 + 2 * c`, on
  a 68030 too: see "Debug traces" in the README.
- Holding SELECT for 10 seconds resets the whole Multi-device, Wi-Fi settings
  included, and not only DevOps. It always did; the README now says so.

## v1.2.1 (2026-12-31)

Fixes for what users reported after v1.2.0.

- **An ST with 512 KB reports 512 KB.** The menu showed `(!)` beside Phystop,
  and `sidecart machine` and `runner meminfo` counted 640 KB. Reported by
  [@darrenbirks](https://github.com/darrenbirks) (#57). The same fault on an ST
  with 2 MB, which counted 2,176 KB, is fixed too.
- **Files up to 64 MB can be sent to the GEMDRIVE folder.** The limit was 4 MB
  for each file, too little for a game with large data files. Reported by
  [@theimann](https://github.com/theimann) (#56). What `runner adv load` puts
  in the ST's memory stays at 4 MB.
- **The ST keeps working while a file is sent.** During a long upload to the
  GEMDRIVE folder, a program's disk calls could fail, and after a reset of the
  ST the Runner did not come back until the upload ended.
- **Debug text arrives intact on a Mega STE with its cache on.** Letters came
  out changed (`A` as `@`). Found and measured by
  [@theimann](https://github.com/theimann) (#55). A program has to send in the
  new way, `$FBFC00 + 2 * c`, for this: see "Debug traces" in the README. The
  old way still works as before.
- **A program that leaves a Mega STE's cache on no longer stops the Runner.**
  Its end was never reported, and the Runner stayed busy until a reset.
- **A full card says so.** An upload that no longer fits ends with "The SD card
  is full" instead of a write error.

## v1.2.0 (2026-12-10) — the GEMDRIVE Runner

Run programs from the GEM desktop, feed data to a program while it runs,
and load programs that GEMDRIVE used to crash on.

Most of this release is the work of Neil Rackett
([@neilrackett](https://github.com/neilrackett), #20): the GEMDRIVE Runner and
its desk accessory, the rom4 area, the boot countdown that remembers your
choice, SELECT at power-on to the Booster, the Mega STE's cache handling, the
AUTO folder from GEMDRIVE, and the GEMDRIVE fixes for `Fseek`, odd-sized and
long reads, `Fdatime`, `Dgetpath` and the files a program leaves open. He also
wrote [EmuMD](https://github.com/neilrackett/emumd), the emulator DevOps is
now checked in before it reaches a device.

theimann ([@theimann](https://github.com/theimann)) found three GEMDRIVE bugs
while developing AGT and worked out the cause of each: `Fseek` (#19), the
last byte of odd-sized reads (#21) and reads over 4 KB that overran the
buffer (#22). p0b-UK ([@p0b-UK](https://github.com/p0b-UK)) confirmed all
three on a 4 MB STE with TOS 1.62.

Several of the GEMDRIVE fixes were first made in
[md-drives-emulator](https://github.com/sidecartridge/md-drives-emulator),
which shares its GEMDRIVE code with DevOps.

Thank you all.

### New

- **The GEMDRIVE Runner.** `[G]` now brings the Runner along: the Atari boots
  to the desktop as usual and a desk accessory, `DEVOPS.ACC`, takes
  `runner run`, `load`, `exec`, `unload` and `cd`, with the AUTO-folder
  drivers, the cookie jar and GEM loaded. On by default (`[N]` turns it
  off); the firmware writes and removes `DEVOPS.ACC` itself. Plain TOS
  programs only, and commands wait while a GEM dialog or menu is open.
  By Neil Rackett (#20).
- **The rom4 area:** 1 KB of the cartridge that the workstation writes over
  HTTP (`sidecart rom4 write`) and any Atari program reads while it runs.
  By Neil Rackett (#20).
- **Which Atari, and which TOS:** `sidecart machine` (`GET
  /api/v1/system/machine`) reports the machine, the TOS version and date,
  its country, PAL or NTSC, and the RAM.
- **The AUTO folder runs from GEMDRIVE** when it is `C:` and there is no
  other hard disk.
- **The boot countdown starts the mode you used last**, `[G]` or `[U]`, and
  says which.
- **Hold SELECT at power-on** to go straight to the Booster.

### Programs that GEMDRIVE could not load

- **Odd file sizes** crashed or started corrupted (the last byte of an
  odd-length read was wrong). Found and diagnosed by theimann (#21),
  confirmed by p0b-UK, fixed by Neil Rackett.
- **Odd-sized symbol tables** and **relocation tables over 64 KB** were
  relocated wrongly; both now load as with TOS.
- **Programs that do not fit, are damaged or find no memory** are refused
  (ENSMEM, EPLFMT) and give their memory back, instead of being loaded over
  the system. Absolute programs are no longer relocated.
- **On TOS 1.00 and 1.02, a program that started another** crashed the Atari
  as it ended.
- **A read over 4 KB** could write past the end of the program's buffer.
  Found and diagnosed by theimann (#22), confirmed by p0b-UK, fixed by
  Neil Rackett.

### GEMDRIVE answers as TOS does

- **`Fseek` never worked** (it took the handle for the offset), so programs
  built with mintlib failed to append. A seek outside the file now answers
  `ERANGE`. Found and diagnosed by theimann (#19), confirmed by p0b-UK,
  fixed by Neil Rackett.
- **Programs can no longer leave the GEMDRIVE folder**, from the Atari
  (`..` at the top) or over Wi-Fi (`\..`).
- **The right error codes** reach programs, where many answered -1, and
  searches end with ENMFIL. `NAME.*`, `C:*.BIN` and lowercase drive letters
  work; hidden files and files with no attribute bits are listed.
- **Fixed:** `Fdatime` (it ignored its handle), `Dgetpath` (bytes swapped,
  wrong drive), `Dsetpath` with a drive letter, `Frename` (to another drive
  it now answers ENSAME), `Ddelete`/`Fdelete` on the wrong kind of entry,
  `Fopen` mode 3, deleting an open file, read-only files, paths too long
  (refused, not cut short), and free space on large cards.
- **A program's files and searches are closed when it ends**, and every
  Atari boot starts clean, so handles no longer run out after crashes.
- **GEMDRIVE takes its 16 KB from TOS's free memory** and works on a stack
  of its own, so programs can no longer overwrite it, and `[U]` programs
  that used files no longer hang as they end.
- **On a Mega STE with its cache on**, GEMDRIVE and the Runner switch it
  off around their traffic, which lost or garbled calls before.
- **A call the Atari sends again** is no longer carried out twice.

### The Runner

- **Running a program again under `[U]`** could crash the Atari as it ended
  (TOS 1.04, 1.62, 2.06): the Runner now has a stack of its own.
- **`runner adv` commands sent while a program used files** could damage the
  file. They now wait for GEMDRIVE, or answer `504` after a second.
- **`runner load`/`unload` lost memory on every load**; it is all given back
  now. A `load` or `unload` that timed out is withdrawn, not run later.
- **The Runner no longer stays busy** when a command arrived as a program
  ended, and `runner meminfo` reports the program's real basepage.

### Wi-Fi, the SD card and the API

- **An overwrite that is cut off keeps your original file.**
- **A pulled SD card** is answered `no_sd_card` at once, and one failed read
  no longer counts as a pull.
- **`debug tail` keeps up**, shows no stray characters, and a client that
  vanished no longer keeps a connection.
- **Clearer answers:** `409` for a file open on the Atari, `503` with
  `Retry-After` while the Runner restarts after `runner reset`, long folder
  paths list, too-long URLs and a rom4 write with an unreadable offset are
  refused, and the CLI says why a command failed.

### The setup menu

- **Changes apply on this boot**: a new drive letter or address is used by
  the next `[G]` or `[U]`.
- **Keys reach programs without the Shift and Caps Lock state** attached
  (Return was missed with Caps Lock on).
- **Addresses are checked as you type them**, and the app's settings can no
  longer overwrite the Booster's.

### Known limitations

- **GEMDRIVE keeps at most 8 files and 16 searches open at once.** A ninth
  file answers ENHNDL; a seventeenth search drops the oldest one still in
  progress, whose next `Fsnext` then ends with EFILNF.
- **A GEMDRIVE call made from an interrupt or a critical-error handler**,
  while a program's own GEMDRIVE call is in progress, spoils that call.
- **Uploads over Wi-Fi run at about 75 KB/s** (downloads at about 500 KB/s),
  as in v1.1.0.
- **After the Multi-device alone restarts** (a new firmware, or power from
  USB while the Atari stays on), reset the Atari before `[G]` or `[U]`: the
  menu asks for it, and debug output is not captured until then.
- v1.1.0's warning about heavy tracing under `runner exec` no longer applies:
  HELLODBG, about 14 KB of debug output a run, ran 200 times through `exec`
  without a crash.

### For developers

- **The firmware runs in Hatari.** [EmuMD](https://github.com/neilrackett/emumd),
  by Neil Rackett, runs the firmware's C code and cartridge in its fork of
  Hatari; `tools/dev/emu_check.py` checks an ST, an STE and a Mega STE.
- **Test programs** in `target/atarist/test`: GDTEST, GDMORE, LOADTEST,
  IOSTRESS, CONTERM and HOLDOPEN check GEMDRIVE, the loader and the API;
  `QUESTION.TOS` and `ROM4CHK.TOS` (Neil Rackett) the Runner and rom4.
- GEMDRIVE's XBRA header (`SDGD`) sits in front of its trap #1 entry.
- The cartridge code is at 10,084 of its 10,240 bytes.

## v1.1.0 (2026-09-17) — robustness

No new features. Things that used to fail now work, and when something does
go wrong the cartridge recovers by itself instead of waiting for you to
unplug it.

### Copying files over Wi-Fi, whatever the size

Anything much beyond 200 KB never arrived. A 4 MB file now goes up and comes
back down identical, and a slow connection is no longer cut off part way
through.

### A transfer that dies no longer blocks the next one

If the other end vanished mid-transfer — laptop asleep, cable out, Ctrl-C —
every later upload or download answered *busy* until the cartridge was
reset, and a half-written file was left on the card. Transfers now clean up
after themselves.

### The SD card

- **Take the card out and put it back**: it is picked up again in about two
  seconds. No reset needed.
- **With no card in**, the cartridge says so instead of pretending. The setup
  menu shows `SD: NO CARD`, `[G]` and `[U]` refuse to start, and the API
  answers *no SD card*. Before, it would report the last card's free space
  and show you an empty, cheerful, non-existent directory.

### Files written from the Atari arrive whole

When a write took too long and the Atari sent the same block again, that
block was written twice and the end of the file was lost. Retried blocks are
now recognised and written once.

### Wi-Fi

- **Faster and steadier.** The radio was always in power-saving mode,
  whatever the setting said. On the bench network, response time dropped
  from 99 ms to 27 ms and lost packets from 15% to 5%.
- **It rejoins on its own** after the router reboots or you walk out of
  range. Before, it stayed off the network until someone reset the
  cartridge.
- **A wrong fixed IP address no longer locks you out.** It used to crash
  before the setup menu appeared — the one place where you could correct it.
  Anything invalid now falls back to DHCP and tells you why on the menu.
- **Your Wi-Fi password is no longer printed** on the debug console at every
  boot.

### It recovers from its own crashes

If the firmware crashes or freezes, the cartridge reboots and tells you on
the top line of the menu — for example `Recovered: hang in main_loop x2` —
rather than sitting there dead. It will not fall back into the same crash
over and over: after a repeat it stays in the menu, where you can change
whatever caused it.

### The command-line tool

`sidecart.py` printed a page of Python errors when the cartridge rebooted
under a command. It now prints one line and stops.

### Known limitations

- **A program that traces heavily while running under the Runner can crash
  the Atari.** Reading more than a few thousand bytes through the cartridge
  debug window during `runner exec` bombs the machine, more often the bigger
  the burst. We have not found the cause yet, so keep tracing to short
  bursts for now.
- Wi-Fi recovery has been tested with faults we injected ourselves, not
  against a real access point going down.

### For developers

This is the first release built with full optimisation (`Release`);
everything up to `v1.0.1beta` shipped `MinSizeRel`, because `Release` did not
survive on hardware. Both build types now pass the same hardware gate.

## v1.0.1beta (2026-05-05) — stability fixes

Patch release. Recovery paths and visibility upgrades; no new
features beyond what's enumerated below. Drop-in upgrade from
`v1.0.0beta` via the Booster catalog.

### Fixes

- **SELECT button now works.** Short tap on the cartridge's
  physical SELECT button does a soft reset of the Pico
  (cartridge boots back into the setup menu); a long press
  (≥ 10 s) does a factory reset (erases the saved aconfig and
  reboots). On `v1.0.0beta` the button was wired but never
  reached a callback, so a press did nothing.

- **Bad relocation address no longer crashes the menu.** The
  GEMDRIVE blob installer was previously running at TOS init
  before the menu painted, so a misconfigured relocation
  address (e.g. one that overlapped the active stack) would
  crash the m68k before the user had a chance to see anything.
  The installer now runs at mode-commit time, after the menu
  has had a chance to paint, so `[R]eloc addr` is reachable
  for recovery. A new safety check additionally aborts the
  installer with a clear `Reloc/stack overlap.` banner when
  the chosen destination would land on or near the live
  supervisor stack.

- **`_phystop` tampering surfaces as `(!)`.** The setup-menu
  GEMDRIVE block now shows the read-only `_phystop` value
  (`$42E`). When TOS' phystop disagrees with the silicon's
  MMU bank-config nibble at `$FFFF8001` — a sign that a
  reset-resistant program lowered phystop and survived warm
  reset — a `(!)` marker appears next to the value. The cure
  is a power-cycle; the marker exists to make that
  conspicuous instead of leaving the user staring at "RAM
  shrank for no reason" symptoms.

- **`_v_bas_ad` (logical screen base) now visible.** New
  read-only `Screenmem` row in the same GEMDRIVE block,
  alongside the new Phystop row.

### Setup menu changes

- `[E]xit (launch)` renamed to **`[G]EMDRIVE`** and the key
  rebound from `E` to `G`. The "exit" framing was misleading
  — the verb commits GEMDRIVE-only mode (drops the ST into
  the emulated drive), not "leave the firmware". The new
  label is self-explanatory and frees up `[E]` for future
  use.

- `[F]` (firmware) alias removed. It was a duplicate of
  `[G]`/`[E]` that wasn't displayed on the bottom strip; the
  remaining mode-commit verbs are exactly `[G]` (GEMDRIVE),
  `[U]` (Runner), `[X]` (Booster).

- Hidden command-line entries (`m`, `?`, `print`, `save`,
  `erase`, `get`, `put_int`, `put_bool`, `put_str`) removed.
  None of these were displayed on the menu, but they were
  reachable via direct keyboard input — `save` / `erase` in
  particular let a stray keystroke mutate or wipe the
  aconfig flash sector silently. The visible menu is now
  exactly the reachable command set.

- **Default Advanced Runner hook is now `vbl ($70)`** (was
  `etv_timer ($400)` in `v1.0.0beta`). `vbl` is the only
  vector on which `runner adv jump` and `runner adv load`
  work, so making it the default means the full Advanced
  Runner surface is available without a setup-menu detour.
  The `[V]` toggle still flips between the two vectors.

- **Relocation region grew from 8 KB to a consolidated
  16 KB below the screen base.** Both the GEMDRIVE blob and
  the Runner blob now live inside `[screen_base − 16 KB,
  screen_base)` with growth headroom for both. The default
  reloc-addr label changed from `auto (screen-8KB)` to
  `auto (screen-16KB)`.

### Documentation

- README: dedicated `### SELECT button` subsection, new
  `### Stability banners` subsection covering the
  `Reloc/stack overlap` halt and the `Phystop … (!)` marker.

---

## v1.0.0beta (2026-05-05) — first public release

First release. Install via the SidecarTridge Multi-device's
Booster app.

### Features

- **GEMDRIVE folder-as-drive** — mount a microSD subdirectory
  as a TOS drive letter (default `C: → /devops`).
- **Runner mode** — workstation-driven `Pexec` of any TOS /
  PRG, plus `cd`, `res`, `meminfo`, and `reset`.
- **`Pexec` load / exec / unload split** — load once, re-exec
  many times, free explicitly.
- **Advanced Runner** — VBL-ISR control surface that survives
  wedged programs (infinite loops, bombs, disabled traps).
  Reads memory, jumps execution, streams files into ST RAM.
  Hook vector switchable in the setup menu (`vbl ($70)`
  default; `etv_timer ($400)` opt-in).
- **Remote HTTP file management** — `volume`, `ls`, `get`
  (resume), `put` (overwrite), `rm`, `mv`, `mkdir`, `rmdir`,
  `mvdir`. 4 MB upload cap.
- **Fast debug traces** — one-cycle byte-emit ABI from m68k
  (`*(volatile char *)(0xFBFF00 + c)`) streamed over HTTP
  `tail -f` or USB CDC.
- **Live setup menu** — status icons, animated boot
  countdown, live USB CDC attach state.
- **`cli/sidecart.py`** — single-file stdlib-only Python CLI
  (3.10+, no `pip install`).

### Compatibility

ST, STE, MegaST, MegaSTE. Any TOS that boots a stock
cartridge ROM.

### Caveats

- HTTP API has **no authentication** — keep it on a trusted
  LAN.
- File names are FAT 8.3 (stem ≤ 8, ext ≤ 3, ASCII).
- `adv jump` / `adv load` need the `vbl ($70)` hook (the
  default); they return `409 wrong_hook` on `etv_timer`.
