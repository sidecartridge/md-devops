# Changelog

## v1.2.0 (unreleased)

Run programs from the GEM desktop, feed data to a program while it runs,
and load programs that GEMDRIVE used to crash on.

Most of this release is Neil Rackett's work. Chati-SidecarTridge sent the
odd-sized read fix too, and theimann and p0b-UK found and pinned down the
GEMDRIVE read and seek bugs on their own machines.

### Run programs from the GEM desktop: the GEMDRIVE Runner

`[G]` now brings the Runner along. The Atari boots on through its AUTO
folder to the desktop as usual, and a desk accessory, `DEVOPS.ACC`, takes
`runner run`, `load`, `exec`, `unload` and `cd` from there. Programs started
this way find the AUTO-folder drivers, the cookie jar and GEM already
loaded; `[U]` starts too early for any of them.

- **On by default.** `Ru[n]ner` in the GEMDRIVE section of the menu shows
  it, and `[N]` turns it off, which makes `[G]` plain GEMDRIVE as before.
- **Nothing to install.** The firmware writes `DEVOPS.ACC` to the GEMDRIVE
  folder itself, and deletes it again when the Runner is off. With
  GEMDRIVE as `C:`, GEM loads it from there; with another drive letter,
  copy it to the root of your boot drive.
- **`runner status`** says whether the accessory has started. After a
  `runner reset`, wait for it before the next command.
- **On the Atari**, the accessory's Desk menu entry shows the current
  directory and the last command with its result.
- **Limits.** It starts plain TOS programs, not GEM ones, and `runner res`
  is refused under GEM. GEM gives the accessory no turn while a dialog or
  menu is open or something is being dragged, so commands wait until then.

Tested on a Mega STE with TOS 2.06, with and without an ACSI2STM hard disk,
and in Hatari with EmuTOS.

### The AUTO folder runs from GEMDRIVE

With GEMDRIVE as `C:` and no other hard disk, nothing in `C:\AUTO` ran,
because TOS looked for it on drive A:. GEMDRIVE now makes `C:` the current
drive as it installs, so AUTO-folder drivers load. With a hard disk whose
driver takes the boot drive, such as an ACSI2STM, TOS runs that drive's
AUTO folder instead.

### Programs that GEMDRIVE could not load

- **Programs with an odd file size** crashed in the loader (three bombs) or
  started corrupted, because the last byte of every odd-length read arrived
  wrong. They now load, and an odd-length `Fread` gets its last byte right.
- **Programs with an odd-sized symbol table** bombed in the loader with an
  address error. They now load, as they do with TOS's own loader.
- **Programs that do not fit, or are damaged,** are refused as TOS refuses
  them, instead of being loaded anyway. Starting one with no memory left
  bombed the Atari; one too big for memory was loaded over the system; a
  file cut short was run; and each refused start lost nearly all free
  memory until the next boot. They now answer ENSMEM (-39) or EPLFMT (-66)
  and give the memory back. **Absolute programs** (marked not to be
  relocated) are no longer relocated, which broke their code.
- **Programs with a very long relocation table** (more than 64 KB of it,
  as some large programs have) were relocated wrongly: only the first
  64 KB of the table was read, and the rest was taken from whatever was in
  memory after it. The whole table is now read. One that is cut off, with
  no end to it, is refused as a damaged program.
- **On TOS 1.00 and 1.02, a program that starts another one** crashed the
  Atari as it ended, and each program started lost a little memory. The
  cartridge now keeps track of each program it starts, however deep.
- **A read over 4 KB** that did not end on a 4 KB boundary could write up to
  4 KB past the end of the program's buffer. It now stops where it should.
- **Files and searches left open by a crashed program** no longer pile up.
  After a few crashes GEMDRIVE ran out of handles, and GEM could not even
  load its accessories, until the cartridge was restarted. Every Atari boot
  now starts clean.
- **The current directory** reached the Atari with its bytes swapped:
  `Dgetpath` returned `\STDL` as `S\DT`.

### Files that programs open through GEMDRIVE

- **`Fseek` never worked**: the RP took the handle for the offset, so a seek
  answered "invalid handle" or moved the wrong file. Programs built with
  mintlib seek on every file they open, and `fopen(..., "a")` failed and left
  the file locked. A seek past either end of a file is now refused with
  `ERANGE`, as by TOS, instead of growing the file.
- **`Fdatime`** went by the current drive rather than the file handle, and
  its "get" returned whatever was in memory. It now acts on the handle's
  file: get returns the file's own date and time, and set changes them.
- **A file a program left open** when it ended, or crashed, stayed open
  until the next boot, locked against every other open, including the
  API's. GEMDRIVE now closes a program's files when it ends, as TOS does.
- **On a Mega STE with its cache on**, as programs that want speed run,
  GEMDRIVE calls were lost or answered wrong: the cache kept old copies of
  what the cartridge said. GEMDRIVE now turns the cache off for each call
  it answers and back on after; the CPU speed is left alone. The cartridge
  also turns it off when the Atari boots, which a reset does not.
- **The 16 KB that GEMDRIVE and the Runner live in** was still free memory
  as far as TOS knew, so a program that took nearly all of it could be
  given that area and overwrite them, and every program's stack started
  inside it. GEMDRIVE now takes the area from TOS when it installs.
- **Programs started with `[U]` hung or crashed as they ended** when they
  had used GEMDRIVE. Their calls ran on TOS's small boot-time stack, and
  GEMDRIVE's work there overwrote TOS's own variables. GEMDRIVE now does
  its work on a stack of its own, and a call it passes on to TOS reaches
  it with every register as the program left it.
- **A call the Atari sent again**, because the cartridge's answer came
  late, was carried out a second time while the program had already moved
  on. The copy now gets the first answer and is not run again.

### GEMDRIVE stays inside its folder, and answers as TOS does

- **The GEMDRIVE folder could be left.** From the Atari, `Dsetpath("..")`
  at the top of the drive made the root of the card current, so the next
  programs read, wrote or deleted files anywhere on it. Over Wi-Fi, a path
  with a backslash (`\..`) did the same for listings, uploads and deletes.
  Both now stop at the folder.
- **Errors reach your programs.** Changing to a missing folder, closing a
  handle that is not open and failing to delete a file all answered -1
  instead of the real GEMDOS code, so programs could not tell why.
- **Searches end with ENMFIL (-49)**, as with TOS, and `NAME.*` and
  `C:*.BIN` patterns find their files. `NAME.*` also finds a file called
  just `NAME`, as TOS's does.
- **`Frename` on the GEMDRIVE drive could be passed to TOS**, and a rename
  on another drive taken by GEMDRIVE, depending on what the program had
  left in a register. It now goes by the name being renamed.
- **`Dgetpath` for the current drive** gave GEMDRIVE's folder even when
  another drive was current. It now answers only for GEMDRIVE's own drive.
- **`Dsetpath` with a drive letter** sets that drive's folder. With
  GEMDRIVE's drive current, `Dsetpath("A:\FOO")` changed GEMDRIVE's folder
  instead of A:'s, and a folder on GEMDRIVE's drive set from another drive
  never reached it. This is what TOS 4 and EmuTOS do; TOS 1.04 to 2.06
  themselves look the folder up on the current drive whatever the letter.
- **`Ddelete` only removes folders** and **`Fdelete` only files**: before,
  `Ddelete("FILE.TXT")` deleted the file.
- **More answers as TOS gives them:** a drive letter in lowercase
  (`c:\FILE`) reaches GEMDRIVE as `C:` does; a file with none of its
  attribute bits set (as some PC tools leave them) and hidden files show
  in listings, and folders only when asked for; opening a read-only file
  for writing, or creating over it, answers EACCDN (-36); and an `Fread`
  with a negative count reads nothing, where it copied up to 4 KB into the
  program's buffer.
- **Renaming a file to another drive** renamed it inside the GEMDRIVE
  folder instead; it now answers ENSAME (-48), as TOS does. **`Fopen`
  with mode 3** opened read-only, so the program's writes failed; it now
  opens for reading and writing, and other modes by their low two bits,
  as TOS does. **Deleting a file that is open** answers EACCDN (-36)
  instead of an internal error. **A path too long for GEMDRIVE** is
  refused (EPTHNF, -34) instead of being cut short, which could make a
  program read, write or delete another file.
- **Free space on a large card** showed as its size modulo 4 GB (a 32 GB
  card had about 720 MB free): it is now capped where TOS can count it.

### Copying files over Wi-Fi

- **An overwrite that is cut off no longer deletes the file you had.** The
  new copy goes to `UPLOAD~0.TMP` (or `~1`) and replaces the old one only
  once it has arrived whole.
- **Folders with long paths list** (48 characters and more used to drop the
  connection), and a URL too long for the cartridge is refused instead of
  acting on a cut-off name.
- **The CLI tells you why**: an upload the cartridge refuses (the file
  exists, it is busy) used to end in "cannot reach"; `get -r` of a file
  that is already complete now just says so; listings with accented names
  work; `debug tail` shows bytes as they come.
- **The debug channel no longer shows stray characters** while a program
  writes files through GEMDRIVE.
- **`debug tail` keeps up.** A quiet stream showed a program's output up to
  four seconds late, in one burst, and could drop a block when the network
  was busy. Output now arrives as it is written, and far less of a burst
  is lost: about 985 of HELLODBG's 1,000 lines, against 579 before.
- **One failed read of the SD card no longer counts as the card pulled.**
  A single glitch remounted the card, and every file a program or a
  transfer had open failed from then on. The card is now read again before
  it is given up.

### Feed data to a running program: the rom4 area

1 KB of the cartridge, at `$FA8B00`, that the workstation writes over HTTP
(`PUT /api/v1/rom4`, or `sidecart rom4 write`) and any program on the
Atari can read while it runs, in any mode. Programs find it through shared
variables 20–22. Several writes can go in one request and are applied in
the order given, so a program can be handed a complete update.

### The boot countdown remembers your choice

When nobody pressed a key, the countdown always started `[U]`. It now
starts whichever of `[G]` and `[U]` you used last, so a power cycle comes
back the way it went, and the countdown bar says which: `Booting GEMDRIVE
in 20 s`. Until you first use `[G]` it is still `[U]`.

### Hold SELECT at power-on to go to the Booster

As in other SidecarTridge apps: hold SELECT while switching on and the
cartridge goes straight to the Booster, to install another app or update
this one.

### The setup menu

- **GEMDRIVE settings changed in the menu** — the drive letter, the
  relocation address, `_memtop` and the Runner's hook vector — only took
  effect from the next boot, so choosing `D:` and pressing `[G]` still
  gave GEMDRIVE `C:`. `[G]` and `[U]` now use what the menu shows.
- **Keys reached programs with Shift and Caps Lock attached.** The setup
  screen asked TOS for the shift keys' state with every key and left it
  that way, so a game that checks for a key, such as Return, missed it with
  Caps Lock on. TOS's own setting is put back on the way out of the menu.
- **The relocation address and `_memtop` are checked as you type them.**
  An odd address (the Atari bombs on it), anything after the number, an
  address below `$800` or past the end of the Atari's RAM is refused, with
  the reason, instead of being stored.
- **Settings can no longer overwrite the Booster's.** A damaged entry in the
  Booster's list of apps could have this app write its settings over that
  list; and a start-up that ran out of memory could erase the app's
  settings. Both now hand over to the Booster and leave the flash alone.

### The Runner

- **Every `runner load` lost a little of the Atari's memory**, 14 bytes or
  more, which `runner unload` never gave back: after many load and unload
  cycles, programs had less memory to start in. It is all given back now.
- **On a Mega STE with its cache on**, the Runner's commands could be
  missed, or their answers lost. The ones that reach a running program,
  such as `runner reset` and `runner adv meminfo`, are now seen within
  about half a second whatever the program does with the cache, and
  DEVOPS.ACC turns the cache off while it talks to the cartridge, for a
  desktop set up to run fast. A program the accessory starts still gets
  the desktop's cache.
- **Running a program again under `[U]` could crash the Atari as it ended**,
  mostly a program that read or wrote files, on its second or third run.
  The Runner's place on TOS's stack was where every program's interrupts
  land, and a timer interrupt inside the screen interrupt reached it. The
  Runner now keeps a stack of its own. Seen on TOS 1.04, 1.62 and 2.06.
- **A Runner command sent while a program read or wrote files could damage
  the file**: `runner adv meminfo` or `runner adv load` in the middle of a
  write left the file a block short, and a read could return the wrong
  block. Those commands now wait until GEMDRIVE has finished its call; if
  one call lasts over a second (a very large single read or write) they
  answer `504`, and can be sent again.
- **A Runner command sent just as a program ended** could take the place of
  the Runner's report, and the Runner then looked busy until a reset. The
  same went for the GEM desk accessory's reports. They now wait for the
  report too.
- **`runner meminfo`** gave the address of TOS's ROM header as the running
  program's basepage. It now reports the real one.
- **A `load` or `unload` that timed out** was still carried out later, when
  the Atari next looked, after the API had reported it as failed. It is now
  withdrawn.

### The API

- **Which Atari, and which TOS.** `GET /api/v1/system/machine` (and
  `sidecart machine`) tells you what the cartridge is plugged into: the
  machine (from its `_MCH` cookie), the TOS version and its date, its
  country and whether it is PAL, and the RAM. The Atari reports it every
  time it boots; after the Multi-device alone restarts, reset the Atari
  for it to report again.
- **`runner adv meminfo` while a program ran** marked the Runner as free, so
  a second `runner run` was accepted beside the first, and `runner status`
  forgot what was running. It now leaves both alone. One that timed out
  also made every later `runner adv load` fail with `ram_overflow` until
  the Atari was reset.
- **A Runner command sent right after `runner reset`** could cancel the
  reset, or be lost in it. Until the Runner is back, the others now
  answer `503` and can be sent again.
- **`sidecart rom4 write` with an `offset` the cartridge could not read**
  (a bad `%` escape, or none) wrote the data as if it were frames, at
  offset 0. It is now refused.
- **A file that is open on the Atari** made a download, a listing or a
  delete answer `500 disk_error`; it now answers `409 conflict`, and an
  upload with no card in answers *no SD card*, as the other routes do.
  `HEAD` requests get the headers only, and `HEAD runner/meminfo` no
  longer stops the Atari to ask it.
- **A `debug tail` that went away without closing** (a laptop asleep, a
  dropped network) kept one of the two connections until the cartridge
  restarted. It is now let go within about a minute.
- **Every 503 reply** carries `Retry-After: 1`, as documented. Three kinds
  of error left it out.
- **The Runner's *busy* reply** had an empty body, so the CLI could only
  print `error (503):`. It now carries the usual error message.

### For developers

- GEMDRIVE's XBRA header (`SDGD`) now sits right in front of its trap #1
  entry, so tools that walk the GEMDOS chain find it and the handlers
  below it.
- `QUESTION.TOS` is a known-answer test for the Runner: it writes
  `ANSWER.TXT` containing `42` and exits with 42. `ROM4CHK.TOS` prints the
  rom4 area to the debug stream.
- The cartridge code is at 10,076 of its 10,240 bytes.
- **The firmware runs in Hatari.** [EmuMD](https://github.com/neilrackett/emumd)
  builds its C code for your computer and runs it in its fork of Hatari,
  with the cartridge on the ST's port, a folder as the microSD card and the
  HTTP API reachable from your computer. `tools/dev/emu_check.py` boots an
  ST, an STE and a Mega STE and checks GEMDRIVE, the Runner and the API;
  see `emu/README.md`. `GDTEST.TOS` (`target/atarist/test/gemdos-io`) checks
  GEMDOS reads and seeks on the GEMDRIVE drive.
- CI installs `stcmd` from atarist-toolkit-docker v1.5.0.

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
