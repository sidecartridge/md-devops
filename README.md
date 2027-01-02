<div align="center">

<img src="icon.png" alt="SidecarTridge Multi-device DevOps" width="180" />

# SidecarTridge Multi-device DevOps microfirmware

[![Build](https://github.com/sidecartridge/md-devops/actions/workflows/build.yml/badge.svg)](https://github.com/sidecartridge/md-devops/actions/workflows/build.yml)
[![Release](https://github.com/sidecartridge/md-devops/actions/workflows/release.yml/badge.svg)](https://github.com/sidecartridge/md-devops/actions/workflows/release.yml)
[![License: GPL v3](https://img.shields.io/badge/license-GPLv3-blue.svg)](LICENSE)

</div>

This microfirmware turns the cartridge slot of an Atari ST / STE / Mega ST(E) into a remote
development surface for the m68k. While it boots, the cartridge
emulates a ROM, mounts a directory off the microSD card as a
GEMDOS drive (GEMDRIVE), and exposes a Wi-Fi HTTP API + CLI that
lets a workstation **upload / download files, launch programs,
load and step through them in pieces, switch screen rez, snapshot
ST memory, and stream debug bytes from the running m68k in real
time**.

If you want the basic GEMDRIVE-only experience (folder-as-drive,
floppies, ACSI), the sister app
[md-drives-emulator](https://github.com/sidecartridge/md-drives-emulator)
is what you want. **md-devops** is the developer-focused variant
of that surface — same drive emulation, plus the runner / debug /
HTTP-management surface stitched on top.

> 🛒 **Get the hardware:** [SidecarTridge Multi-device](https://sidecartridge.com/products/sidecartridge-multidevice-atari-st/)

## Highlights

- **GEMDRIVE folder-as-drive** — point a microSD subdirectory at
  a TOS drive letter; it just appears.
- **Runner mode** — workstation triggers `Pexec` of any TOS / PRG,
  watches the exit code, can also `cd`, switch resolution, snapshot
  memory.
- **GEMDRIVE Runner** — the same commands from the GEM desktop under
  `[G]`, through the desk accessory `DEVOPS.ACC`, with AUTO-folder
  drivers and GEM loaded.
- **`Pexec` load / exec / unload split** — load once, re-exec many
  times, free explicitly. Useful for iterative debugging without
  re-reading a slow file off SD each cycle.
- **Advanced Runner** — a second command surface running from
  inside the m68k's VBL ISR, so it keeps working when the
  foreground program has wedged the system (infinite loops,
  bombs already painted, traps disabled).
- **Remote HTTP file management** — `curl` + `sidecart` CLI for
  ls / get / put / rm / mv / mkdir / rmdir / mvdir / volume.
- **Which Atari, which TOS** — `sidecart machine` reports the machine,
  its TOS version, date, country and RAM, as the ST told the cartridge at
  boot.
- **Fast debug traces** — single-cartridge-cycle byte emit from
  m68k (`*(volatile char *)(0xFBFC00 + 2 * c)`), captured RP-side and
  streamed to either an HTTP `tail -f` endpoint or USB CDC. No
  framing, no overhead, byte-exact.
- **rom4 area** — 1 KB of the cartridge window that the
  workstation writes over HTTP and any running ST program reads:
  live parameters, scripted input for a test, a driver's state.
- **Live setup menu** — graphical status icons (Wi-Fi / SD / USB
  CDC / Adv Vector), animated countdown bar, USB CDC attach state
  refreshed live as you plug / unplug.
- **Looks after itself** — a pulled microSD card is picked up again
  when it comes back, the Wi-Fi rejoins on its own after a router
  reboot, and a firmware crash or hang reboots the Pico into the
  setup menu with the reason on screen instead of freezing.

# ⚠️ Read before installing

This README documents end-user installation + usage. The
*template* repo this app was created from is documented at
<https://docs.sidecartridge.com/sidecartridge-multidevice/programming/>;
that's the doc you want if you're building your own
microfirmware app rather than running this one.

The HTTP API has **no authentication**. Treat the network the
device is reachable on as trusted; don't expose `sidecart.local`
past your LAN router.

## 🚀 Installation

md-devops is delivered as a UF2 image installed on top of the
SidecarTridge Multi-device's **Booster** app. You don't flash it
to the Pico W directly — Booster does that for you on demand.

1. Boot the SidecarTridge Multi-device into Booster (the default
   boot target on a fresh device).
2. From a workstation on the same LAN, open Booster's web
   interface in a browser at
   `http://sidecart.local/` — the IP shown on the ST's screen
   also works.
3. Open the **Apps** tab and pick **DevOps**. (If you don't see
   it, check Booster's "Catalog URL" config; the public catalog
   is at `https://atarist.sidecartridge.com/apps.json`.)
4. **Download** copies the UF2 + JSON descriptor onto the
   microSD card.
5. **Launch** activates it — the Pico W reboots into md-devops.
   Subsequent power-ons boot directly into md-devops; you only
   need to revisit Booster to install another app or update.

## 🕹️ Usage — boot flow

Power-on after install lands on the **Setup menu** for ~20
seconds. From there you have four top-level commands:

| Key | Action |
| --- | --- |
| `[U]` | **Runner mode** (recommended). GEMDRIVE comes up, plus the Runner control surface for `runner run` / `load` / `exec` / etc. |
| `[G]` | **GEMDRIVE**. The ST boots on through the AUTO folder to the GEM desktop with the emulated drive. With the **GEMDRIVE Runner** on (`Ru[n]ner`, the default), the Runner comes too: its interrupt hook stays resident and the `DEVOPS.ACC` desk accessory serves `runner run` / `load` / `exec` from the desktop. See [GEMDRIVE Runner](#gemdrive-runner--runner-commands-from-the-gem-desktop). With it off, `[G]` is plain file emulation. |
| `[X]` | Return to the Booster menu (e.g. to install another app). |
| any key | Halt the auto-launch countdown so the menu stays up indefinitely while you read it. |

If you don't press anything within ~20 s, the firmware **launches
the mode you launched last**, so a power cycle comes back the way it
went. Until you first use `[G]` that is `[U]` Runner, the more useful
default for unattended boots. The countdown bar names the mode it
will launch.

### SELECT button — Booster, reset, factory reset

The cartridge's physical **SELECT** button is wired so a press
on the Pico itself can recover the device without needing the
ST's keyboard:

| Press | Action |
| --- | --- |
| Held while the ST is switched on | **Booster.** The Pico goes straight to the Booster app instead of starting DevOps, the same as `[X]` in the setup menu, and works even when DevOps cannot reach its menu. |
| Short tap (< 10 s) | **Soft reset** of the Pico. The cartridge boots back into the setup menu. The ST's TOS state is unaffected, but on the next ST cold reset the firmware re-handshakes from scratch. |
| Long press (≥ 10 s, hold steady) | **Factory reset of the whole Multi-device**, not only of DevOps. The Pico restarts in the Booster, which erases its own settings (Wi-Fi included) and every app's, and begins its first-time setup. Use this if a setting got the device into a state where the menu won't come up — power-cycle the ST afterwards so it sees the cleared cartridge. |

The button is the canonical recovery path for any banner the
firmware shows on the ST screen (e.g. the `Reloc/stack
overlap` warning described below).

### When there is no SD card

GEMDRIVE emulates a drive from a folder on the microSD card, so without a
working card there is nothing to emulate. The setup menu says so on the
GEMDRIVE line — `SD: NO CARD` instead of `SD: mounted` — and `[G]` and `[U]`
refuse to start, with *"Insert a working microSD card: GEMDRIVE needs one."*
on the status line, rather than launching a mode with no drive behind it.

The auto-launch countdown is refused the same way, so a device powered on
without a card waits in the menu instead of booting into a broken drive.

Every API endpoint that needs the card answers `503 no_sd_card` while it is
missing, including `volume` and directory listings.

Insert a working card and the block clears by itself within a couple of
seconds — no reset. The same applies to a card pulled while the device is
running: it is noticed within about two seconds and remounted when it comes
back.

### When the network goes away

The device rejoins by itself. A lost link is noticed either from lwIP or from
a gateway probe the firmware sends every minute, and it then retries the join
with a backoff from 5 seconds up to a minute, so the API and
`<hostname>.local` come back without anyone touching the hardware.

The radio runs at full power, with power saving off. Earlier versions always
ran in power save regardless of the setting, which roughly quadrupled
round-trip latency.

### When the Pico crashes or hangs

The Pico reboots itself instead of freezing. A crash (a `panic` or a
HardFault) reboots it within about 100 ms. A hang reboots it after
8 s, when the watchdog fires. Either way the Pico comes back in the
setup menu, and row 2 of the menu says why:

```
Recovered: panic @10012ABC
Recovered: fault @10003F10 x2
Recovered: hang in http_request
```

The address is the program counter at the crash, which the firmware's
symbol file (`rp.elf`) turns into a function name. `x2` counts crash
reboots in a row. The same record is in `sidecart.py health` and, on
a `debug` build, on the UART console.

What the ST sees: for about a second the cartridge window stops
answering while the Pico re-initialises the bus. The ST program keeps
running, but GEMDRIVE's open files and the Runner's state are gone, so
it usually needs an ST reset.

**Crash-loop guard.** After 3 crash reboots within 60 s, the boot
countdown stays stopped, so the device waits in the menu instead of
autobooting into whatever keeps crashing. A SELECT short press or a
power cycle clears the guard.

## ⚙️ Setup menu screen

The menu paints into the cartridge framebuffer at `$FAE0C0` so
the ST itself shows it. Top to bottom:

```
DevOps Microfirmware - vX.Y.Z              ← title bar (inverted)

GEMDRIVE                                   💾
  F[o]lder    : /devops
  [D]rive     : C:
  [R]eloc addr: auto (screen-16KB)
  Mem[t]op    : auto (matches reloc)
  Ru[n]ner    : on
  Phystop     : 0x100000
  Screenmem   : 0x078000

Adv [V]ector                               ⚙
  Hook        : vbl ($70)

API Endpoint                               📶
  URL         : http://sidecart.local/
  IP address  : 192.168.1.42

USB CDC (Debug serial)                     💡
  Status      : connected

[G]EMDRIVE  r[U]nner  [X] Booster
Select an option: ▌
[████████░░░░░░░░░░] Booting in 12 s — any key halts
```

| Section | What it shows | Keys |
| --- | --- | --- |
| **GEMDRIVE** | Which microSD folder is mounted as the emulated drive, the drive letter assigned to it, the GEMDRIVE relocation address (`auto` = `screen_base − 16 KB`; [on a Falcon](#where-the-16-kb-go-on-a-falcon), one of two places), the patched `_memtop` value, whether `[G]` brings the GEMDRIVE Runner, the read-only `_phystop` value (`$42E`) the ST reports, and the read-only screen-memory base (`_v_bas_ad`, `$44E`). A `(!)` marker on the Phystop line means TOS' phystop disagrees with the silicon's MMU bank-config — a reset-resistant program lowered phystop and survived warm reset; **only a power-cycle restores it**. The hard-drive icon appears whenever the section is live. | `[o]` change folder, `[d]` change drive letter, `[r]` change reloc addr, `[t]` change `_memtop`, `[n]` turn the GEMDRIVE Runner on or off. (Phystop and Screenmem are read-only.) |
| **Adv [V]ector** | Which interrupt vector the Advanced Runner installs its hook into — `vbl ($70)` or `etv_timer ($400)`. See *Picking a hook vector* below for the trade-off. The cog icon appears whenever the section is live. | `[V]` toggle between `vbl` / `etv_timer`. |
| **API Endpoint** | mDNS hostname and the IP DHCP leased. The Wi-Fi icon appears once the network is up; if there's no IP yet (Wi-Fi still associating) the icon is hidden. | (read-only) |
| **USB CDC (Debug serial)** | `connected` / `disconnected` — live-refreshed as you plug or unplug a USB cable into the Pico. The lightbulb icon flips in lock-step. | (read-only) |
| **Bottom navigation strip** | Top-level command keys + a one-character prompt area for typing them. | `[G]` / `[U]` / `[X]`. |
| **Animated countdown bar** | Shrinking white bar; the message "Booting Runner in N s — any key halts" (or "Booting GEMDRIVE …", whichever mode it will launch) is overlaid in inverted colour so it stays readable both halves. Becomes "Countdown stopped. Press [G], [U] or [X] to continue." once any key has been pressed. | (passive — but pressing any key halts the countdown) |

### Picking a hook vector

The `[V]` setting controls where the Advanced Runner installs
its m68k-side ISR. The default is `vbl ($70)` — the full
Advanced Runner feature set is only available on this vector.
`etv_timer ($400)` is an opt-in alternative for callers who
need to ride downstream of TOS' VBL chain.

**`vbl ($70)` — the default.** The 68000's hardware
vertical-blank exception vector. Fires every video frame
(50 Hz PAL / 60 Hz NTSC) directly from the CPU, *before* TOS
dispatches its own VBL chain.

- ✅ Standard m68k exception trap frame on the supervisor stack —
  saved PC and SR are at known offsets, so the firmware can
  reliably rewrite them. **`runner adv jump` and `runner adv
  load` only work on this vector** — they patch the saved PC so
  the eventual `rte` resumes at a new address.
- ✅ Sits ahead of TOS' VBL handlers, so it keeps firing even
  when a launched program has disabled or hijacked TOS' own VBL
  bookkeeping (some games, demos, and kernel-style code do
  this).
- ⚠️ A program that overwrites `$70.l` with its own raw VBL
  handler will replace ours on the spot. The Advanced Runner
  goes silent until the program restores the vector.

**`etv_timer ($400)` — opt-in alternative.** TOS' documented
"extension hook" that gets called from *inside* TOS' VBL handler
chain, after TOS has finished its own bookkeeping (cursor blink,
keyboard sweep, mouse, ACIA). Programs that want a periodic
background task without disrupting TOS install themselves here.

- ✅ Cooperates with TOS' own VBL discipline. Less likely to
  interfere with anything TOS-aware running in the background.
- ✅ Survives a program that overwrites `$70.l` (since
  `etv_timer` is downstream of TOS' main `$70` handler).
- ⚠️ The trap-frame layout when our code runs is past TOS' MFP
  scratch and not stable across TOS versions, so the firmware
  cannot safely patch the saved PC from here. **`runner adv
  jump` and `runner adv load` refuse with `409 wrong_hook`** on
  this vector.
- ⚠️ A program that hijacks `etv_timer` itself shadows our hook.

`runner adv meminfo` and `runner reset` work on **either**
vector (they don't need to patch a return address — they just
need the ISR to fire periodically). `runner adv jump` and
`runner adv load` need `vbl ($70)` specifically, which is why
that's the default.

### Where the 16 KB go on a Falcon

DevOps keeps 16 KB in the ST's memory. A Falcon's TOS gives each screen mode a
screen of its own size and needs the memory under the present one for it, so
there `[R]` asks which place to use:

| `[R]` | Place | Screen modes | Largest block for a program (4 MB) |
| --- | --- | --- | --- |
| `1` (default) | Below the largest screen, 768 × 480 in true colour | All | About 3,130 KB; the memory above the 16 KB is a second block |
| `2` | Right under the screen, as on an ST | TOS refuses to change the mode; a program with its own screen memory still can | About 3,710 KB |

Without DevOps the largest block is about 3,860 KB. Or type an address. The other machines have one
place, under the screen.

### Stability banners

The cartridge runs two safety checks before relocating its
on-ST resident code into RAM. Both fail loudly on the ST
screen rather than corrupting silently, and both recover via
the SELECT button or a power-cycle.

- **`Reloc/stack overlap.`** — fired by the m68k-side blob
  installer when the chosen reloc destination would land on
  or near the live supervisor stack. The blobs occupy
  16 KB from the `[R]` address up (`auto`: right under the screen); if the
  TOS supervisor stack is currently inside that range, the
  installer halts in place with the message:
  ```
  Reloc/stack overlap.
  Raise [R] in setup menu, reset.
  ```
  Recovery: hit SELECT (Pico reboots into the menu),
  bump `[R]` to a higher address, reboot. If you can't reach
  the menu — long-press SELECT for ≥ 10 s to factory-reset
  (this clears the Wi-Fi settings too).

- **`Phystop : 0xXXXXXX (!)`** in the setup menu's GEMDRIVE
  block — fired when TOS' `_phystop` (`$42E`) disagrees with
  the silicon's MMU bank-config nibble at `$FFFF8001`. This
  almost always means a reset-resistant program lowered
  `_phystop` and survived the last warm reset; only a full
  ST power-cycle restores the correct value. The cartridge
  doesn't try to "fix" `_phystop` itself (post-boot mutation
  doesn't actually resize hardware RAM, it confuses TOS'
  Malloc accounting); the marker just makes the situation
  visible so you know to reach for the power switch.

## 🌐 Remote HTTP Management API + the `sidecart.py` CLI

Once the device joins Wi-Fi it serves an HTTP/1.1 REST API on
port 80 at `http://sidecart.local/` (mDNS hostname is the
gconfig `PARAM_HOSTNAME`, default `sidecart`). The IP is also
shown on the setup-menu's API Endpoint line if mDNS isn't
resolving on your workstation. The API is the **single
control surface** for every remote operation in this firmware
— file management, program execution, debug streaming. Everything
the rest of this README documents (`ping`, `gemdrive`, `runner`,
`debug`, `rom4`) is a thin wrapper around HTTP calls to this service.

| Family | HTTP endpoints | CLI prefix |
| --- | --- | --- |
| Health | `GET /api/v1/ping`, `GET /api/v1/system/health` | `sidecart ping`, `sidecart health` |
| Machine | `GET /api/v1/system/machine`: the Atari, its TOS version, RAM | `sidecart machine` |
| GEMDRIVE | `GET/PUT/DELETE/POST /api/v1/gemdrive/{volume,files,folders}/…` | `sidecart gemdrive …` |
| Runner | `GET/POST /api/v1/runner/…` | `sidecart runner …` |
| Debug | `GET /api/v1/debug`, `GET /api/v1/debug/log` | `sidecart debug …` |
| rom4 | `GET /api/v1/rom4`, `GET /api/v1/rom4/data`, `PUT /api/v1/rom4` | `sidecart rom4 …` |

You can drive the API directly from any HTTP client (`curl`,
`wget`, `httpie`, a browser, a shell script, your editor's
REST plugin) — `cli/sidecart.py` is a convenience layer, not
the only supported access path. The full per-endpoint reference
lives in [`docs/api.md`](docs/api.md): every URL, JSON envelope
shape, status code, error vocabulary, and `curl` example.

> ⚠️ **The HTTP API has no authentication.** Treat the network
> the device is reachable on as trusted. Don't expose
> `sidecart.local` past your LAN router.

### `cli/sidecart.py` — the Python CLI

A single-file Python script in this repo. It's the easiest way
to use the API from a workstation: every verb maps 1-to-1 to an
HTTP call, error envelopes are unwrapped to human-readable
text, exit codes carry status information so shell scripts can
branch.

**Requirements**: Python 3.10 or later. **No third-party
packages needed** — the script is stdlib-only (`urllib`,
`http.client`, `json`, `argparse`, `os`, `sys`). If `python3`
finds a recent-enough interpreter, you're done.

**"Installation"**: there is none. The script lives at
`cli/sidecart.py` in this repo — clone the repo (or just
download that one file) and call it directly:

```sh
git clone https://github.com/sidecartridge/md-devops.git
cd md-devops
python3 cli/sidecart.py ping
```

If you prefer not to type `python3 cli/sidecart.py` every time,
make it executable and stick it on your `PATH`:

```sh
chmod +x cli/sidecart.py
ln -s "$(pwd)/cli/sidecart.py" /usr/local/bin/sidecart
sidecart ping
```

(The script's shebang is `#!/usr/bin/env python3`, so a symlink
or copy works the same as the `python3 …` form.)

**Configuring the host**. The CLI talks to `sidecart.local` by
default. Override that anywhere your mDNS doesn't reach:

```sh
# Per-invocation flag.
python3 cli/sidecart.py --host 192.168.1.42 ping
python3 cli/sidecart.py --host my-pico:8080 ping

# Or environment variable for a whole shell session.
export SIDECART_HOST=192.168.1.42
python3 cli/sidecart.py ping
```

Precedence: `--host` > `$SIDECART_HOST` > `sidecart.local`.

**Global flags** (apply to every subcommand):

| Flag | Effect |
| --- | --- |
| `--host HOST[:PORT]` | Override the device address (default `sidecart.local`). |
| `--json` | Print the raw JSON envelope on stdout instead of human-friendly text. Useful for scripting + piping into `jq`. |
| `-q` / `--quiet` | Silence successful-output text; errors still go to stderr. |
| `-h` / `--help` | Per-subcommand help (e.g. `sidecart gemdrive put --help`). |

**Exit codes** (so shell scripts can branch on category):

| Code | Meaning |
| --- | --- |
| `0` | Success. |
| `1` | Generic / unexpected error. |
| `2` | argparse usage error (bad flag, missing required arg). |
| `3` | Server returned `404`. |
| `4` | Server returned `409`. |
| `5` | Server returned `400` / `422` / other 4xx. |
| `6` | Server returned `503` (busy or SD not mounted). |
| `7` | Server returned 5xx other than `503`. |
| `8` | Network / DNS error (couldn't reach the host). |

**Driving the API directly without the CLI**. Two examples to
make the equivalence concrete:

```sh
# CLI form:
python3 cli/sidecart.py ping

# Direct HTTP equivalent:
curl http://sidecart.local/api/v1/ping
```

```sh
# CLI form (upload a file, overwriting if it exists):
python3 cli/sidecart.py gemdrive put GAME.TOS -f

# Direct HTTP equivalent:
curl --upload-file ./GAME.TOS \
     'http://sidecart.local/api/v1/gemdrive/files/GAME.TOS?overwrite=1'
```

Pick whichever fits your workflow. The next chapters show the
CLI form because it's terser, but every example has a `curl`
counterpart documented in [`docs/api.md`](docs/api.md).

## 🛜 First-contact: `ping`

Once the device has joined Wi-Fi (the API Endpoint section of
the menu shows a leased IP and the wifi icon is lit), the very
first thing to test is `ping` — it confirms the workstation can
reach the device at all and reports the firmware version + boot
uptime. No state is touched by `ping`; it's safe to run any
time.

```sh
$ python3 cli/sidecart.py ping
ok  version=v0.0.1dev  uptime=42s
```

```sh
$ python3 cli/sidecart.py --json ping
{"ok":true,"version":"v0.0.1dev","uptime_s":42}
```

```sh
$ curl http://sidecart.local/api/v1/ping
{ "ok": true, "version": "v0.0.1dev", "uptime_s": 42 }
```

If `ping` fails (`sidecart`: `EXIT_NETWORK = 8`; `curl`:
connection refused / DNS failure), the rest of the API is
unreachable too — fix Wi-Fi / mDNS first. Common causes:

- **mDNS not resolving** — try the literal IP shown on the
  setup-menu's API Endpoint line (`http://192.168.1.42/`).
  macOS resolves `.local` natively; Linux usually needs
  `avahi-daemon` running; Windows needs Bonjour Print Services
  or `nss-mdns`.
- **Wrong host** — override with the `--host` flag or the
  `SIDECART_HOST` env var:
  ```sh
  python3 cli/sidecart.py --host 192.168.1.42 ping
  SIDECART_HOST=192.168.1.42 python3 cli/sidecart.py ping
  ```
- **Different network segment** — the workstation has to be on
  the same LAN broadcast domain (mDNS doesn't cross routers).

Once `ping` works, every other CLI command works too — they all
talk to the same HTTP server.

## 🩺 Device health: `health`

`health` reads the device's own diagnostics, including on a `release`
build that has no console: free heap and its low point, how deep the
stack has gone, why the Pico last rebooted, and lost ROM3 samples or
debug bytes.

```sh
$ python3 cli/sidecart.py health
version         : v1.1.0
build           : c783b55 (release)
uptime          : 312 s
heap free       : 40984 / 49852 bytes
heap min free   : 27000 bytes
sbrk high-water : 23808 bytes
stack high-water: 3556 bytes, 16384 reserved, 16352 measured
code in RAM     : 33512 bytes
last reset      : power_on
crash count     : 0
watchdog        : on
rom3 overruns   : 0
debugcap dropped: 0
usbcdc dropped  : 0
```

See [`docs/api.md`](docs/api.md) for every field.

## 🖥️ Which Atari: `machine`

`machine` shows what the ST told the cartridge when it last booted: the
machine (from its `_MCH` cookie), the TOS version, its date, country and
PAL or NTSC, and the RAM.

```sh
$ python3 cli/sidecart.py machine
machine         : st (_MCH 0x00000000)
TOS             : 1.04 of 1989-04-06, country 3, PAL
phystop         : 0x100000, 1024 KB in the banks
screen          : 0x0F8000
```

After the Multi-device alone restarts (a new firmware, say), it says to
reset the ST first. `st` covers every machine without a cookie jar,
a Mega ST included. See [`docs/api.md`](docs/api.md) for the fields.

## 💾 GEMDRIVE commands — manage files and folders remotely

The Atari ST sees a microSD subdirectory as a TOS drive (default
`C:`, configurable from the setup menu). The `gemdrive`
subcommand on the workstation gives you full read/write access
to that same directory tree without ejecting the SD card —
useful for iterating on a `BUILD.PRG`, copying down assets the
ST has produced, or just keeping the contents in sync with a
project folder.

All paths are jailed under the `GEMDRIVE_FOLDER` aconfig
parameter (default `/devops`) — the API can never read or write
outside that root. FAT 8.3 names are enforced (stem ≤ 8 chars,
extension ≤ 3 chars, ASCII, no `*?/\:<>"|+,;=[]`); see
[`docs/api.md`](docs/api.md#conventions) for the full
constraints.

### `gemdrive volume` — disk capacity

```sh
$ python3 cli/sidecart.py gemdrive volume
free  : 1.0 GB
total : 8.0 GB
fs    : FAT32
```

### `gemdrive ls [PATH]` — list a folder

`PATH` defaults to `/`. Columns: name, size, is_dir, mtime.

```sh
$ python3 cli/sidecart.py gemdrive ls /
INVADERS.PRG  12345  -  2026-04-30T12:34:56
DATA          0      d  2026-04-29T08:00:00

$ python3 cli/sidecart.py gemdrive ls /DATA
SAVE.DAT      4096   -  2026-05-01T11:22:33

$ python3 cli/sidecart.py --json gemdrive ls /
{"ok":true,"path":"/","entries":[{"name":"INVADERS.PRG", …}], …}
```

### `gemdrive get REMOTE [LOCAL]` — download a file

`LOCAL` defaults to the basename of `REMOTE`. `-r/--resume`
sends a `Range:` header to continue a partial download.

```sh
$ python3 cli/sidecart.py gemdrive get GAME.TOS                  # → ./GAME.TOS
$ python3 cli/sidecart.py gemdrive get GAME.TOS local.tos        # custom local name
$ python3 cli/sidecart.py gemdrive get GAME.TOS -r               # resume after Ctrl-C
```

Progress prints to stderr (`123 KB / 4096 KB`); silence with
`-q`.

### `gemdrive put LOCAL [REMOTE]` — upload a file

`REMOTE` defaults to the basename of `LOCAL`. `-f/--force`
overwrites if the remote file exists; without it, an existing
target returns `409 conflict`.

```sh
$ python3 cli/sidecart.py gemdrive put GAME.TOS                  # → /GAME.TOS (fail if exists)
$ python3 cli/sidecart.py gemdrive put GAME.TOS -f               # overwrite
$ python3 cli/sidecart.py gemdrive put build/GAME.TOS /GAMES/ -f # different remote dir
```

One file can be up to 64 MB; the folder itself has no limit. While a
file is on its way, other uploads and downloads answer `503 busy`.
`Content-Length` is required;
`Transfer-Encoding: chunked` uploads are rejected.

### `gemdrive rm REMOTE` — delete a file

```sh
$ python3 cli/sidecart.py gemdrive rm STALE.TXT
ok
```

Deleting a directory through `rm` returns `404 is_directory`
with a hint to use `rmdir`. Files that the ST currently has
open (e.g. a TOS program reading from a save file) return
`409 conflict`.

### `gemdrive mv FROM TO` — rename / move a file

```sh
$ python3 cli/sidecart.py gemdrive mv OLD.TXT NEW.TXT
$ python3 cli/sidecart.py gemdrive mv /TMP/A.PRG /GAMES/A.PRG    # cross-folder
```

Both source and destination paths are jailed under
`GEMDRIVE_FOLDER` like every other API path — the API has no
notion of multiple drives, only the one emulated GEMDRIVE root.
The destination must not exist (no implicit overwrite —
`gemdrive rm` first if you need to replace).

### `gemdrive mkdir REMOTE` — create a folder

```sh
$ python3 cli/sidecart.py gemdrive mkdir /GAMES
$ python3 cli/sidecart.py gemdrive mkdir /GAMES/ARKANOID
```

Parent must exist. Folder name follows the same FAT 8.3 rules
as files (stem ≤ 8 chars, no extension typically, ASCII).

### `gemdrive rmdir REMOTE` — delete an empty folder

```sh
$ python3 cli/sidecart.py gemdrive rmdir /GAMES/EMPTY
```

Refuses non-empty folders with `409 conflict` — `gemdrive ls`
to inspect, `gemdrive rm` each file first.

### `gemdrive mvdir FROM TO` — rename / move a folder

```sh
$ python3 cli/sidecart.py gemdrive mvdir OLDNAME NEWNAME
$ python3 cli/sidecart.py gemdrive mvdir /TMP/STAGE /GAMES/STAGE  # move sub-tree
```

Refuses moving a folder into one of its own descendants
(`422 unprocessable`).

### Putting it together — a typical edit-build-test cycle

```sh
# Build on the workstation, push, run, watch the result.
make game.tos
python3 cli/sidecart.py gemdrive put game.tos /GAMES/ -f
python3 cli/sidecart.py runner run /GAMES/game.tos
python3 cli/sidecart.py runner status        # check exit code
```

Full HTTP / `curl` reference + every error code lives in
[`docs/api.md`](docs/api.md). The HTTP API has **no
authentication** — treat the network it's reachable on as
trusted; don't expose it past your LAN.

## Runner mode

Runner mode is the foreground execution path the firmware ships
with. The user picks `[U]` at the setup menu to launch it; the
m68k Runner stays in a poll loop waiting for commands from the
RP, while GEMDRIVE keeps servicing TOS file I/O so launched
programs can use the emulated drive normally. The same commands
work from the GEM desktop when `[G]` starts with the GEMDRIVE Runner
on; see [GEMDRIVE Runner](#gemdrive-runner--runner-commands-from-the-gem-desktop).

The Runner exposes its own subset of the HTTP API
(`/api/v1/runner/*`) and CLI (`sidecart runner …`) for
cold-resetting the ST, executing programs, navigating the cwd,
switching screen resolutions, and reading a live system-memory
snapshot. See [`docs/api.md`](docs/api.md) for the full reference
(curl + sidecart examples for every endpoint).

The surface splits into three behavioural buckets:

- **Status reads** — `runner status` and `runner adv status`.
  Pure RP-side state: they always succeed (200 OK) with the
  current `active` flag. They never block, never need the m68k
  to reply, and never error on inactive Runner — they just
  report `active : no`.
- **Foreground commands** — `runner cd` / `res` / `meminfo` /
  `run` / `load` / `exec` / `unload`. These speak to the m68k
  Runner poll loop, or with the GEMDRIVE Runner to `DEVOPS.ACC`.
  They return `409 runner_inactive` if the Runner isn't running,
  and `503 busy` if another foreground command is already in
  flight. Cannot reach a wedged ST.
- **VBL-driven commands** — `runner reset` plus the entire
  `runner adv` family (`jump` / `load` / `meminfo`). These
  ride the m68k's VBL ISR (`$70`, or `$400` if you switched
  `ADV_HOOK_VECTOR` to `etv_timer`), so they keep working even
  when the foreground poll loop is wedged (infinite loops,
  bombs already painted, traps disabled). **None gate on the
  busy lock.** `runner adv jump` and `runner adv load`
  additionally require the VBL hook specifically (`409
  wrong_hook` otherwise); `reset` and `adv meminfo` work on
  either vector.

Note that `runner reset` lives at `/api/v1/runner/reset` (no
`/adv/`) for historical reasons but mechanically belongs in the
VBL bucket — it was deliberately wired to the VBL ISR rather
than the foreground poll loop so it can escape wedged programs.

### `runner status` — show Runner state

```sh
$ python3 cli/sidecart.py runner status
active   : true
busy     : no
cwd      : /GAMES
last     : RUN /GAMES/INVADERS.PRG (exit=0)
loaded   : basepage 0x00078000
```

If Runner mode hasn't been entered yet, prints
`Runner is not active. Boot via [U], or [G] with the GEMDRIVE Runner on.` and exits
0. `--json` returns the full envelope (`last_command` /
`last_path` / `last_exit_code` / `last_cd_errno` /
`last_res_errno` / `loaded_basepage` / `last_load_errno`).

### `runner reset` — cold-reset the Atari ST

```sh
$ python3 cli/sidecart.py runner reset
ok  RESET sent
```

Fire-and-forget (HTTP `202`). Rides the VBL ISR — fires
`RUNNER_ADV_CMD_RESET`, the m68k's hook sees it from inside the
ISR and jumps through the reset vector at `$4.w`. That's why it
works against wedged programs the foreground commands can't
reach, and why it doesn't gate on the busy lock.

The ST reboots into Runner mode again — the firmware-mode
commit lives on the Pico, not on the ST, so a soft reset
re-enters whatever mode was active. You only get back to the
setup menu by power-cycling the ST **and** hard-resetting the
Pico (or re-flashing it).

### `runner cd PATH` — change the Runner's cwd

```sh
$ python3 cli/sidecart.py runner cd /GAMES/ARKANOID
ok  CD /GAMES/ARKANOID sent

$ python3 cli/sidecart.py runner status
…
cwd      : /GAMES/ARKANOID
last     : CD /GAMES/ARKANOID (errno=0)
```

GEMDOS `Dsetpath` under the hood. Path is jailed under
`GEMDRIVE_FOLDER`. Fire-and-forget (HTTP `202`); the result
errno is reported back on the next `runner status`.

### `runner res low|med` — change ST screen rez

```sh
$ python3 cli/sidecart.py runner res low
ok  RES low sent

$ python3 cli/sidecart.py runner res med
ok  RES med sent
```

XBIOS `Setscreen` under the hood. Only `low` (16 colours,
320×200) and `med` (4 colours, 640×200) are accepted; high-rez
mono is implicit on a mono monitor and not exposed by this
verb.

### `runner meminfo` — system memory snapshot

```sh
$ python3 cli/sidecart.py runner meminfo
membottom [$432]  : 0x00006A04
memtop    [$436]  : 0x00080000
phystop   [$42E]  : 0x00080000
screenmem [$44E]  : 0x00078000
basepage  [_run]  : 0x00078000
bank 0    [$FF8001 nibble] : 512 KB
bank 1    [$FF8001 nibble] : 0 KB
total RAM         : 512 KB
```

Synchronous — the m68k Runner reads the sysvars within one
vsync and returns. Use it for "is this a 0.5 MB or 4 MB ST"
diagnostics, basepage debugging, and screen-base spotting. If
the foreground poll loop is wedged (a launched program froze
the ST), use `runner adv meminfo` instead — same fields, but
read from inside the VBL ISR.

### `runner run REMOTE [args…]` — Pexec(0) load + go

```sh
$ python3 cli/sidecart.py runner run /HELLODBG.TOS
ok  EXECUTE /HELLODBG.TOS sent

$ python3 cli/sidecart.py runner run /TOOLS/CFG.PRG -v --debug
ok  EXECUTE /TOOLS/CFG.PRG sent
```

GEMDOS `Pexec(0)` (load + go + free) under the hood —
identical to typing the program's name on the GEMDOS prompt.
Fire-and-forget (HTTP `202`); the program runs to completion
and `runner status` shows the exit code afterwards. The
command line is captured verbatim — leading dashes are fine,
no `--` separator needed.

### `runner load` / `runner exec` / `runner unload` — Pexec(3)/(4) lifecycle

For interactive-debugger-style workflows, the firmware splits
GEMDOS Pexec mode 0 into three separate verbs so a program can
be loaded once and re-executed many times before its memory is
released.

```sh
$ python3 cli/sidecart.py runner load /HELLODBG.TOS
ok  LOAD /HELLODBG.TOS → basepage 0x00078000

$ python3 cli/sidecart.py runner exec
ok  EXEC sent

$ python3 cli/sidecart.py runner exec       # re-exec on the same loaded program
ok  EXEC sent

$ python3 cli/sidecart.py runner unload
ok  UNLOAD basepage 0x00078000
```

`runner load` is **synchronous** (Pexec mode 3, ≤ 10 s) — it
returns the basepage on success, `409 program_already_loaded`
if a program is still loaded, or `422 pexec_failed` with the
GEMDOS errno if the load itself fails. `runner exec` is
**fire-and-forget** (Pexec mode 4); Pexec(4) deliberately
doesn't auto-free, so re-exec works against the same basepage.
`runner unload` is synchronous (`Mfree(basepage)`, ≤ 5 s) and
required to release the memory — it's never implicit on
disconnect or reset.

See [`docs/api.md`](docs/api.md#pexec-lifecycle-load--exec--unload)
for the full mode-by-mode mapping and error envelope.

### Advanced Runner — out-of-band VBL surface

The Advanced Runner ISR keeps working even when a launched
program has wedged the foreground Runner poll loop. The hook
vector is the `[V]` setting on the setup menu — see *Picking
a hook vector* in the setup-menu chapter for the full
trade-off between `vbl ($70)` and `etv_timer ($400)`. The
short version, here:

| Verb                | `vbl ($70)` | `etv_timer ($400)` |
| ------------------- | ----------- | ------------------ |
| `runner adv status` | ✅           | ✅                  |
| `runner adv meminfo`| ✅           | ✅                  |
| `runner reset`      | ✅           | ✅                  |
| `runner adv jump`   | ✅           | ❌ `409 wrong_hook` |
| `runner adv load`   | ✅           | ❌ `409 wrong_hook` |

`adv jump` and `adv load` patch the saved PC on the supervisor
stack so the ISR's `rte` resumes at a new address. That's only
safe on `$70`, where the trap-frame layout is the standard m68k
exception frame. On `$400` we run from inside TOS' VBL handler
chain past the MFP scratch area, which is not stable across
TOS versions, so those two verbs refuse.

#### `runner adv status` — hook installation state

```sh
$ python3 cli/sidecart.py runner adv status
runner active : yes
hook vector   : installed (vbl @ $70)
```

Reports whether Runner mode is active **and** whether the ISR
has actually registered itself. A "yes / not installed"
pairing means the m68k installer crashed before reaching
`Setexc`; a "no" first line means Runner mode never started.

#### `runner adv meminfo` — sysvar snapshot from inside the VBL ISR

```sh
$ python3 cli/sidecart.py runner adv meminfo
membottom [$432]  : 0x00006A04
memtop    [$436]  : 0x00080000
phystop   [$42E]  : 0x00080000
screenmem [$44E]  : 0x00078000
basepage  [_run]  : 0x00078000
bank 0    [$FF8001 nibble] : 512 KB
bank 1    [$FF8001 nibble] : 0 KB
total RAM         : 512 KB
```

Same fields and same printout as `runner meminfo`, but
serviced from inside the VBL ISR — works against wedged
programs the foreground meminfo can't reach. Reach for this
when `runner meminfo` hangs.

#### `runner adv jump ADDR` — patch the VBL `rte` PC

```sh
$ python3 cli/sidecart.py runner adv jump 0xFA1C00
ok  ADV JUMP 0xFA1C00 sent (VBL ISR rte)

$ python3 cli/sidecart.py runner adv jump '$78000'   # legacy hex — single-quote in the shell
$ python3 cli/sidecart.py runner adv jump 491520     # decimal also accepted
```

Patches the saved program counter on the VBL ISR's stack so
the `rte` resumes at `ADDR` instead of returning to whatever
the ST was running. Fire-and-forget (HTTP `202`). `ADDR` must
be even and within 24 bits. `0xhex`, `$hex`, and decimal are
all accepted; single-quote `$hex` in your shell or it will be
eaten as a variable reference. Prefer `0xhex` in scripts.

Combine with `runner adv load` to drop a binary into RAM and
jump straight into it, no Pexec, no GEMDOS:

```sh
$ python3 cli/sidecart.py runner adv load ./kernel.bin 0x78000
$ python3 cli/sidecart.py runner adv jump 0x78000
```

#### `runner adv load LOCAL ADDR [SIZE]` — stream a workstation file into m68k RAM

```sh
$ python3 cli/sidecart.py runner adv load ./payload.bin 0x78000
ok  ADV LOAD ./payload.bin → 0x78000 (32768 bytes)

$ python3 cli/sidecart.py runner adv load ./big.bin 0x78000 0x4000   # cap to 16 KB
ok  ADV LOAD ./big.bin → 0x78000 (16384 bytes)
```

Synchronous — the workstation file is chunked through
`APP_FREE` 8 KB at a time. `ADDR` must be even, ≥ `0x800`
(out of the system reserve), and fit below `phystop` (use
`runner adv meminfo` to confirm). The optional `SIZE` cap
(`0xhex` / `$hex` / decimal) truncates the upload — useful
when `LOCAL` has a header you don't want landing on the ST.
Same shell-quoting rule as `adv jump`.

### GEMDRIVE Runner — Runner commands from the GEM desktop

Contributed by Neil Rackett ([@neilrackett](https://github.com/neilrackett), #20).

> Tested on a Mega STE with TOS 2.06, with and without an ACSI2STM
> hard disk, and with TOS 1.62 (where it reports itself as an STE);
> on a Mega ST with TOS 1.04 and 2.06; and in Hatari with TOS 1.00
> to 2.06 and EmuTOS.

`[U]` runs the Runner from the cartridge's boot hook, before the
AUTO folder, the desk accessories and GEM have loaded, so a program
it launches finds none of them — no driver from the AUTO folder (an
Xpad provider, say), and on TOS 1.0x no cookie jar. `[G]` with the
GEMDRIVE Runner on installs GEMDRIVE and the Runner's interrupt hook,
then lets the ST boot on to the desktop as usual. The foreground
commands are served from there by a desk accessory, `DEVOPS.ACC`.
The code and the API call this TSR mode.

The GEMDRIVE Runner is on unless you turn it off: `Ru[n]ner` in the
GEMDRIVE section of the setup menu shows it, and `[N]` toggles it.
With it off, `[G]` is plain GEMDRIVE: no accessory, no interrupt
hook, no Runner. It also deletes `DEVOPS.ACC` from the root of the
GEMDRIVE folder, so GEM does not load an accessory with nothing to
serve. The name is the firmware's: with the Runner on, `[G]` replaces
any `DEVOPS.ACC` there that differs from its own.

Press `[G]` at the setup menu. The firmware carries the accessory
it was built with and writes it to the root of the GEMDRIVE folder
first, unless an identical copy is already there, so it always
matches the firmware. Once GEM has started it, `runner status` shows
it:

```
active   : true
mode     : GEMDRIVE Runner (DEVOPS.ACC loaded)
```

On the ST, the accessory adds **DevOps Runner** to the Desk menu. It
opens an alert with the Runner's current directory and the last
command the accessory ran, with its exit code or result.

The accessory only runs when GEM gives it a turn, so its commands
wait while the desktop is busy: while this alert or any other dialog
is open, a menu is pulled down, or something is being dragged.
`runner status` shows `busy` until then. `load` and `unload` give up
after their timeout and are withdrawn, so they do not run later; `run`,
`exec` and `cd` wait as long as it takes. `runner meminfo`,
`runner reset` and the `adv` commands come from the interrupt hook and
are not held up.

With GEMDRIVE as `C:`, GEM starts the accessory from `C:\`, whether
or not there is another hard disk. With another drive letter, `[G]`
still writes `DEVOPS.ACC` to the root of the GEMDRIVE folder: copy it
from there to the root of your boot drive. Until you do, you get plain
GEMDRIVE plus `runner reset`, `runner meminfo` and the `runner adv`
commands.

TOS runs the AUTO folder from the boot drive. With GEMDRIVE as `C:`
and no other hard disk, that is `C:`, so AUTO programs go in an
`AUTO` folder inside the GEMDRIVE folder. A hard-disk driver that
loads after the cartridge can take the boot drive for its own first
drive: with an ACSI2STM, which moves itself to `D:`, TOS runs
`D:\AUTO` instead, so AUTO programs go there.

| Command | With the GEMDRIVE Runner |
| --- | --- |
| `runner run` / `load` / `exec` / `unload` / `cd` | Served by `DEVOPS.ACC`. `409 accessory_not_loaded` until it has started. |
| `runner meminfo` | Answered by the interrupt hook, as `runner adv meminfo` is. |
| `runner reset`, `runner adv …` | Unchanged. After a reset the ST boots back into GEMDRIVE with the Runner; wait for `DEVOPS.ACC loaded` again before the next foreground command. |
| `runner res` | `409 unsupported_in_tsr` — changing the resolution under GEM would leave the desktop drawn for the old one. |

To launch a program the accessory does what the desktop does for a
TOS program: it locks the screen, hides the mouse and clears the
screen. When the program exits it puts back the resolution, screen
address and palette and has the desktop redraw itself. Its
`[RUN  ]` / `[EXIT n]` trace lines go to the
[debug stream](#debug-traces) — `sidecart debug tail` or the USB
serial port — rather than the screen.

Limits:

- **Plain TOS programs only** — `.TOS`, `.TTP`, games, demos, and
  `.PRG` files that don't use GEM. On single-tasking TOS a GEM
  program started from an accessory would run inside the
  accessory's AES slot.
- **The accessory only runs while the foreground program waits for
  GEM events.** While a program it launched is running, only the
  interrupt-hook commands work: `runner reset` and
  `runner adv meminfo` / `jump` / `load`.
- **It shares the desktop's process**, so the desktop can change the
  current directory between commands. The accessory keeps the
  Runner's own and sets it again before every command.

## Debug traces

The firmware exposes a lightweight debug-byte capture surface
that the Atari ST (and any TOS / PRG it runs) can write to with
a single cartridge cycle per byte, and that workstations can
consume over either HTTP or USB. Public m68k ABI: every read in
`$FBFC00..$FBFDFF` latches address lines A8..A1 as one byte into
the debug ring; the 8-bit data result is undefined and MUST be
discarded.

> **Programs written before v1.2.1** read at `$FBFF00 + c`. That
> still works, but on a Mega STE with its cache on, and on a 68030,
> the lowest bit of every byte is lost (`A` arrives as `@`). The
> form below works on every machine, and needs v1.2.1 or later.

> **Power-up ordering when debugging via USB.** If the Pico is
> powered through its own USB cable (e.g. plugged into your
> workstation for `sidecart debug tail` over CDC, or for serial
> DPRINTF), it boots *before* the Atari ST. Two side effects:
> 1. The setup-menu countdown starts running with no ST
>    attached, and once it elapses (~20 s by default) the
>    firmware auto-commits the mode launched last (Runner until
>    you first use `[G]`). When you subsequently power the ST,
>    it sees the cartridge already in that mode and skips the
>    menu — you never get a chance to press `[U]` / `[G]`.
> 2. Any Runner state the Pico accumulated before the ST booted
>    (a previously-loaded program, a stale cwd, etc.) survives
>    into the new ST session — the Pico has no way to detect
>    a fresh ST cold reset until GEMDRIVE HELLO arrives.
>
> If you want the menu countdown to run while you watch it,
> press a key on the ST keyboard before the timer expires
> (any key halts the countdown), or power the cartridge slot
> first and add the USB cable after the ST is up. Stopping the
> countdown also lets you observe the menu live-state (USB CDC
> attached/disconnected line, etc.) before committing to a
> mode.

**Emit one byte, C**:

```c
#define DEBUG_BASE 0xFBFC00UL
(void)*(volatile char *)(DEBUG_BASE + 2 * c);   // emit byte c
```

**Emit one byte, m68k assembly** (Motorola syntax — `vasm` /
`stcmd`):

```asm
DEBUG_BASE  equ $FBFC00

; In:  d0.b = byte to emit
; Out: -
; Trashes: d1, a0
            lea     DEBUG_BASE,a0
            moveq   #0,d1              ; zero-extend the byte → d1.w
            move.b  d0,d1
            add.w   d1,d1              ; 2 * c
            tst.b   (a0,d1.w)          ; emit; read result discarded
```

**Dump a NUL-terminated string, C**:

```c
#define DEBUG_BASE 0xFBFC00UL

static void debug_putc(unsigned char c) {
  (void)*(volatile char *)(DEBUG_BASE + 2 * c);
}
static void debug_puts(const char *s) {
  while (*s) debug_putc((unsigned char)*s++);
}

debug_puts("Hello, world!\n");
```

**Dump a NUL-terminated string, m68k assembly**:

```asm
DEBUG_BASE  equ $FBFC00

; In:  a1 = pointer to NUL-terminated string
; Trashes: d0, a0
debug_puts:
            lea     DEBUG_BASE,a0
.loop:      moveq   #0,d0              ; zero-extend so d0.w is clean
            move.b  (a1)+,d0           ; load byte; sets Z if NUL
            beq.s   .done
            add.w   d0,d0              ; 2 * c
            tst.b   (a0,d0.w)          ; emit
            bra.s   .loop
.done:      rts

; Call site:
            lea     msg,a1
            bsr     debug_puts
            ...

msg:        dc.b    'Hello, world!',$0A,0
            even
```

Two transports run side-by-side; pick whichever fits your dev
setup, or use both at once. The ring fans out internally, so
each consumer sees every byte independently.

### `debug status` — diagnostics envelope

```sh
$ python3 cli/sidecart.py debug status
firmware_mode  : yes
ring           : 0 / 1024 bytes
bytes_dropped  : 0
usbcdc_attached: yes
usbcdc_dropped : 0
```

`firmware_mode` flips to `yes` once the user has committed a
mode at the menu (`[U]` or `[G]`) — the capture is
gated on this so menu activity never pollutes the stream.
`ring used / capacity` is the snapshot fill of the in-RAM
debug ring at the moment of the request. `bytes_dropped` and
`usbcdc_dropped` count bytes the firmware had to discard
because the ring or the USB CDC tx queue was full — non-zero
values mean the consumer side isn't draining fast enough (a
slow `tail` reader, a USB serial terminal that isn't open).
`--json` returns the raw envelope.

### `debug tail` — live byte stream over HTTP

```sh
$ python3 cli/sidecart.py debug tail
Hello, world!
Hello, world!
…
^C
```

Long-poll over HTTP (chunked transfer encoding); the bytes
the m68k emits to `$FBFC00..$FBFDFF` arrive on stdout as if
they came off a serial port. Runs until you Ctrl-C, the
device reboots, or the network drops. No USB cable required —
this is the path you want when running across the room or
behind a docking station that owns the Pico's only USB port.
Pipe through `tee` to capture as well as watch:

```sh
$ python3 cli/sidecart.py debug tail | tee debug.log
```

### USB CDC — same stream, no network

When the Pico is plugged into the workstation by USB, a CDC
device shows up alongside the bus-emulation traffic and
streams the exact same byte ring. There's no CLI verb — use
any serial terminal:

```sh
screen /dev/tty.usbmodem*  115200          # macOS — baud is cosmetic
# or:  picocom, minicom, miniterm, etc.
```

You can run `debug tail` and a serial terminal at the same
time and both will see every byte. `debug status` reports
whether a CDC client is currently `usbcdc_attached`.

### End-to-end smoke

A tiny m68k test program at `target/atarist/test/hello-debug/`
verifies the path:

```sh
target/atarist/test/hello-debug/build.sh
python3 cli/sidecart.py gemdrive put target/atarist/test/hello-debug/dist/HELLODBG.TOS /
python3 cli/sidecart.py runner run /HELLODBG.TOS
# → "Hello, world!\n" × 1000 appears on whichever transport you're watching.
```

Full endpoint reference + multi-consumer model is in
[`docs/api.md`](docs/api.md#debug-traces).

## rom4 area

Contributed by Neil Rackett ([@neilrackett](https://github.com/neilrackett), #20).

The other direction from debug traces: 1 KB of the cartridge
window (`$FA8B00`–`$FA8EFF`) that the workstation writes and any
program on the ST reads, whatever mode the firmware is in. DevOps
gives the bytes no meaning; what they say is up to the program.
They are zeroed when the Pico boots, survive an ST reset, and are
lost when the Pico resets.

Programs find the area through shared variable 20 at `$FA2860`:
the long there is `'R4A1'` when the area exists, and the next two
longs are its address and size. Read it in C or assembly as shown
in [`docs/api.md`](docs/api.md#rom4-area); the ST cannot write
it.

```sh
$ python3 cli/sidecart.py rom4 info
address: $FA8B00
size   : 1024 bytes
magic  : $52344131 ('R4A1')

$ python3 cli/sidecart.py rom4 write 0x10 01 02 03
ok  3 bytes at offset 16 ($010)

$ python3 cli/sidecart.py rom4 write 0 -f params.bin
$ python3 cli/sidecart.py rom4 read            # hex dump
$ python3 cli/sidecart.py rom4 read -o rom4.bin
```

Offsets are relative to the area (`0`–`1023`). Each 16-bit word
changes in one store, so the ST never reads half of one, but a
longer write can be seen part done; `PUT /api/v1/rom4` without an
offset takes several ranges in one request, written in order, for
programs that flip a flag after filling a buffer.
`target/atarist/test/rom4/` builds `ROM4CHK.TOS`, which shows the
first 32 bytes of the area and sends them to the debug stream.

## Project internals

This section documents the on-cartridge memory map and module
layout for contributors and ST programmers writing apps that
talk to md-devops directly. End users running the firmware
don't need any of this.

### Shared 64 KB region layout

The cartridge presents a 64 KB window at m68k `$FA0000`–`$FAFFFF`,
mirrored at RP `0x20030000`. Layout:

- The cartridge image (m68k header + code) lives in the first
  **10 KB** (`$FA0000`–`$FA27FF`). `target/atarist/build.sh`
  enforces this with a hard size check on `BOOT.BIN`.
- A small fixed-offset metadata block (`CMD_MAGIC_SENTINEL`,
  `RANDOM_TOKEN`, `RANDOM_TOKEN_SEED`, 60 × 4-byte indexed
  shared variables) sits at `$FA2800`.
- The **`APP_FREE`** arena (~46 KB at `$FA2B00`) is the
  contiguous space the app uses for its own buffers. The 1 KB
  **rom4 area** at `$FA8B00` is part of it.
- The **framebuffer** (8000 B for 320×200 monochrome) sits at
  the very top of the region (`$FAE0C0`), so an overrun walks
  off the end of the 64 KB window instead of corrupting the
  metadata block.

Both sides derive every offset symbolically from the constants
in `rp/src/include/chandler.h` (RP-side) and
`target/atarist/src/main.s` (m68k side). Apps must never
hard-code an address inside the region — always reference the
named offset/symbol so the layout stays the single source of
truth.

See `programming.md` for the full table and budget rules.

### Cartridge code layout

The cartridge image is split via `target/atarist/src/devops.ld`
into three sections:

- `main.s` at offset `0x0000` (`$FA0000`, 2 KB) — boot,
  dispatch, terminal.
- `gemdrive.s` at offset `0x0800` (`$FA0800`, 5 KB) — GEMDOS
  hooks + protocol blob (relocated to RAM at boot).
- `runner.s` at offset `0x1C00` (`$FA1C00`, 3 KB) — Runner
  foreground loop.

`main.s`'s `check_commands` dispatch reads the cartridge
sentinel and hands control to the right blob: `CMD_START = 4`
jumps into `GEMDRIVE_BLOB+4` (diagnostic + memtop verify), and
`CMD_START_RUNNER = 5` jumps into `RUNNER_BLOB` (the Runner's
poll loop). `CMD_START_TSR = 6`, which `[G]` sends when the GEMDRIVE
Runner is on, calls `RUNNER_BLOB` with the
command still in `d6`, so the Runner installs its interrupt hook
and returns, then goes through `GEMDRIVE_BLOB+4` back to TOS, which
boots on. Adding a new module follows the same pattern: place
a new `.text_<name>` section in `devops.ld`, mirror the offset
with an `equ` in `main.s`, and add the `.o` target to
`target/atarist/Makefile`.

Both `gemdrive.s` and `runner.s` are 100 % relocatable and
self-contained — they include `inc/sidecart_macros.s` and
`inc/sidecart_functions.s` privately so the protocol `bsr`'s
resolve locally inside their own object files. No `xref` /
`xdef` cross-module references; no `jsr` / `jmp` to
outside-module symbols (except the entry-point `jmp` from
`main.s`'s dispatch). See `CLAUDE.md` for the full editing
guardrails.

`devops_acc.s` is not part of the cartridge image: it builds
`DEVOPS.ACC`, the GEMDRIVE Runner's desk accessory, an ordinary TOS
executable that GEM loads and relocates. It shares the protocol
includes and the Runner's command codes.

### Building from source

The full build (m68k cartridge image + RP firmware UF2) is
driven by `./build.sh <board_type> <build_type> <APP_UUID>`
from the repo root. See
<https://docs.sidecartridge.com/sidecartridge-multidevice/programming/>
for toolchain prerequisites (ARM GNU 14.2 toolchain,
`atarist-toolkit-docker` for the m68k side) and
`programming.md` / `CLAUDE.md` for the iteration playbook.

For m68k-only changes, run `target/atarist/build.sh` directly —
it enforces the 10 KB `BOOT.BIN` cap and is much faster than
the top-level build (which also re-pins SDK submodules and
recompiles the entire RP firmware).

### Running it in Hatari, without the hardware

[EmuMD](https://github.com/neilrackett/emumd) builds the firmware's
own C code for your computer and runs it in its fork of Hatari,
with a Multi-device on the cartridge port and a folder as the
microSD card. GEMDRIVE, the Runner, the setup menu and the HTTP API
(with `sidecart.py`) all work there, on an ST, an STE and a Mega
STE: `tools/dev/emu_check.py` boots all three and checks them.
Timing, USB and the radio still need the device. See
[`emu/README.md`](emu/README.md) for the set-up.

## Credits

DevOps is written by Diego Parrilla ([SidecarTridge](https://sidecartridge.com)), with:

- **Neil Rackett** ([@neilrackett](https://github.com/neilrackett)): the GEMDRIVE
  Runner and its desk accessory `DEVOPS.ACC`, the rom4 area, the boot countdown
  that remembers your choice, SELECT at power-on to the Booster, the Mega STE's
  cache handling, the AUTO folder from GEMDRIVE, `QUESTION.TOS` and `ROM4CHK.TOS`,
  and many GEMDRIVE fixes (v1.2.0, #20), and the setup menu that a Falcon and a
  TT can show (v1.2.2, from his change for the app template). He also wrote
  [EmuMD](https://github.com/neilrackett/emumd) and its
  [Hatari fork](https://github.com/neilrackett/hatari), on which DevOps's
  emulator checks and unit tests run.
- **theimann** ([@theimann](https://github.com/theimann)): found and diagnosed
  GEMDRIVE's `Fseek` (#19), odd-sized read (#21) and long read (#22) bugs, found
  and measured the bytes changed on the way to the cartridge by a Mega STE's
  cache and by a Falcon's 68030 (#55), and reported the 4 MB limit on uploads
  (#56).
- **darrenbirks** ([@darrenbirks](https://github.com/darrenbirks)): reported the
  wrong amount of memory on an ST with 512 KB (#57).
- **p0b-UK** ([@p0b-UK](https://github.com/p0b-UK)): confirmed theimann's three
  GEMDRIVE bugs on an STE with TOS 1.62.

DevOps is built on:

- the [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) and
  [pico-extras](https://github.com/raspberrypi/pico-extras), with lwIP and the
  CYW43 driver they bring;
- Carl Kugler's [no-OS-FatFS-SD-SDIO-SPI-RPi-Pico](https://github.com/carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico),
  with ChaN's [FatFs](http://elm-chan.org/fsw/ff/);
- Oliver Kraus's [u8g2](https://github.com/olikraus/u8g2), for the setup screen;
- [md-drives-emulator](https://github.com/sidecartridge/md-drives-emulator), whose
  GEMDRIVE code DevOps shares, and its FSTESTS;
- [Hatari](https://www.hatari-emu.org), through EmuMD, and
  [libcmini](https://github.com/freemint/libcmini) in
  [atarist-toolkit-docker](https://github.com/sidecartridge/atarist-toolkit-docker),
  for the ST test programs.

## License

The source code of the project is licensed under the GNU
General Public License v3.0. The full license is accessible in
the [LICENSE](LICENSE) file.
