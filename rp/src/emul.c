/**
 * File: emul.c
 * Author: Diego Parrilla Santamaría
 * Date: February 2025, February 2026
 * Copyright: 2025-2026 - GOODDATA LABS
 * Description: Template code for the core emulation
 */

#include "emul.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// inclusw in the C file to avoid multiple definitions
#include "aconfig.h"
#include "chandler.h"
#include "commemul.h"
#include "constants.h"
#include "debug.h"
#include "devhooks.h"
#include "display.h"
#include "display_term.h"
#include "ff.h"
#include "gconfig.h"
#include "gemdrive.h"
#include "health.h"
#include "http_server.h"
#include "memfunc.h"
#include "runner.h"
#include "network.h"
#include "pico/stdlib.h"
#include "reset.h"
#include "rom4.h"
#include "romemul.h"
#include "sdcard.h"
#include "select.h"
#include "target_firmware.h"  // Include the target firmware binary
#include "term.h"
#include "usbcdc.h"

// Main-loop tick. Drives chandler_loop +
// usbcdc_drain at ~100 Hz so chandler can drain the 4096-sample
// commemul ring (~4 ms wrap at full m68k emit rate) with 10×
// headroom, and so CDC bytes appear on the workstation with
// minimal latency. Lower than this gets into busy-loop
// territory; higher and we re-introduce the visibility / drop
// problems that motivated the optimization work. Moving
// chandler + tud_task + usbcdc_drain to core 1 is the next step
// if 100 Hz ever proves insufficient; it has not been needed.
// Main loop cadence. NETWORK_CONNECT_POLL_MS (network.h) must match: the
// blocking connect loop stands in for this loop while it runs.
#define SLEEP_LOOP_MS 10

// How long the reset command is held. The ST reads the sentinel once per pass of
// its menu loop, which draws the whole screen: several frames on an 8 MHz ST.
#define SENTINEL_HOLD_MS 500

enum {
  APP_MODE_SETUP = 255  // Setup
};

// Command handlers
static void cmdGemdrive(const char *arg);
static void cmdBooster(const char *arg);
static void cmdGemdriveFolder(const char *arg);
static void cmdGemdriveDrive(const char *arg);
static void cmdGemdriveRelocAddr(const char *arg);
static void cmdGemdriveMemtop(const char *arg);
static void cmdAdvHookVector(const char *arg);
static void cmdRunner(const char *arg);
static void cmdGemdriveRunner(const char *arg);
static void cmdMenu(const char *arg);
static void clearLaunchBlock(void);

// Command table. Every key here corresponds to a label on the on-screen
// setup menu — keys that aren't advertised in the UI used to live here
// too (m, ?, print, save, erase, get, put_*) but were retired to avoid
// fat-finger / terminal-noise hazards.
static const Command commands[] = {
    {"g", cmdGemdrive},
    {"x", cmdBooster},
    {"o", cmdGemdriveFolder},
    {"d", cmdGemdriveDrive},
    {"r", cmdGemdriveRelocAddr},
    {"t", cmdGemdriveMemtop},
    {"v", cmdAdvHookVector},
    {"u", cmdRunner},
    {"n", cmdGemdriveRunner},
    {"m", cmdMenu},  // ESC: term.c sends it
    {" ", cmdMenu},  // "Press SPACE to continue"
};

// Number of commands in the table
static const size_t numCommands = sizeof(commands) / sizeof(commands[0]);

// Keep active loop or exit
static bool keepActive = true;
static bool menuScreenActive = false;

// cached "USB CDC attached" state from the last
// menu paint. -1 means "not yet rendered this menu session";
// any 0/1 transition triggers refreshUsbCdcLine() to overdraw
// the status line in place. Lives at module scope because both
// menu() (initial paint) and the main loop (live refresh) touch
// it. Fixed cursor row so the overdraw doesn't have to walk the
// terminal state.
#define MENU_USBCDC_ROW 18
// The other section headers. The dividers and status icons are placed from
// these rows, so a new menu row only moves the numbers below it, here.
#define MENU_GEMDRIVE_ROW 2
#define MENU_ADV_ROW 11
#define MENU_API_ROW 14
// Phystop and Screenmem value rows (inside the GEMDRIVE block,
// under Mem[t]op and Ru[n]ner). menu() always paints placeholders at
// these rows so the layout below stays fixed even before the m68k HELLO
// has landed; refreshPhystopLine() / refreshScreenmemLine() overdraw
// once HELLO arrives.
#define MENU_RELOC_ROW     5
#define MENU_PHYSTOP_ROW   8
#define MENU_SCREENMEM_ROW 9

// Forward decls — both refresh helpers are defined further down
// (next to refreshUsbCdcLine), but emul_onGemdriveHello (above the
// definition) needs to call them as the m68k HELLO arrives so the
// menu's "(waiting...)" placeholders update immediately.
static void refreshPhystopLine(void);
static void refreshScreenmemLine(void);
static void refreshRelocLine(void);
static int g_menuLastUsbCdcAttached = -1;

// Runner state owned RP-side (the m68k can't write to the cartridge
// address space — read-only ROM emulation — so any handshake from
// the Runner has to live in RP RAM). cmdRunner flips active when
// the user picks [U] at boot; per-command handlers update
// last_command + timestamps; the runner_command_cb chandler hook
// records exit codes when the m68k Runner reports DONE_EXECUTE.
// GET /api/v1/runner surfaces this struct.
//
// Once active is set it stays set for the lifetime of the RP power
// cycle: a `runner reset` cold-reboots the ST and auto-relaunches
// straight back into Runner mode (no need to re-pick [U]), which is
// what makes edit-build-run iteration bearable. The scheduled
// relaunch is driven from the main loop via runnerRelaunchAtMs.
static bool runnerActive = false;
// The GEMDRIVE Runner ([G] with Ru[n]ner on): Runner active, foreground
// commands served by DEVOPS.ACC once GEM has started it. Called TSR mode in
// the code and the API.
static bool runnerTsrMode = false;
static bool runnerAccessoryAttached = false;
static bool runnerBusy = false;
static runner_last_command_t runnerLastCommand = RUNNER_LAST_NONE;
static char runnerLastPath[RUNNER_PATH_LEN] = {0};
static bool runnerLastHasExitCode = false;
static int32_t runnerLastExitCode = 0;
static uint32_t runnerLastStartedMs = 0;
static uint32_t runnerLastFinishedMs = 0;
static uint32_t runnerRelaunchAtMs = 0;  // 0 = no pending relaunch
// Mirror of the m68k Runner's cwd. Updated optimistically on
// emul_recordRunnerCdSubmit (so a subsequent runner status during the
// brief in-flight window reflects the *intent*) and reverted in
// emul_recordRunnerCdDone if the m68k Dsetpath returned non-zero.
static char runnerCwd[RUNNER_CWD_LEN] = {0};
static char runnerCwdPrev[RUNNER_CWD_LEN] = {0};
static bool runnerLastHasCdErrno = false;
static int32_t runnerLastCdErrno = 0;
static bool runnerLastHasResErrno = false;
static int32_t runnerLastResErrno = 0;
static runner_meminfo_t runnerMeminfo = {0};
static bool runnerMeminfoHasSnapshot = false;
static bool runnerMeminfoPending = false;
// Whether the pending meminfo is the foreground `runner meminfo`, which holds
// the busy lock, or the hook's, which runs alongside the command in flight.
static bool runnerMeminfoForeground = false;
// Pexec(3)/(4) load+exec split state. The
// m68k Runner's RUNNER_CMD_LOAD handler (Pexec mode 3) returns a
// basepage pointer in the DONE_LOAD payload; we cache it here so
// a subsequent RUNNER_CMD_EXEC fires Pexec(4) on the right
// program, and so the strict-refuse semantics on a second LOAD
// stay enforceable from the RP side without any m68k roundtrip.
// pendingBasepage is signed — the m68k payload format is "i32:
// >0 basepage ptr, <0 -GEMDOS errno". On error we store 0 so
// emul_isRunnerLoadPending() reads correctly; the errno survives
// in runnerLoadErrno for the status endpoint.
static int32_t runnerPendingBasepage = 0;
static bool runnerLoadHasErrno = false;
static int32_t runnerLoadErrno = 0;
// Advanced Runner installation flag, set by the m68k's
// HELLO payload byte after runner_post_reloc installs its VBL hook.
static bool runnerAdvancedInstalled = false;
// active hook vector ID reported by the m68k in the HELLO
// payload. Default UNKNOWN until HELLO arrives.
static uint8_t runnerAdvHookVector = RUNNER_HOOK_VECTOR_UNKNOWN;
// Advanced load chunk-ack flag. Set by the chandler when a
// RUNNER_ADV_CMD_DONE_LOAD_CHUNK arrives, cleared by the streamer
// before firing each chunk.
static bool runnerAdvLoadAcked = false;

bool emul_isRunnerActive(void) { return runnerActive; }

// Defaults to on (aconfig.c); settings_init loads the defaults before what is
// stored, so a sector saved before the setting existed still has it.
static bool gemdriveRunnerEnabled(void) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_RUNNER);
  return entry != NULL && strcmp(entry->value, "true") == 0;
}
bool emul_isRunnerTsrMode(void) { return runnerTsrMode; }
bool emul_isRunnerAccessoryAttached(void) { return runnerAccessoryAttached; }
void emul_recordRunnerAccessoryAttached(void) {
  // GEM starts the accessory with the GEMDRIVE Runner off too, where
  // nothing resets this on the next boot; it only means something on.
  if (runnerTsrMode) runnerAccessoryAttached = true;
}
bool emul_isRunnerBusy(void) { return runnerBusy; }

// The Advanced Runner's commands share the cartridge sentinel with the
// foreground ones. A foreground command waits there until the ST reads it,
// which in TSR mode is the accessory's next turn: an Advanced Runner command
// sent in between replaced it, and when that was answered the RP cleared the
// sentinel, so the command was lost and the Runner stayed busy for good.
// What it replaced is kept, with the start time of the command in flight,
// and put back once the Advanced Runner command is answered.
static uint32_t runnerDisplaced = 0;
static uint32_t runnerDisplacedStartedMs = 0;

static bool isForegroundCommand(uint32_t command) {
  return command == RUNNER_CMD_EXECUTE || command == RUNNER_CMD_CD ||
         command == RUNNER_CMD_RES || command == RUNNER_CMD_LOAD ||
         command == RUNNER_CMD_EXEC || command == RUNNER_CMD_UNLOAD;
}

void emul_recordRunnerAdvSent(uint32_t sentinel) {
  if (isForegroundCommand(sentinel) && runnerBusy) {
    runnerDisplaced = sentinel;
    runnerDisplacedStartedMs = runnerLastStartedMs;
  } else if ((sentinel & 0xFF00u) != APP_RUNNER_VBL) {
    // Another Advanced Runner command still waiting keeps what it replaced.
    runnerDisplaced = 0;
  }
}

uint32_t emul_takeRunnerDisplaced(void) {
  // Put back only while that command is still the one in flight: once it
  // has finished, the ST has read it, and putting it back would run it again.
  uint32_t command = (runnerDisplaced != 0 && runnerBusy &&
                      runnerLastFinishedMs == 0 &&
                      runnerLastStartedMs == runnerDisplacedStartedMs)
                         ? runnerDisplaced
                         : 0;
  runnerDisplaced = 0;
  return command;
}

runner_last_command_t emul_getRunnerLastCommand(void) {
  return runnerLastCommand;
}

const char *emul_getRunnerLastPath(void) { return runnerLastPath; }

bool emul_getRunnerLastExitCode(int32_t *out) {
  if (runnerLastHasExitCode && out != NULL) {
    *out = runnerLastExitCode;
  }
  return runnerLastHasExitCode;
}

uint32_t emul_getRunnerLastStartedMs(void) { return runnerLastStartedMs; }
uint32_t emul_getRunnerLastFinishedMs(void) { return runnerLastFinishedMs; }

// What the RP knows about the ST's session, forgotten whenever the ST goes
// down: the program that was running never sends DONE, so the busy lock
// would never clear; the cold reset puts TOS' cwd back at the root; and the
// accessory goes down with GEM.
static void forgetStSession(void) {
  runnerBusy = false;
  runnerDisplaced = 0;
  runnerCwd[0] = '\0';
  runnerCwdPrev[0] = '\0';
  runnerLastHasCdErrno = false;
  runnerLastCdErrno = 0;
  runnerAccessoryAttached = false;
}

void emul_recordRunnerCommand(runner_last_command_t cmd, uint32_t now_ms) {
  runnerLastCommand = cmd;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = now_ms;
  runnerLastHasExitCode = false;
  runnerLastExitCode = 0;
  runnerLastPath[0] = '\0';
  if (cmd == RUNNER_LAST_RESET) {
    // Now, not at the Runner's HELLO several seconds into the boot: until
    // then a foreground command got through to an ST that was still
    // rebooting, and was lost.
    forgetStSession();
  }
}

void emul_recordRunnerExecuteSubmit(const char *path, uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_EXECUTE;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;  // not finished yet
  runnerLastHasExitCode = false;
  runnerLastExitCode = 0;
  if (path != NULL) {
    size_t n = strlen(path);
    if (n >= sizeof(runnerLastPath)) n = sizeof(runnerLastPath) - 1;
    memcpy(runnerLastPath, path, n);
    runnerLastPath[n] = '\0';
  } else {
    runnerLastPath[0] = '\0';
  }
  runnerBusy = true;
}

void emul_recordRunnerExecuteDone(int32_t exit_code, uint32_t now_ms) {
  runnerLastExitCode = exit_code;
  runnerLastHasExitCode = true;
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
}

// Pexec(3) load + Pexec(4) exec.
void emul_recordRunnerLoadSubmit(const char *path, uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_PEXEC_LOAD;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;
  runnerLastHasExitCode = false;
  runnerLastExitCode = 0;
  runnerLoadHasErrno = false;
  runnerLoadErrno = 0;
  if (path != NULL) {
    size_t n = strlen(path);
    if (n >= sizeof(runnerLastPath)) n = sizeof(runnerLastPath) - 1;
    memcpy(runnerLastPath, path, n);
    runnerLastPath[n] = '\0';
  } else {
    runnerLastPath[0] = '\0';
  }
  runnerBusy = true;
}

void emul_recordRunnerLoadDone(int32_t result, uint32_t now_ms) {
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
  if (result > 0) {
    runnerPendingBasepage = result;
    runnerLoadHasErrno = false;
    runnerLoadErrno = 0;
  } else {
    runnerPendingBasepage = 0;
    runnerLoadHasErrno = true;
    runnerLoadErrno = result;  // <0 = -GEMDOS errno; 0 = unexpected
  }
}

void emul_recordRunnerExecSubmit(uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_PEXEC_EXEC;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;
  runnerLastHasExitCode = false;
  runnerLastExitCode = 0;
  // exec doesn't operate on a path — keep the path mirror as it
  // was set by the prior load so a status query during the in-
  // flight window still shows which program is running.
  runnerBusy = true;
}

void emul_recordRunnerExecDone(int32_t exit_code, uint32_t now_ms) {
  runnerLastExitCode = exit_code;
  runnerLastHasExitCode = true;
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
  // Pexec(4) (PE_GO) does NOT free the basepage — it stays
  // allocated in m68k RAM and re-exec on the same basepage is
  // valid. The runner unload command is what
  // explicitly Mfrees the memory and clears pendingBasepage.
}

// runner unload (GEMDOS Mfree).
void emul_recordRunnerUnloadSubmit(uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_PEXEC_UNLOAD;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;
  runnerLastHasExitCode = false;
  runnerLastExitCode = 0;
  runnerLoadHasErrno = false;
  runnerLoadErrno = 0;
  runnerBusy = true;
}

void emul_recordRunnerUnloadDone(int32_t result, uint32_t now_ms) {
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
  if (result == 0) {
    // Mfree succeeded — basepage gone from m68k RAM, clear our
    // mirror so future load works and exec / unload report 409.
    runnerPendingBasepage = 0;
    runnerLoadHasErrno = false;
    runnerLoadErrno = 0;
  } else {
    // Mfree failed (e.g. -40 EIMBA). Keep pendingBasepage as-is
    // so the operator can see "this basepage still claims to be
    // loaded but a previous unload failed" and act accordingly.
    runnerLoadHasErrno = true;
    runnerLoadErrno = result;
  }
}

bool emul_isRunnerLoadPending(void) { return runnerPendingBasepage != 0; }
int32_t emul_getRunnerPendingBasepage(void) { return runnerPendingBasepage; }

bool emul_getRunnerLastLoadErrno(int32_t *out) {
  if (runnerLoadHasErrno && out != NULL) {
    *out = runnerLoadErrno;
  }
  return runnerLoadHasErrno;
}

void emul_recordRunnerCdSubmit(const char *path, uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_CD;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;
  runnerLastHasCdErrno = false;
  runnerLastCdErrno = 0;
  if (path != NULL) {
    size_t n = strlen(path);
    if (n >= sizeof(runnerLastPath)) n = sizeof(runnerLastPath) - 1;
    memcpy(runnerLastPath, path, n);
    runnerLastPath[n] = '\0';
    // Snapshot the prior cwd so we can revert if the m68k Dsetpath
    // fails — TOS leaves the active path unchanged on error.
    memcpy(runnerCwdPrev, runnerCwd, sizeof(runnerCwdPrev));
    n = strlen(path);
    if (n >= sizeof(runnerCwd)) n = sizeof(runnerCwd) - 1;
    memcpy(runnerCwd, path, n);
    runnerCwd[n] = '\0';
  } else {
    runnerLastPath[0] = '\0';
  }
  runnerBusy = true;
}

void emul_recordRunnerCdDone(int32_t errnum, uint32_t now_ms) {
  runnerLastCdErrno = errnum;
  runnerLastHasCdErrno = true;
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
  if (errnum != 0) {
    // Dsetpath failed — m68k cwd is unchanged. Revert our optimistic
    // mirror.
    memcpy(runnerCwd, runnerCwdPrev, sizeof(runnerCwd));
  }
}

const char *emul_getRunnerCwd(void) { return runnerCwd; }

bool emul_getRunnerLastCdErrno(int32_t *out) {
  if (runnerLastHasCdErrno && out != NULL) {
    *out = runnerLastCdErrno;
  }
  return runnerLastHasCdErrno;
}

void emul_recordRunnerResSubmit(uint32_t now_ms) {
  runnerLastCommand = RUNNER_LAST_RES;
  runnerLastStartedMs = now_ms;
  runnerLastFinishedMs = 0;
  runnerLastHasResErrno = false;
  runnerLastResErrno = 0;
  // RES doesn't operate on a path; clear the path mirror so the
  // status endpoint doesn't show a stale EXECUTE/CD path against an
  // RES last_command.
  runnerLastPath[0] = '\0';
  runnerBusy = true;
}

void emul_recordRunnerResDone(int32_t errnum, uint32_t now_ms) {
  runnerLastResErrno = errnum;
  runnerLastHasResErrno = true;
  runnerLastFinishedMs = now_ms;
  runnerBusy = false;
}

bool emul_getRunnerLastResErrno(int32_t *out) {
  if (runnerLastHasResErrno && out != NULL) {
    *out = runnerLastResErrno;
  }
  return runnerLastHasResErrno;
}

void emul_recordRunnerMeminfoSubmit(uint32_t now_ms, bool foreground) {
  // The hook's meminfo is answered while a program runs: touching the busy
  // lock and last_* here let a second `runner run` in beside the first, and
  // `runner status` lose the command that was running.
  if (foreground) {
    runnerLastCommand = RUNNER_LAST_MEMINFO;
    runnerLastStartedMs = now_ms;
    runnerLastFinishedMs = 0;
    runnerLastPath[0] = '\0';
    runnerBusy = true;
  }
  runnerMeminfoForeground = foreground;
  runnerMeminfoPending = true;
}

static void meminfoFinished(uint32_t now_ms) {
  runnerMeminfoPending = false;
  if (runnerMeminfoForeground) {
    runnerLastFinishedMs = now_ms;
    runnerBusy = false;
  }
}

void emul_recordRunnerMeminfoDone(const runner_meminfo_t *snap,
                                  uint32_t now_ms) {
  if (snap != NULL) {
    runnerMeminfo = *snap;
    runnerMeminfoHasSnapshot = true;
  }
  // Late, after its request timed out: the busy lock may belong to the
  // command that has run since.
  if (runnerMeminfoPending) {
    meminfoFinished(now_ms);
  }
}

void emul_recordRunnerMeminfoTimeout(uint32_t now_ms) {
  // No snapshot is stored: an all-zero one made every later `adv load`
  // fail its range check (ram_overflow) until the next Runner boot.
  meminfoFinished(now_ms);
}

bool emul_isRunnerMeminfoReady(void) { return !runnerMeminfoPending; }

bool emul_getRunnerMeminfo(runner_meminfo_t *out) {
  if (runnerMeminfoHasSnapshot && out != NULL) {
    *out = runnerMeminfo;
  }
  return runnerMeminfoHasSnapshot;
}

void emul_resetRunnerSession(void) {
  forgetStSession();
  runnerLastHasResErrno = false;
  runnerLastResErrno = 0;
  // The session resets on the Runner's HELLO, which means the ST has cold
  // booted and owns nothing: no basepage, no failed unload to report. Keeping
  // the mirror across that left the RP certain a program was still loaded, so
  // every later load answered 409 and the unload that would have cleared it
  // answered 422 -- the ST rightly refuses to Mfree a basepage from a previous
  // life.
  runnerPendingBasepage = 0;
  runnerLoadHasErrno = false;
  runnerLoadErrno = 0;
  runnerMeminfoPending = false;
  runnerMeminfoHasSnapshot = false;
  runnerAdvancedInstalled = false;
  runnerAdvHookVector = RUNNER_HOOK_VECTOR_UNKNOWN;
}

bool emul_isRunnerAdvancedInstalled(void) {
  return runnerAdvancedInstalled;
}

void emul_recordRunnerAdvancedInstalled(bool installed) {
  runnerAdvancedInstalled = installed;
}

uint8_t emul_getRunnerAdvHookVector(void) { return runnerAdvHookVector; }

void emul_recordRunnerAdvHookVector(uint8_t vector_id) {
  runnerAdvHookVector = vector_id;
}

bool emul_isRunnerAdvLoadAcked(void) { return runnerAdvLoadAcked; }
void emul_recordRunnerAdvLoadAck(void) { runnerAdvLoadAcked = true; }
void emul_clearRunnerAdvLoadAck(void) { runnerAdvLoadAcked = false; }

void emul_onGemdriveHello(void) {
  // The m68k just published its HELLO payload (screen_base, phystop,
  // total_ram_kb). Trigger the Phystop / Screenmem row overdraws so
  // the live menu updates from "(waiting...)" to the real values.
  // These run whether we're on the menu screen or already past it;
  // each refresh helper gates on menuScreenActive internally.
  refreshPhystopLine();
  refreshScreenmemLine();
  refreshRelocLine();
  clearLaunchBlock();

  if (!runnerActive) return;
  // The m68k just cold-booted (HELLO is sent from gemdrive_init,
  // which only runs at CA_INIT). If we were in Runner mode before,
  // schedule the relaunch ticker NOW so the print loop finds the
  // CMD_START_RUNNER sentinel within the next 500 ms. The ticker
  // re-fires until the Runner sends its own HELLO and cancels it.
  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  // 200 ms slack lets the m68k finish gemdrive_init + relocate +
  // reach the print loop before the first sentinel write lands.
  runnerRelaunchAtMs = now_ms + 200;
  // A physical reset never went through handle_runner_reset, so this is
  // the first the RP hears of it.
  forgetStSession();
  DPRINTF("emul: GEMDRIVE HELLO observed with runnerActive=true → "
          "scheduling relaunch\n");
}

void emul_scheduleRunnerRelaunch(uint32_t at_ms) {
  runnerRelaunchAtMs = at_ms;
}

bool emul_isRunnerRestarting(void) { return runnerRelaunchAtMs != 0; }

// firmware-mode flag.
//
// One-way: only a hardware reset clears it. Used by the chandler
// ingest filter (chandler.c) to gate debug-byte capture: pre-menu
// emits get dropped at the handler so menu-mode noise doesn't
// pollute the diagnostic stream.
static bool firmwareModeActive = false;

void emul_enterFirmwareMode(void) {
  if (firmwareModeActive) {
    return;  // idempotent
  }
  firmwareModeActive = true;
  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  DPRINTF("emul: firmware mode committed at %lu ms\n",
          (unsigned long)now_ms);
}

bool emul_isFirmwareMode(void) {
  return firmwareModeActive;
}

// Boot countdown — when it hits 0, launches whichever of [G] and [U] was
// launched last (BOOT_MODE; [U] until [G] is first used). Mirrors
// md-drives-emulator's behavior. Any key press halts it.
#define BOOT_COUNTDOWN_SECONDS 20
static int countdown = BOOT_COUNTDOWN_SECONDS;
static bool haltCountdown = false;
static absolute_time_t lastCountdownTick;

// Polling tick used as the network poll callback so command handling stays
// alive during multi-second WiFi operations.
static void emul_pollTick(void) {
  health_feed();
  chandler_loop();
  // SELECT too: this is what runs instead of the main loop for as long as a
  // connect takes, and the button has to work throughout.
  select_checkPushReset();
  usbcdc_drain();
  term_loop();
}

// Keep answering the ST for ms milliseconds.
static void emul_serviceFor(uint32_t ms) {
  absolute_time_t until = make_timeout_time_ms(ms);
  while (absolute_time_diff_us(get_absolute_time(), until) > 0) {
    chandler_loop();
  }
}

// Reset the computer on the way out of the menu. A key pressed meanwhile is
// answered, not acted on: without its answer the ST would go on sending it,
// and not see the command.
static void emul_resetComputer(void) {
  emul_serviceFor(SLEEP_LOOP_MS);
  SEND_COMMAND_TO_DISPLAY(DISPLAY_COMMAND_RESET);
  emul_serviceFor(SENTINEL_HOLD_MS);
}

// Should we reset the device, or jump to the booster app?
// By default, we reset the device.
static bool resetDeviceAtBoot = true;

// --- Helpers ported verbatim from md-drives-emulator/rp/src/emul.c -----

// Returns the last n chars of str, prefixed with ".." if truncated.
// Caller frees. NULL on bad input.
static char *right(const char *str, int n) {
  if (str == NULL || n < 0) return NULL;
  int len = (int)strlen(str);
  if (n == 0) return strdup("");
  if (n >= len) return strdup(str);
  const char *suffix = str + len - n;
  char *result = malloc(n + 3);
  if (!result) return NULL;
  strcpy(result, "..");
  strncpy(result + 2, suffix, n);
  result[n + 2] = '\0';
  return result;
}

// "C".."Z" only; identical predicate to source's GEMDRIVE drive validator.
static bool isValidDrive(const char *drive) {
  if (drive == NULL || drive[0] == '\0') {
    return false;
  }
  char c = (char)toupper((unsigned char)drive[0]);
  return (c >= 'C' && c <= 'Z');
}

// VT52 absolute cursor move (ESC Y row col, both biased by 0x20).
static inline void vt52Cursor(uint8_t row, uint8_t col) {
  char vt52Seq[5];
  vt52Seq[0] = '\x1B';
  vt52Seq[1] = 'Y';
  vt52Seq[2] = (char)(32 + row);
  vt52Seq[3] = (char)(32 + col);
  vt52Seq[4] = '\0';
  term_printString(vt52Seq);
}

// Title with reverse-video (ESC p / ESC q) — matches the source's
// "two font sizes / dim+bright" feel by inverting the title bar.
static void showTitle(void) {
  term_printString(
      "\x1B"
      "E"
      "\x1Bp"
      "DevOps Microfirmware - " RELEASE_VERSION "\n\x1Bq");
}

static void showCounter(int cdown);

// Bottom-of-OLED info strip rendered with the smaller squeezed font —
// this is the "second font size" referenced by the source. Inverts a 1px
// strip the height of one terminal row.
static void drawSetupInfoLine(const char *message) {
  u8g2_SetDrawColor(display_getU8g2Ref(), 1);
  u8g2_DrawBox(display_getU8g2Ref(), 0,
               DISPLAY_HEIGHT - DISPLAY_TERM_CHAR_HEIGHT, DISPLAY_WIDTH,
               DISPLAY_TERM_CHAR_HEIGHT);
  u8g2_SetFont(display_getU8g2Ref(), u8g2_font_squeezed_b7_tr);
  u8g2_SetDrawColor(display_getU8g2Ref(), 0);
  u8g2_DrawStr(display_getU8g2Ref(), 0, DISPLAY_HEIGHT - 1,
               (message != NULL) ? message : "");
  u8g2_SetDrawColor(display_getU8g2Ref(), 1);
  u8g2_SetFont(display_getU8g2Ref(), u8g2_font_amstrad_cpc_extended_8f);
}

// Set when [G] or [U] was refused because no HELLO arrived since the RP
// booted (see emul_canLaunch). Cleared when HELLO lands.
static bool launchNeedsStReset = false;
// Set when [G] or [U] was refused because no usable SD card is mounted.
// Cleared as soon as a card appears; the retry loop in
// sdcard_pollRemount is what makes that happen without a reset.
static bool launchNeedsSdCard = false;
// Tracks the card state the menu was last drawn with, so the line is redrawn
// when it changes rather than on every pass.
static bool lastDrawnSdMounted = false;
// True while the countdown itself is launching, so a refusal can restart the
// countdown once HELLO lands instead of leaving it stopped.
static bool countdownLaunching = false;
static bool restartCountdownOnHello = false;

// Set when settings_save fails, which it can now that a failed allocation
// returns NULL instead of panicking. Cleared by the next save that
// works.
static bool settingsSaveFailed = false;

static void drawHaltedInfoLine(void) {
  drawSetupInfoLine(
      settingsSaveFailed
          ? "Saving the settings failed: the change was not stored."
      : launchNeedsSdCard
          ? "Insert a working microSD card: GEMDRIVE needs one."
      : launchNeedsStReset
          ? "Reset the Atari ST first: no HELLO since RP boot."
          : "Countdown stopped. Press [G], [U] or [X] to continue.");
}

// When haltCountdown flips false → true repaint the bottom strip
// once with the "Countdown stopped" message — otherwise the strip
// would freeze on whatever counter value it last drew, since
// showCounter is only called while the countdown runs. A question on
// the screen keeps its last row: the menu draws the line on its return.
static void showCountdownHalted(void) {
  static bool lastHaltState = false;
  if (haltCountdown && !lastHaltState && menuScreenActive) {
    drawHaltedInfoLine();
    display_refresh();
  }
  lastHaltState = haltCountdown;
}

// Save the app settings and report a failure on the menu. The countdown stops
// so the message stays on screen; the caller's own redraw happens first, so
// the line survives it.
static bool saveAppSettings(void) {
  bool saved = settings_save(aconfig_getContext(), true) == 0;
  settingsSaveFailed = !saved;
  if (!saved) {
    DPRINTF("Saving the app settings failed\n");
    haltCountdown = true;
  }
  return saved;
}

static bool bootModeIsGemdrive(void) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_BOOT_MODE);
  return entry != NULL && strcmp(entry->value, "G") == 0;
}

// Saved only when it changes, so launching the same mode every time costs no
// flash write.
static void rememberBootMode(const char *mode) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_BOOT_MODE);
  if (entry != NULL && strcmp(entry->value, mode) == 0) return;
  settings_put_string(aconfig_getContext(), ACONFIG_PARAM_BOOT_MODE, mode);
  (void)saveAppSettings();
}

static void refreshSetupInfoLine(void);

// HELLO landed: [G] and [U] can launch again.
static void clearLaunchBlock(void) {
  if (!launchNeedsStReset) return;
  launchNeedsStReset = false;
  if (restartCountdownOnHello) {
    restartCountdownOnHello = false;
    // Drop keystrokes that arrived while the countdown was halted (the ST
    // sends some while it boots). The main loop only consumes them while
    // the countdown runs, so a stale one would halt it again at once.
    (void)term_consumeAnyKeyPressed();
    countdown = BOOT_COUNTDOWN_SECONDS;
    lastCountdownTick = get_absolute_time();
    haltCountdown = false;
  }
  if (menuScreenActive) {
    refreshSetupInfoLine();
    display_refresh();
  }
}

static void refreshSetupInfoLine(void) {
  if (haltCountdown) {
    drawHaltedInfoLine();
  } else {
    showCounter(countdown);
  }
}

#if defined(_DEBUG) && (_DEBUG != 0)
// Debug mailbox app commands (devhooks.h): stop or restart the boot countdown
// from a host tool. Returns 1 when done, 0 for an unknown command.
// Blocks held by DEVHOOKS_APP_HEAP_HOLD, so a test can squeeze the heap in
// steps; holding 0 KB frees them all.
typedef struct DevhooksHeldBlock {
  struct DevhooksHeldBlock *next;
} DevhooksHeldBlock;
static DevhooksHeldBlock *devhooksHeldHeap = NULL;

static uint32_t emul_devhooksApp(uint16_t commandId, const uint16_t *payload,
                                 uint16_t payloadSize) {
  switch (commandId) {
    case DEVHOOKS_APP_HEAP_HOLD: {
      uint32_t kb = (payloadSize >= 2u) ? payload[0] : 0u;
      if (kb == 0u) {
        while (devhooksHeldHeap != NULL) {
          DevhooksHeldBlock *next = devhooksHeldHeap->next;
          free(devhooksHeldHeap);
          devhooksHeldHeap = next;
        }
        DPRINTF("devhooks: heap hold released\n");
        return 1;
      }
      DevhooksHeldBlock *block =
          malloc(sizeof(DevhooksHeldBlock) + kb * 1024u);
      if (block != NULL) {
        block->next = devhooksHeldHeap;
        devhooksHeldHeap = block;
      }
      DPRINTF("devhooks: holding %lu KB more heap: %s\n", (unsigned long)kb,
              (block != NULL) ? "ok" : "refused");
      return (block != NULL) ? 1u : 0u;
    }
    case DEVHOOKS_APP_WIFI_LEAVE: {
      // A real disassociation, so the supervisor's rejoin can be tested
      // without touching the access point.
      int rc = cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
      DPRINTF("devhooks: wifi leave -> %d\n", rc);
      return (rc == 0) ? 1u : 0u;
    }
    case DEVHOOKS_APP_WIFI_FAKE_GATEWAY: {
      // Leave the association alone and just make the gateway unanswerable, so
      // everything above the probe still reports a healthy link.
      struct netif *nif = &cyw43_state.netif[CYW43_ITF_STA];
      ip4_addr_t bogus;
      IP4_ADDR(&bogus, 192, 0, 2, 1);  // TEST-NET-1, never routed
      cyw43_arch_lwip_begin();
      netif_set_gw(nif, &bogus);
      cyw43_arch_lwip_end();
      DPRINTF("devhooks: gateway pointed at 192.0.2.1\n");
      return 1;
    }
    case DEVHOOKS_APP_WIFI_POWERSAVE: {
      cyw43_wifi_pm(&cyw43_state, CYW43_PERFORMANCE_PM);
      uint32_t pm = 0;
      (void)cyw43_wifi_get_pm(&cyw43_state, &pm);
      DPRINTF("devhooks: power save forced on, radio reports 0x%08lx\n",
              (unsigned long)pm);
      return 1;
    }
    case DEVHOOKS_APP_WIFI_BAD_STATIC: {
      uint16_t which = (payloadSize >= 2u) ? payload[0] : 0u;
      SettingsContext *ctx = gconfig_getContext();
      settings_put_bool(ctx, PARAM_WIFI_DHCP, false);
      settings_put_string(ctx, PARAM_WIFI_IP, "192.168.1.60");
      settings_put_string(ctx, PARAM_WIFI_NETMASK, "255.255.255.0");
      settings_put_string(ctx, PARAM_WIFI_GATEWAY, "192.168.1.1");
      switch (which) {
        case 1:
          settings_put_string(ctx, PARAM_WIFI_IP, "");
          break;
        case 2:
          settings_put_string(ctx, PARAM_WIFI_NETMASK, "255.0.255.0");
          break;
        case 3:
          settings_put_string(ctx, PARAM_WIFI_GATEWAY, "10.9.9.9");
          break;
        case 4:
          break;  // leave the valid values above alone
        default:
          settings_put_string(ctx, PARAM_WIFI_IP, "999.1.2.3");
          break;
      }
      DPRINTF("devhooks: static config case %u staged in memory\n",
              (unsigned)which);
      (void)cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
      return 1;
    }
    case DEVHOOKS_APP_WIFI_SLOW_CONNECT: {
      // Payload 0: an SSID that does not exist (times out). Payload 1: the
      // real SSID with a wrong key, which the access point answers with
      // BADAUTH. Both staged in memory only.
      uint16_t mode = (payloadSize >= 2u) ? payload[0] : 0u;
      if (mode == 1u) {
        settings_put_string(gconfig_getContext(), PARAM_WIFI_PASSWORD,
                            "wrongpassword");
        DPRINTF("devhooks: connect with a wrong key staged in memory\n");
      } else {
        settings_put_string(gconfig_getContext(), PARAM_WIFI_SSID,
                            "NO_SUCH_AP_XYZ");
        DPRINTF("devhooks: slow connect starting (SSID staged in memory)\n");
      }
      network_setPollingCallback(emul_pollTick);
      wifi_sta_conn_process_status_t rc = network_wifiStaConnect();
      network_setPollingCallback(NULL);
      DPRINTF("devhooks: slow connect returned %d\n", (int)rc);
      return 1;
    }
    case DEVHOOKS_APP_GEMDRIVE_STALL: {
      uint16_t chunks = (payloadSize >= 2u) ? payload[0] : 1u;
      uint16_t ds = (payloadSize >= 4u) ? payload[1] : 0u;
      gemdrive_setWriteStall(chunks, ds);
      DPRINTF("devhooks: stalling the next %u write chunk(s) by %u ds\n",
              (unsigned)chunks, (unsigned)ds);
      return 1;
    }
    case DEVHOOKS_APP_COUNTDOWN_STOP:
      haltCountdown = true;
      return 1;
    case DEVHOOKS_APP_COUNTDOWN_RESTART:
      (void)term_consumeAnyKeyPressed();
      countdown = BOOT_COUNTDOWN_SECONDS;
      lastCountdownTick = get_absolute_time();
      haltCountdown = false;
      if (menuScreenActive) {
        showCounter(countdown);
        display_refresh();
      }
      return 1;
    default:
      return 0;
  }
}
#endif

// Thin horizontal dividers between the menu's config groups.
// Drawn in the gap row above each section header so they don't
// overlap any character cell. One pixel tall, full-width edge-
// to-edge.
#define MENU_DIVIDER_Y(row) ((row) * DISPLAY_TERM_CHAR_HEIGHT - 4)
static void drawMenuDividers(void) {
  u8g2_t *ref = display_getU8g2Ref();
  u8g2_SetDrawColor(ref, 1);
  u8g2_DrawHLine(ref, 0, MENU_DIVIDER_Y(MENU_ADV_ROW), DISPLAY_WIDTH);
  u8g2_DrawHLine(ref, 0, MENU_DIVIDER_Y(MENU_API_ROW), DISPLAY_WIDTH);
  u8g2_DrawHLine(ref, 0, MENU_DIVIDER_Y(MENU_USBCDC_ROW), DISPLAY_WIDTH);
}

// status icons via u8g2_font_open_iconic_embedded_1x_t.
// Right-aligned at the section-header rows. Codepoints from the
// 17-glyph open-iconic-embedded subset (verified via the u8g2
// upstream BDF):
//   0x42 cog          — Adv [V]ector (settings / hook handler)
//   0x4C hard-drive   — GEMDRIVE (file-storage emulation)
//   0x4D lightbulb    — USB CDC ("on / active connection";
//                       flash, pulse and bluetooth all proved
//                       unreadable at 8×8 in hardware testing —
//                       lightbulb's silhouette is the most
//                       legible at this resolution)
//   0x50 wifi         — API Endpoint
//
// Each icon's 8×8 cell is cleared first so a re-render flips
// state cleanly without a stale glyph hanging around. The
// drawIconCell helper takes y_top (the row's pixel-top); the
// glyph baseline is at y_top + 7 (font is 8 px tall).
#define MENU_ICON_X              (DISPLAY_WIDTH - 12)
#define MENU_ICON_GEMDRIVE_YTOP  (MENU_GEMDRIVE_ROW * DISPLAY_TERM_CHAR_HEIGHT)
#define MENU_ICON_ADV_YTOP       (MENU_ADV_ROW * DISPLAY_TERM_CHAR_HEIGHT)
#define MENU_ICON_API_YTOP       (MENU_API_ROW * DISPLAY_TERM_CHAR_HEIGHT)
#define MENU_ICON_USB_YTOP       (MENU_USBCDC_ROW * DISPLAY_TERM_CHAR_HEIGHT)
#define MENU_ICON_GLYPH_COG          0x42
#define MENU_ICON_GLYPH_LIGHTBULB    0x4D
#define MENU_ICON_GLYPH_HARD_DRIVE   0x4C
#define MENU_ICON_GLYPH_WIFI         0x50

static void drawIconCell(uint16_t x, uint16_t y_top, uint8_t glyph,
                         bool visible) {
  u8g2_t *ref = display_getU8g2Ref();
  // Clear a 9×8 cell starting one pixel above y_top — some
  // glyphs in u8g2_font_open_iconic_embedded_1x_t (notably the
  // lightbulb) carry an ascender margin and their topmost
  // pixel row lands at y_top - 1, NOT y_top. An 8-tall erase
  // box would leave that row untouched and a hide→show
  // transition would expose a residual top edge of the prior
  // glyph. The four icon positions in this menu all have an
  // unused pixel row directly above (the dividers sit 4 px above
  // each header row), so the +1 row of erase margin is safe.
  u8g2_SetDrawColor(ref, 0);
  u8g2_DrawBox(ref, x, y_top - 1, 8, 9);
  if (visible) {
    u8g2_SetFont(ref, u8g2_font_open_iconic_embedded_1x_t);
    u8g2_SetDrawColor(ref, 1);
    u8g2_DrawGlyph(ref, x, y_top + 7, glyph);
    u8g2_SetFont(ref, u8g2_font_amstrad_cpc_extended_8f);
  }
  u8g2_SetDrawColor(ref, 1);
}

static void drawMenuStatusIcons(void) {
  // GEMDRIVE: hard-drive icon, always visible — section is
  // always populated and the icon serves as a static section
  // identifier rather than a live indicator.
  drawIconCell(MENU_ICON_X, MENU_ICON_GEMDRIVE_YTOP,
               MENU_ICON_GLYPH_HARD_DRIVE, true);
  // Adv [V]ector: cog icon, always visible — same rationale.
  drawIconCell(MENU_ICON_X, MENU_ICON_ADV_YTOP,
               MENU_ICON_GLYPH_COG, true);
  // Wi-Fi: drawn when DHCP has leased an IP. State doesn't
  // change after early boot in the steady-state menu, so this
  // doesn't need a live-refresh hook.
  ip_addr_t ip = network_getCurrentIp();
  drawIconCell(MENU_ICON_X, MENU_ICON_API_YTOP,
               MENU_ICON_GLYPH_WIFI, ip.addr != 0);
  // USB CDC: redrawn live by refreshUsbCdcLine when state flips.
  bool usb_attached = false;
  usbcdc_getStats(NULL, &usb_attached);
  drawIconCell(MENU_ICON_X, MENU_ICON_USB_YTOP,
               MENU_ICON_GLYPH_LIGHTBULB, usb_attached);
}

// animated countdown progress bar. Replaces the
// "Boot will continue in N seconds..." text strip with a filled
// box that shrinks from full-width to zero as the countdown
// elapses. Text is rendered once over the filled (white) half
// in black and once over the empty (black) half in white, with
// u8g2 clip windows masking the two passes — that way each
// character cell is painted in its proper background-inverted
// colour. (XOR drawing was the obvious one-pass approach but
// u8g2's default font mode XORs the full glyph bounding box,
// so on a white background the letters come out as solid black
// blocks. Two clipped passes side-step that.)
static void drawCountdownBar(int sec_left, int sec_total) {
  if (sec_total <= 0) sec_total = 1;
  if (sec_left < 0) sec_left = 0;
  if (sec_left > sec_total) sec_left = sec_total;
  uint16_t y = DISPLAY_HEIGHT - DISPLAY_TERM_CHAR_HEIGHT;
  uint16_t h = DISPLAY_TERM_CHAR_HEIGHT;
  u8g2_t *ref = display_getU8g2Ref();

  // Clear strip (right / empty side stays black).
  u8g2_SetDrawColor(ref, 0);
  u8g2_DrawBox(ref, 0, y, DISPLAY_WIDTH, h);

  // Fill the proportional left (elapsed) portion in white.
  uint16_t bar_w = (uint16_t)((DISPLAY_WIDTH * sec_left) / sec_total);
  if (bar_w > 0) {
    u8g2_SetDrawColor(ref, 1);
    u8g2_DrawBox(ref, 0, y, bar_w, h);
  }

  // Build the status message once; draw it twice with different
  // clip windows + colours so each half of the bar reads
  // correctly. SetClipWindow takes (x0, y0, x1, y1) — y1/x1 are
  // exclusive upper bounds.
  char msg[48];
  int n = snprintf(msg, sizeof(msg), "Booting %s in %d s — any key halts",
                   bootModeIsGemdrive() ? "GEMDRIVE" : "Runner", sec_left);
  if (n < 0) msg[0] = '\0';
  u8g2_SetFont(ref, u8g2_font_squeezed_b7_tr);

  if (bar_w > 0) {
    // Filled (white) half: text in black (color 0).
    u8g2_SetClipWindow(ref, 0, y, bar_w, y + h);
    u8g2_SetDrawColor(ref, 0);
    u8g2_DrawStr(ref, 2, DISPLAY_HEIGHT - 1, msg);
  }
  if (bar_w < DISPLAY_WIDTH) {
    // Empty (black) half: text in white (color 1).
    u8g2_SetClipWindow(ref, bar_w, y, DISPLAY_WIDTH, y + h);
    u8g2_SetDrawColor(ref, 1);
    u8g2_DrawStr(ref, 2, DISPLAY_HEIGHT - 1, msg);
  }

  // Reset clip + state so subsequent draws are unaffected.
  u8g2_SetMaxClipWindow(ref);
  u8g2_SetDrawColor(ref, 1);
  u8g2_SetFont(ref, u8g2_font_amstrad_cpc_extended_8f);
}

// Polled from the main loop while the menu screen
// is up; on a state transition (host plugged in / unplugged) it
// overdraws just the USB CDC status line at MENU_USBCDC_ROW + 1
// rather than rebuilding the whole menu. Both display strings
// are 12 chars long so the overdraw fully covers the previous
// value with no stale tail bytes. Cheap when there's no change
// (one bool comparison).
static void refreshUsbCdcLine(void) {
  if (!menuScreenActive) return;
  bool attached = false;
  usbcdc_getStats(NULL, &attached);
  if ((int)attached == g_menuLastUsbCdcAttached) return;
  g_menuLastUsbCdcAttached = (int)attached;
  vt52Cursor(MENU_USBCDC_ROW + 1, 0);
  term_printString("  Status      : ");
  term_printString(attached ? "connected   " : "disconnected");
  // flip the lightbulb ("active") icon at the
  // USB CDC header in lock-step with the status text.
  drawIconCell(MENU_ICON_X, MENU_ICON_USB_YTOP,
               MENU_ICON_GLYPH_LIGHTBULB, attached);
  // Restore the cursor home position (right after the
  // "Select an option: " prompt on the bottom row) so the
  // overdraw doesn't leave it stranded over the USB CDC line.
  // "Select an option: " is 18 chars, so col 18 is the spot
  // the user expects to type into.
  vt52Cursor(TERM_SCREEN_SIZE_Y - 1, 18);
  display_refresh();
}

// Live-refresh of the Phystop row inside the GEMDRIVE block. The menu
// renders a "(waiting...)" placeholder at paint time because the m68k
// HELLO usually hasn't landed yet (the Pico boots first, the ST is
// still in TOS init). Once HELLO arrives this overdraws the line
// with the real value + optional (!) marker. Caches the last shown
// values so we only redraw on transition.
static int g_menuLastPhystopReady = -1;     // -1 = not yet drawn
static uint32_t g_menuLastPhystop = 0;
static int g_menuLastPhystopMismatch = -1;
static void refreshPhystopLine(void) {
  if (!menuScreenActive) return;
  uint32_t phystop = 0;
  bool mismatch = false;
  bool ready = gemdrive_getPhystop(&phystop, &mismatch);
  if ((int)ready == g_menuLastPhystopReady &&
      phystop == g_menuLastPhystop &&
      (int)mismatch == g_menuLastPhystopMismatch) {
    return;  // no change since last paint
  }
  g_menuLastPhystopReady = (int)ready;
  g_menuLastPhystop = phystop;
  g_menuLastPhystopMismatch = (int)mismatch;
  vt52Cursor(MENU_PHYSTOP_ROW, 0);
  char val[24];
  if (ready) {
    snprintf(val, sizeof(val), "0x%06X%s",
             (unsigned)phystop, mismatch ? " (!)" : "");
  } else {
    snprintf(val, sizeof(val), "(waiting...)");
  }
  char buf[48];
  snprintf(buf, sizeof(buf), "  Phystop     : %-16s", val);
  term_printString(buf);
  // Restore cursor to the prompt column on the bottom row, same as
  // refreshUsbCdcLine, so we don't leave the cursor stranded.
  vt52Cursor(TERM_SCREEN_SIZE_Y - 1, 18);
  display_refresh();
}

// Live-refresh of the Screenmem row. Same shape as
// refreshPhystopLine: cache the last shown value, only redraw on
// transition. No mismatch marker — this value is purely informational.
static int g_menuLastScreenmemReady = -1;
static uint32_t g_menuLastScreenmem = 0;
static void refreshScreenmemLine(void) {
  if (!menuScreenActive) return;
  uint32_t screenmem = 0;
  bool ready = gemdrive_getScreenmem(&screenmem);
  if ((int)ready == g_menuLastScreenmemReady &&
      screenmem == g_menuLastScreenmem) {
    return;
  }
  g_menuLastScreenmemReady = (int)ready;
  g_menuLastScreenmem = screenmem;
  vt52Cursor(MENU_SCREENMEM_ROW, 0);
  char val[24];
  if (ready) {
    snprintf(val, sizeof(val), "0x%06X", (unsigned)screenmem);
  } else {
    snprintf(val, sizeof(val), "(waiting...)");
  }
  char buf[48];
  snprintf(buf, sizeof(buf), "  Screenmem   : %-16s", val);
  term_printString(buf);
  vt52Cursor(TERM_SCREEN_SIZE_Y - 1, 18);
  display_refresh();
}

// --- Directory navigation pager (ported from md-drives-emulator) ------

#define NAV_LINES_PER_PAGE 16
#define NAV_LINES_PER_PAGE_OFFSET 4
enum navStatus {
  NAV_DIR_ERROR = -1,
  NAV_DIR_FIRST_TIME_OK = 0,
  NAV_DIR_NEXT_TIME_OK = 1,
  NAV_DIR_SELECTED = 2,
  NAV_DIR_CANCEL = 3,
};

typedef struct {
  uint16_t count;
  uint16_t selected;
  uint16_t page;
  char entries[MAX_ENTRIES_DIR][MAX_FILENAME_LENGTH + 1];
  char folderPath[MAX_FILENAME_LENGTH + 1];
  char topDir[MAX_FILENAME_LENGTH + 1];
} DirNavigation;

// 24.8 KB, so it exists only while the folder picker is open (upstream's
// pattern): allocated when [o] opens the picker, freed when it closes.
static DirNavigation *navState = NULL;

static bool navStateOpen(void) {
  if (navState != NULL) return true;
  navState = calloc(1, sizeof(DirNavigation));
  if (navState == NULL) {
    DPRINTF("Folder picker: cannot allocate %u bytes\n",
            (unsigned)sizeof(DirNavigation));
    return false;
  }
  return true;
}

static void navStateClose(void) {
  free(navState);
  navState = NULL;
}

// Filter: directories only — we list folders, never files. Hidden dotfiles
// are skipped. Mirrors the spirit of source's floppiesFilter for our case.
static bool foldersOnlyFilter(const char *name,
                                                   BYTE attr) {
  if (name[0] == '.') {
    return false;
  }
  return (attr & AM_DIR) != 0;
}

// Remove last path component (".." navigation).
static void pathUp(void) {
  char temp[MAX_FILENAME_LENGTH + 1];
  // One segment needs at least a separator and a character, so a path of
  // MAX_FILENAME_LENGTH cannot have more than half that many. This array
  // used to hold 256 pointers, 1 KB of stack for no reason.
  char *segments[(MAX_FILENAME_LENGTH / 2) + 1];
  int sp = 0;

  strncpy(temp, navState->folderPath, sizeof(temp));
  temp[sizeof(temp) - 1] = '\0';

  char *token = strtok(temp, "/");
  while (token) {
    if (strcmp(token, "..") == 0) {
      if (sp > 0) sp--;
    } else if (strcmp(token, "") != 0) {
      segments[sp++] = token;
    }
    token = strtok(NULL, "/");
  }

  if (sp == 0) {
    strcpy(navState->folderPath, "/");
  } else {
    char newPath[MAX_FILENAME_LENGTH + 1] = "";
    for (int i = 0; i < sp; ++i) {
      strlcat(newPath, "/", sizeof(newPath));
      strlcat(newPath, segments[i], sizeof(newPath));
    }
    if (newPath[0] != '/') {
      char tmp[MAX_FILENAME_LENGTH + 1];
      snprintf(tmp, sizeof(tmp), "/%s", newPath);
      strncpy(newPath, tmp, sizeof(newPath));
    }
    strncpy(navState->folderPath, newPath, sizeof(navState->folderPath));
    navState->folderPath[sizeof(navState->folderPath) - 1] = '\0';
  }
}

static void drawPage(uint16_t top_offset) {
  uint16_t start = navState->page * NAV_LINES_PER_PAGE;
  uint16_t end = start + NAV_LINES_PER_PAGE;
  if (end > navState->count) {
    end = navState->count;
  }

  for (uint16_t i = start; i < end; i++) {
    uint8_t row = i - start;
    vt52Cursor(row + top_offset, 0);
    term_printString(i == navState->selected ? ">" : " ");
    char buffer[TERM_SCREEN_SIZE_X + 1];
    snprintf(buffer, sizeof(buffer), " %-*s", TERM_SCREEN_SIZE_X - 2,
             navState->entries[i]);
    term_printString(buffer);
  }

  vt52Cursor(TERM_SCREEN_SIZE_Y - 3, 0);
  char infoBuffer[128];
  int totalPages =
      (navState->count + NAV_LINES_PER_PAGE - 1) / NAV_LINES_PER_PAGE;
  sprintf(infoBuffer, "Page %d/%d\n", navState->page + 1, totalPages);
  term_printString(infoBuffer);
  term_printString("Use cursor keys and RETURN to navigate.\n");
  term_printString("SPACE to confirm selection. ESC to exit");
}

static enum navStatus navigate_directory(
    bool first_time, bool dirs_only, char key, EntryFilterFn filter_fn,
    char top_folder[MAX_FILENAME_LENGTH + 1]) {
  enum navStatus status = NAV_DIR_ERROR;
  if (first_time) {
    DPRINTF("First time loading directory.\n");
    navState->count = 0;
    navState->selected = 0;
    navState->page = 0;
    if (top_folder != NULL) {
      strncpy(navState->topDir, top_folder, sizeof(navState->topDir));
      navState->topDir[sizeof(navState->topDir) - 1] = '\0';
    } else {
      strncpy(navState->topDir, "/", sizeof(navState->topDir));
      navState->topDir[sizeof(navState->topDir) - 1] = '\0';
    }
    memset(navState->entries, 0, sizeof(navState->entries));
    FRESULT result = sdcard_loadDirectory(
        (strlen(navState->folderPath) == 0) ? "/" : navState->folderPath,
        navState->entries, &navState->count, &navState->selected,
        &navState->page, dirs_only, filter_fn, navState->topDir);
    if (result != FR_OK) {
      term_printString("Error loading directory.\n");
    } else {
      status = NAV_DIR_FIRST_TIME_OK;
    }
  } else {
    DPRINTF("Next times loading directory.\n");
    status = NAV_DIR_NEXT_TIME_OK;
    int totalPages =
        (navState->count + NAV_LINES_PER_PAGE - 1) / NAV_LINES_PER_PAGE;
    switch (key) {
      case TERM_KEYBOARD_KEY_UP:
        if (navState->selected > 0) {
          navState->selected--;
        }
        break;
      case TERM_KEYBOARD_KEY_DOWN:
        if ((navState->selected < navState->count - 1) &&
            (navState->selected % NAV_LINES_PER_PAGE <
             NAV_LINES_PER_PAGE - 1)) {
          navState->selected++;
        }
        break;
      case TERM_KEYBOARD_KEY_LEFT:
        if (navState->page > 0) {
          navState->page--;
          navState->selected = navState->page * NAV_LINES_PER_PAGE;
        }
        break;
      case TERM_KEYBOARD_KEY_RIGHT:
        if (navState->page < (totalPages - 1)) {
          navState->page++;
          navState->selected = navState->page * NAV_LINES_PER_PAGE;
        }
        break;
      case '\r':
      case '\n': {
        if ((navState->entries[navState->selected]
                              [strlen(navState->entries[navState->selected]) -
                               1] == '/') ||
            (strcmp(navState->entries[navState->selected], "..") == 0)) {
          navState->count = 0;
          navState->page = 0;
          char newFolderPath[MAX_FILENAME_LENGTH + 1];
          size_t len = strlen(navState->folderPath);
          if (len > 0 && navState->folderPath[len - 1] != '/') {
            snprintf(newFolderPath, sizeof(newFolderPath), "%s/%s",
                     navState->folderPath,
                     navState->entries[navState->selected]);
          } else {
            snprintf(newFolderPath, sizeof(newFolderPath), "%s%s",
                     navState->folderPath,
                     navState->entries[navState->selected]);
          }
          strncpy(navState->folderPath, newFolderPath, sizeof(newFolderPath));
          pathUp();
          memset(navState->entries, 0, sizeof(navState->entries));
          navState->selected = 0;
          FRESULT result = sdcard_loadDirectory(
              navState->folderPath, navState->entries, &navState->count,
              &navState->selected, &navState->page, dirs_only, filter_fn,
              navState->topDir);
          if (result != FR_OK) {
            term_printString("Error loading directory.\n");
            status = NAV_DIR_ERROR;
          }
        }
        break;
      }
      case ' ': {
        status = NAV_DIR_SELECTED;
        break;
      }
      default:
        if (key >= 'a' && key <= 'z') {
          key = key - 'a' + 'A';
        }
        if (key >= 'A' && key <= 'Z') {
          status = key;
        }
        break;
    }
  }
  return status;
}

static bool settingIsTrue(const char *name) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), name);
  return entry != NULL && strcmp(entry->value, "true") == 0;
}

// Where the 16 KB go: an address typed with [R], or 0 for the usual place,
// which on a Falcon is one of two (cmdGemdriveRelocAddr).
static void relocText(char *value, size_t size) {
  SettingsConfigEntry *entry = settings_find_entry(
      aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_RELOC_ADDR);
  int addr = (entry != NULL) ? atoi(entry->value) : 0;
  if (addr != 0) {
    snprintf(value, size, "0x%06X", (unsigned)addr);
  } else if (!gemdrive_isFalcon()) {
    snprintf(value, size, "auto (screen-16KB)");
  } else if (settingIsTrue(ACONFIG_PARAM_GEMDRIVE_UNDER_SCREEN)) {
    snprintf(value, size, "2 (one screen mode)");
  } else {
    snprintf(value, size, "1 (all screen modes)");
  }
}

static void printRelocLine(void) {
  char value[24];
  relocText(value, sizeof(value));
  char line[TERM_SCREEN_SIZE_X + 1];
  snprintf(line, sizeof(line), "  [R]eloc addr: %-20s", value);
  term_printString(line);
}

// The menu may be up before the ST has said it is a Falcon.
static void refreshRelocLine(void) {
  if (!menuScreenActive || !gemdrive_isFalcon()) return;
  vt52Cursor(MENU_RELOC_ROW, 0);
  printRelocLine();
  vt52Cursor(TERM_SCREEN_SIZE_Y - 1, 18);
  display_refresh();
}

// The title of a question: while it is up, the menu's rows are not drawn again
// (the ST reset or the network up drew them over it). menu() ends it.
static void showQuestionTitle(void) {
  menuScreenActive = false;
  showTitle();
}

// Builds the menu — single GEMDRIVE block + bottom navigation strip.
// Layout follows the source's menu(): vt52Cursor positions, the F[o]lder/
// [D]rive labels, and the bottom "[G]EMDRIVE / [X] Return to Booster" line.
static void menu(void) {
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  menuScreenActive = true;

  showTitle();

  // Why the RP rebooted, when it was a crash or a hang. Row 1 is free.
  char bootLine[TERM_SCREEN_SIZE_X + 1];
  if (health_getBootLine(bootLine, sizeof(bootLine))) {
    vt52Cursor(1, 0);
    term_printString(bootLine);
  }

  // Folder + drive read straight from aconfig, like source/md-drives.
  vt52Cursor(2, 0);
  // The card's state goes on the header line, not a row of its own: the
  // section dividers are at fixed pixel rows and the status icons are
  // right-aligned per header row, so an extra line shifts every section below
  // into them. Kept short to clear the drive icon on the
  // right.
  term_printString(sdcard_isMounted() ? "GEMDRIVE   SD: mounted\n"
                                      : "GEMDRIVE   SD: NO CARD\n");

  SettingsConfigEntry *gemDriveFolder =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER);
  const char *folderValue =
      (gemDriveFolder != NULL && gemDriveFolder->value[0] != '\0')
          ? gemDriveFolder->value
          : "/devops";
  char *folderTail = right(folderValue, 24);
  term_printString("  F[o]lder    : ");
  term_printString((folderTail != NULL) ? folderTail : folderValue);
  if (folderTail != NULL) free(folderTail);

  SettingsConfigEntry *gemDriveDrive =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_DRIVE);
  const char *driveValue =
      (gemDriveDrive != NULL && gemDriveDrive->value[0] != '\0')
          ? gemDriveDrive->value
          : "C";
  term_printString("\n  [D]rive     : ");
  term_printString(driveValue);
  term_printString(":");

  term_printString("\n");
  printRelocLine();

  SettingsConfigEntry *memtopEntry =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_DEVOPS_MEMTOP);
  int memtop = (memtopEntry != NULL) ? atoi(memtopEntry->value) : 0;
  char memtopLine[48];
  if (memtop == 0) {
    snprintf(memtopLine, sizeof(memtopLine),
             "\n  Mem[t]op    : auto (matches reloc)");
  } else {
    snprintf(memtopLine, sizeof(memtopLine), "\n  Mem[t]op    : 0x%06X",
             (unsigned)memtop);
  }
  term_printString(memtopLine);

  // The GEMDRIVE Runner: what [G] launches. Toggled with [N].
  term_printString(gemdriveRunnerEnabled() ? "\n  Ru[n]ner    : on"
                                           : "\n  Ru[n]ner    : off");

  // Phystop row — read-only display of TOS' _phystop ($42E) value in
  // hex, with a `(!)` marker when it disagrees with the silicon's MMU
  // bank-config reading. The marker means a reset-resistant program
  // lowered phystop and survived warm reset; only a power-cycle
  // restores the correct value.
  //
  // ALWAYS print this row — even before the m68k HELLO has landed —
  // so the row layout below stays stable (the icon Y coordinates and
  // MENU_USBCDC_ROW assume Phystop is here). refreshPhystopLine()
  // overdraws the value once HELLO arrives (called from the main loop
  // and from emul_onGemdriveHello).
  uint32_t phystop = 0;
  bool phystopMismatch = false;
  bool phystopReady = gemdrive_getPhystop(&phystop, &phystopMismatch);
  char phystopVal[24];
  if (phystopReady) {
    snprintf(phystopVal, sizeof(phystopVal), "0x%06X%s",
             (unsigned)phystop, phystopMismatch ? " (!)" : "");
  } else {
    snprintf(phystopVal, sizeof(phystopVal), "(waiting...)");
  }
  char phystopLine[48];
  snprintf(phystopLine, sizeof(phystopLine),
           "\n  Phystop     : %-16s", phystopVal);
  term_printString(phystopLine);

  // Screenmem row — read-only display of XBIOS Logbase / _v_bas_ad
  // ($44E) at HELLO time. Same always-paint pattern as Phystop so
  // the icon Y-tops + MENU_USBCDC_ROW below stay correct;
  // refreshScreenmemLine() overdraws once HELLO arrives.
  uint32_t screenmem = 0;
  bool screenmemReady = gemdrive_getScreenmem(&screenmem);
  char screenmemVal[24];
  if (screenmemReady) {
    snprintf(screenmemVal, sizeof(screenmemVal), "0x%06X",
             (unsigned)screenmem);
  } else {
    snprintf(screenmemVal, sizeof(screenmemVal), "(waiting...)");
  }
  char screenmemLine[48];
  snprintf(screenmemLine, sizeof(screenmemLine),
           "\n  Screenmem   : %-16s", screenmemVal);
  term_printString(screenmemLine);

  term_printString("\n\n");

  // Advanced Runner hook vector — Toggleable via [V].
  // lifted out of the GEMDRIVE block onto its own
  // top-level row so the menu reads as three distinct config groups
  // (GEMDRIVE / Adv Vector / API Endpoint) rather than a wall of
  // GEMDRIVE-prefixed sub-items.
  SettingsConfigEntry *advHookEntry = settings_find_entry(
      aconfig_getContext(), ACONFIG_PARAM_ADV_HOOK_VECTOR);
  const char *advHookValue =
      (advHookEntry != NULL && advHookEntry->value[0] != '\0')
          ? advHookEntry->value
          : "vbl";
  const char *advHookDisplay = (strcmp(advHookValue, "etv_timer") == 0)
                                   ? "etv_timer ($400)"
                                   : "vbl ($70)";
  term_printString("Adv [V]ector\n");
  term_printString("  Hook        : ");
  term_printString(advHookDisplay);
  term_printString("\n\n");

  // Remote HTTP API endpoint. Show the leased IP and the
  // mDNS hostname so the user can hit it from a PC without guessing.
  ip_addr_t apiIp = network_getCurrentIp();
  SettingsConfigEntry *hostnameEntry =
      settings_find_entry(gconfig_getContext(), PARAM_HOSTNAME);
  const char *hostname =
      (hostnameEntry != NULL && hostnameEntry->value[0] != '\0')
          ? hostnameEntry->value
          : "sidecart";
  char urlLine[80];
  char ipLine[80];
  snprintf(urlLine, sizeof(urlLine), "  URL         : http://%s.local/",
           hostname);
  // A rejected static configuration has to be visible here: the menu is where
  // the setting gets fixed, so silently running on DHCP would hide the reason
  // the chosen address never appeared.
  const char *staticReason = NULL;
  bool staticRejected = network_getStaticConfigRejected(&staticReason);
  if (apiIp.addr != 0) {
    snprintf(ipLine, sizeof(ipLine), "  IP address  : %s%s%s",
             ipaddr_ntoa(&apiIp), staticRejected ? " DHCP: " : "",
             staticRejected ? staticReason : "");
  } else if (staticRejected) {
    snprintf(ipLine, sizeof(ipLine), "  IP address  : (no IP) DHCP: %s",
             staticReason);
  } else {
    snprintf(ipLine, sizeof(ipLine), "  IP address  : (no IP)");
  }
  term_printString("API Endpoint\n");
  term_printString(urlLine);
  term_printString("\n");
  term_printString(ipLine);

  // USB CDC connection status. Painted at a fixed
  // row so refreshUsbCdcLine() (called from the main loop) can
  // overdraw the status text in place when the host attaches /
  // detaches without rebuilding the rest of the menu.
  bool usbAttached = false;
  usbcdc_getStats(NULL, &usbAttached);
  g_menuLastUsbCdcAttached = (int)usbAttached;
  vt52Cursor(MENU_USBCDC_ROW, 0);
  term_printString("USB CDC (Debug serial)");
  vt52Cursor(MENU_USBCDC_ROW + 1, 0);
  term_printString("  Status      : ");
  term_printString(usbAttached ? "connected   " : "disconnected");

  vt52Cursor(TERM_SCREEN_SIZE_Y - 2, 0);
  term_printString("[G]EMDRIVE  r[U]nner  [X] Booster");

  vt52Cursor(TERM_SCREEN_SIZE_Y - 1, 0);
  term_printString("Select an option: ");

  // overlay u8g2 dividers + icons AFTER all term
  // writes are done so the term renderer doesn't clobber them.
  // Frames around config groups are NOT drawn here because
  // vertical borders would slice through character columns and
  // corrupt the text. Framed sections would need the term renderer to
  // know about them.
  drawMenuDividers();
  drawMenuStatusIcons();

  refreshSetupInfoLine();
}

static void showCounter(int cdown) {
  if (cdown > 0) {
    // animated progress bar on the bottom strip
    // instead of plain text. Visual + textual at once.
    drawCountdownBar(cdown, BOOT_COUNTDOWN_SECONDS);
  } else {
    showTitle();
    drawSetupInfoLine("Booting... Please wait...");
  }
}

// --- Command handlers (single-key dispatch) ----------------------------

// [G]EMDRIVE — GEMDRIVE on the Atari ST. With the GEMDRIVE Runner on
// ([N]), also the Runner, served from the GEM desktop by DEVOPS.ACC.
// [G] and [U] make the m68k install GEMDRIVE at the address the RP computed
// from the ST's HELLO, which the ST sends only at cold boot. After the RP
// reboots while the ST keeps running (a crash, SELECT, a flash) no HELLO
// arrives, the address is not published, and launching would halt the ST
// with "Reloc/stack overlap". Until then it only worked because the previous
// run's shared variables survived in uncleared RAM.
static bool emul_canLaunch(void) {
  haltCountdown = true;
  // Without a card there is nothing to emulate a drive from, and both modes
  // would come up broken. Refuse and say so; sdcard_pollRemount keeps trying,
  // so inserting one clears this within a couple of seconds.
  if (!sdcard_isMounted()) {
    DPRINTF("Launch refused: no SD card mounted\n");
    launchNeedsSdCard = true;
    restartCountdownOnHello = countdownLaunching;
    menu();
    display_refresh();
    return false;
  }
  if (gemdrive_getPhystop(NULL, NULL)) return true;
  DPRINTF("Launch refused: no HELLO from the ST since the RP booted\n");
  launchNeedsStReset = true;
  restartCountdownOnHello = countdownLaunching;
  // Redraw the whole menu: the countdown path has already cleared the screen
  // for "Booting...". menu() paints the refusal on the bottom strip.
  menu();
  display_refresh();
  return false;
}

void cmdGemdrive(const char *arg) {
  (void)arg;
  if (!emul_canLaunch()) return;
  haltCountdown = true;
  menuScreenActive = false;
  showTitle();
  term_printString("\n\n");
  term_printString("Launching DevOps on the Atari ST...\n");
  rememberBootMode("G");
  unsigned int start = DISPLAY_COMMAND_START;
  if (gemdriveRunnerEnabled()) {
    // The GEMDRIVE Runner: the Runner's interrupt hook stays resident too,
    // the ST boots on through the AUTO folder to the desktop, and
    // DEVOPS.ACC serves the foreground commands from there. Written before
    // the ST boots GEM, which loads accessories once, at startup.
    if (!runner_installAccessory()) {
      term_printString("Could not write " RUNNER_ACC_NAME
                       " to the GEMDRIVE folder.\n");
    }
    runnerActive = true;
    runnerTsrMode = true;
    start = DISPLAY_COMMAND_START_TSR;
  } else {
    // Plain GEMDRIVE: take back the accessory the GEMDRIVE Runner wrote, or
    // GEM would load it with nothing to serve.
    runner_removeAccessory();
  }
  // commit firmware mode (debug-byte filter starts
  // accepting captures from this point on).
  emul_enterFirmwareMode();
  SEND_COMMAND_TO_DISPLAY(start);
}

// [U] launches Runner mode. Same shape as cmdGemdrive but sends
// DISPLAY_COMMAND_START_RUNNER, which the m68k's check_commands
// dispatch maps to runner_function (jmp RUNNER_BLOB). GEMDRIVE
// gets installed inline by gemdrive_install (deferred from boot)
// — the Runner runs alongside it, in foreground.
void cmdRunner(const char *arg) {
  (void)arg;
  if (!emul_canLaunch()) return;
  haltCountdown = true;
  menuScreenActive = false;
  showTitle();
  term_printString("\n\n");
  term_printString("Launching DevOps Runner on the Atari ST...\n");
  // Flip the RP-side active flag so GET /api/v1/runner answers
  // "active": true even though the m68k Runner can't write a
  // handshake into the read-only cartridge area.
  runnerActive = true;
  rememberBootMode("U");
  // commit firmware mode (enables the debug-byte
  // capture filter for the rest of the session).
  emul_enterFirmwareMode();
  SEND_COMMAND_TO_DISPLAY(DISPLAY_COMMAND_START_RUNNER);
}

void cmdBooster(const char *arg) {
  (void)arg;
  showTitle();
  term_printString("\n\n");
  term_printString("Launching Booster app...\n");
  term_printString("The computer will boot shortly...\n\n");
  term_printString("If it doesn't boot, power it on and off.\n");
  haltCountdown = true;
  menuScreenActive = false;
  resetDeviceAtBoot = false;  // Jump to the booster app
  keepActive = false;
}

// Draws the menu again, after a refused answer or ESC.
void cmdMenu(const char *arg) {
  (void)arg;
  haltCountdown = true;
  navStateClose();
  menu();
}

// Folder picker — directly ported from md-drives-emulator's
// cmdGemdriveFolder. First press of [O] paints the SD card directory at
// the currently configured folder; subsequent keystrokes (arrows / RETURN
// / SPACE) come back through TERM_COMMAND_LEVEL_COMMAND_SINGLE_KEY_REENTRY
// and drive navigate_directory.
void cmdGemdriveFolder(const char *arg) {
  haltCountdown = true;
  enum navStatus status = NAV_DIR_ERROR;
  switch (term_getCommandLevel()) {
    case TERM_COMMAND_LEVEL_SINGLE_KEY: {
      DPRINTF("Folder picker entering reentry mode.\n");
      if (!navStateOpen()) {
        drawSetupInfoLine("Not enough memory to open the folder picker.");
        display_refresh();
        return;
      }
      SettingsConfigEntry *gemDriveFolder = settings_find_entry(
          aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER);
      const char *seed =
          (gemDriveFolder != NULL && gemDriveFolder->value[0] != '\0')
              ? gemDriveFolder->value
              : "/";
      strncpy(navState->folderPath, seed, sizeof(navState->folderPath));
      navState->folderPath[sizeof(navState->folderPath) - 1] = '\0';
      term_setCommandLevel(TERM_COMMAND_LEVEL_COMMAND_SINGLE_KEY_REENTRY);
      status = navigate_directory(true, true, '\0', foldersOnlyFilter, NULL);
      break;
    }
    case TERM_COMMAND_LEVEL_COMMAND_SINGLE_KEY_REENTRY: {
      DPRINTF("Folder picker key: %d\n", arg[0]);
      char key = arg[0];
      // ESC cancels the picker and returns to the menu.
      if (key == 27) {
        navStateClose();
        term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
        menu();
        return;
      }
      if (navState == NULL) {
        term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
        menu();
        return;
      }
      status = navigate_directory(false, true, key, foldersOnlyFilter, NULL);
      break;
    }
    default:
      break;
  }
  switch (status) {
    case NAV_DIR_FIRST_TIME_OK:
    case NAV_DIR_NEXT_TIME_OK: {
      showQuestionTitle();
      term_printString("\nFolder in the micro SD card: ");
      term_printString(navState->folderPath);
      drawPage(NAV_LINES_PER_PAGE_OFFSET);
      break;
    }
    case NAV_DIR_SELECTED: {
      settings_put_string(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER,
                          navState->folderPath);
      (void)saveAppSettings();
      navStateClose();
      term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
      menu();
      break;
    }
    case NAV_DIR_ERROR: {
      navStateClose();
      term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
      menu();
      drawSetupInfoLine("Could not read the folder from the SD card.");
      display_refresh();
      break;
    }
    default:
      break;
  }
}

// Drive picker — verbatim adaptation of source's cmdGemdriveDrive.
void cmdGemdriveDrive(const char *arg) {
  haltCountdown = true;
  if (term_getCommandLevel() == TERM_COMMAND_LEVEL_SINGLE_KEY) {
    showQuestionTitle();
    term_printString("\n\n");
    term_printString("Enter the drive (C to Z):\n\n> ");
    term_setCommandLevel(TERM_COMMAND_LEVEL_DATA_INPUT);
    return;
  }
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  const char *input = (arg != NULL) ? arg : "";
  if (!isValidDrive(input)) {
    term_printString("Invalid drive. Press SPACE to continue...\n");
    return;
  }
  char driveBuffer[2] = {(char)toupper((unsigned char)input[0]), '\0'};
  settings_put_string(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_DRIVE,
                      driveBuffer);
  (void)saveAppSettings();
  gemdrive_publishSettings();
  menu();
}

// An ST address typed in the menu for the relocation or _memtop: hex (0x...)
// or decimal, spaces around it allowed, and nothing else. 0 means "auto".
// The value has to be even (the 68000 takes an address error on an odd one),
// at or above $800 (below is the system's), and with `span` bytes above it
// inside the ST's RAM: phystop once the ST has reported it, 16 MB until then.
// Returns NULL when it is good, or what is wrong with it.
static const char *parseStAddress(const char *input, uint32_t span,
                                  uint32_t *out) {
  while (*input == ' ' || *input == '\t') input++;
  if (input[0] == '\0' || strcasecmp(input, "auto") == 0) {
    *out = 0;
    return NULL;
  }
  bool hex = input[0] == '0' && (input[1] == 'x' || input[1] == 'X');
  if (!isxdigit((unsigned char)input[hex ? 2 : 0])) return "not a number";
  char *end = NULL;
  unsigned long value = strtoul(input, &end, hex ? 16 : 10);
  while (*end == ' ' || *end == '\t') end++;
  if (*end != '\0') return "not a number";
  if (value == 0) {
    *out = 0;
    return NULL;
  }
  if (value & 1u) return "odd";
  if (value < 0x800u) return "below $800";
  uint32_t top = 0x1000000u;  // 24-bit, until the ST reports its RAM
  uint32_t phystop = 0;
  bool mismatch = false;
  if (gemdrive_getPhystop(&phystop, &mismatch) && phystop != 0) top = phystop;
  if (value > top || span > top - value) return "past the end of RAM";
  *out = (uint32_t)value;
  return NULL;
}

// Reloc-address picker. Same single-key → data-input pattern as drive.
// Accepts hex (0x...) or decimal. 0 / "auto" / empty restores the default.
void cmdGemdriveRelocAddr(const char *arg) {
  haltCountdown = true;
  if (term_getCommandLevel() == TERM_COMMAND_LEVEL_SINGLE_KEY) {
    showQuestionTitle();
    term_printString("\n\n");
    if (gemdrive_isFalcon()) {
      term_printString(
          "Where should DevOps keep its 16 KB?\n\n"
          "A Falcon needs the memory under the\n"
          "screen to change the screen mode.\n\n"
          "1 Below the largest screen (default)\n"
          "  All screen modes work. Programs have\n"
          "  some 600 KB less in one piece.\n\n"
          "2 Right under the screen\n"
          "  More memory for a program, but TOS\n"
          "  refuses to change the screen mode.\n\n"
          "Or type an address (hex 0x...).\n\n> ");
    } else {
      term_printString("Enter the relocation address (hex 0x...):\n");
      term_printString("Use 0 or empty for auto (screen-16KB).\n\n> ");
    }
    term_setCommandLevel(TERM_COMMAND_LEVEL_DATA_INPUT);
    return;
  }
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  uint32_t value = 0;
  if (arg == NULL) arg = "";
  // A Falcon's two places; 0 and empty are the first, the default.
  bool falcon = gemdrive_isFalcon();
  bool second = falcon && strcmp(arg, "2") == 0;
  if (second || (falcon && strcmp(arg, "1") == 0)) arg = "0";
  // GEMDRIVE and the Runner take the 16 KB from the relocation address up.
  const char *why = parseStAddress(arg, GEMDRIVE_DEFAULT_OFFSET_BYTES, &value);
  if (why != NULL) {
    term_printString("Invalid address (");
    term_printString(why);
    term_printString("). Press SPACE to continue...\n");
    return;
  }
  if (falcon) {
    settings_put_bool(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_UNDER_SCREEN,
                      second);
  }
  settings_put_integer(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_RELOC_ADDR,
                       (int)value);
  (void)saveAppSettings();
  gemdrive_publishSettings();
  menu();
}

// Memtop picker. Same shape as the reloc one. 0 mirrors reloc by default.
void cmdGemdriveMemtop(const char *arg) {
  haltCountdown = true;
  if (term_getCommandLevel() == TERM_COMMAND_LEVEL_SINGLE_KEY) {
    showQuestionTitle();
    term_printString("\n\n");
    term_printString("Enter the _memtop value (hex 0x...):\n");
    term_printString("Use 0 or empty to follow the reloc address.\n\n> ");
    term_setCommandLevel(TERM_COMMAND_LEVEL_DATA_INPUT);
    return;
  }
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  uint32_t value = 0;
  const char *why = parseStAddress((arg != NULL) ? arg : "", 0, &value);
  if (why != NULL) {
    term_printString("Invalid memtop (");
    term_printString(why);
    term_printString("). Press SPACE to continue...\n");
    return;
  }
  settings_put_integer(aconfig_getContext(), ACONFIG_PARAM_DEVOPS_MEMTOP,
                       (int)value);
  (void)saveAppSettings();
  gemdrive_publishSettings();
  menu();
}

// Advanced Runner hook-vector toggle. Single keypress
// cycles between "vbl" and "etv_timer" — no data-input flow because
// only two values are valid. The m68k reads slot 16 once at
// runner_post_reloc, so the new value is published straight away.
void cmdAdvHookVector(const char *arg) {
  (void)arg;
  haltCountdown = true;
  SettingsConfigEntry *entry = settings_find_entry(
      aconfig_getContext(), ACONFIG_PARAM_ADV_HOOK_VECTOR);
  const char *current = (entry != NULL && entry->value[0] != '\0')
                            ? entry->value
                            : "vbl";
  const char *next =
      (strcmp(current, "etv_timer") == 0) ? "vbl" : "etv_timer";
  settings_put_string(aconfig_getContext(), ACONFIG_PARAM_ADV_HOOK_VECTOR,
                      next);
  (void)saveAppSettings();
  gemdrive_publishSettings();
  menu();
}

// [N] turns the GEMDRIVE Runner on or off: whether [G] also serves the
// Runner's commands from the desktop, through DEVOPS.ACC.
void cmdGemdriveRunner(const char *arg) {
  (void)arg;
  haltCountdown = true;
  settings_put_bool(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_RUNNER,
                    !gemdriveRunnerEnabled());
  (void)saveAppSettings();
  menu();
}

// (Hidden settings sub-menu and raw aconfig poke verbs were retired
// to avoid silent flash-mutation footguns from terminal-noise input.
// The settings persistence path is still in place — it just isn't
// reachable from the menu prompt anymore. Edit aconfig directly via
// the Booster app if you need to override defaults.)

// This section contains the functions that are called from the main loop

static bool getKeepActive() { return keepActive; }

static bool getResetDevice() { return resetDeviceAtBoot; }

static void preinit() {
  // Initialize the terminal
  term_init();

  // Clear the screen
  term_clearScreen();

  // Show the title
  showTitle();
  term_printString("\n\n");
  term_printString("Configuring network... please wait...\n");

  display_refresh();
}

void failure(const char *message) {
  // Initialize the terminal
  term_init();

  // Clear the screen
  term_clearScreen();

  // Show the title
  showTitle();
  term_printString("\n\n");
  term_printString(message);

  display_refresh();
}

static void init(void) {
  // Set the command table
  term_setCommands(commands, numCommands);

  // Clear the screen
  term_clearScreen();

  // Display the menu
  menu();

  // Example 1: Move the cursor up one line.
  // VT52 sequence: ESC A (moves cursor up)
  // The escape sequence "\x1BA" will move the cursor up one line.
  // term_printString("\x1B" "A");
  // After moving up, print text that overwrites part of the previous line.
  // term_printString("Line 2 (modified by ESC A)\n");

  // Example 2: Move the cursor right one character.
  // VT52 sequence: ESC C (moves cursor right)
  // term_printString("\x1B" "C");
  // term_printString(" <-- Moved right with ESC C\n");

  // Example 3: Direct cursor addressing.
  // VT52 direct addressing uses ESC Y <row> <col>, where:
  //   row_char = row + 0x20, col_char = col + 0x20.
  // For instance, to move the cursor to row 0, column 10:
  //   row: 0 -> 0x20 (' ')
  //   col: 10 -> 0x20 + 10 = 0x2A ('*')
  // term_printString("\x1B" "Y" "\x20" "\x2A");
  // term_printString("Text at row 0, column 10 via ESC Y\n");

  // term_printString("\x1B" "Y" "\x2A" "\x20");

  display_refresh();
}

void emul_start() {
  // Decode why the RP started and paint the stack for the high-water
  // mark, then arm the watchdog. From here a hang reboots the RP.
  health_init();
  health_watchdogStart();
#if defined(_DEBUG) && (_DEBUG != 0)
  devhooks_setAppHandler(emul_devhooksApp);
#endif

  // Bring up the USB CDC sink for the debugcap ring.
  // Idempotent stdio_init_all + detaches stdio from CDC so DPRINTF
  // stays UART-only and the CDC interface is the dedicated raw-byte
  // channel for captured debug bytes.
  usbcdc_init();

  // The anatomy of an app or microfirmware is as follows:
  // - The driver code running in the remote device (the computer)
  // - the driver code running in the host device (the rp2040/rp2350)
  //
  // The driver code running in the remote device is responsible for:
  // 1. Perform the emulation of the device (ex: a ROM cartridge)
  // 2. Handle the communication with the host device
  // 3. Handle the configuration of the driver (ex: the ROM file to load)
  // 4. Handle the communication with the user (ex: the terminal)
  //
  // The driver code running in the host device is responsible for:
  // 1. Handle the communication with the remote device
  // 2. Handle the configuration of the driver (ex: the ROM file to load)
  // 3. Handle the communication with the user (ex: the terminal)
  //
  // Hence, we effectively have two drivers running in two different devices
  // with different architectures and capabilities.
  //
  // Please read the documentation to learn to use the communication protocol
  // between the two devices in the tprotocol.h file.
  //

  // 1. Check if the host device must be initialized to perform the emulation
  //    of the device, or start in setup/configuration mode
  SettingsConfigEntry *appMode =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_MODE);
  int appModeValue = APP_MODE_SETUP;  // Setup menu
  if (appMode == NULL) {
    DPRINTF(
        "APP_MODE_SETUP not found in the configuration. Using default value\n");
  } else {
    appModeValue = atoi(appMode->value);
    DPRINTF("Start emulation in mode: %i\n", appModeValue);
  }

  // 2. Initialiaze the normal operation of the app, unless the configuration
  // option says to start the config app Or a SELECT button is (or was) pressed
  // to start the configuration section of the app

  // In this example, the flow will always start the configuration app first
  // The ROM Emulator app for example will check here if the start directly
  // in emulation mode is needed or not

  // 3. If we are here, it means the app is not in emulation mode, but in
  // setup/configuration mode

  // As a rule of thumb, the remote device (the computer) driver code must
  // be copied to the RAM of the host device where the emulation will take
  // place.
  // The code is stored as an array in the target_firmware.h file
  //
  // Copy the terminal firmware to RAM
  COPY_FIRMWARE_TO_RAM((uint16_t *)target_firmware, target_firmware_length);
#if defined(_DEBUG) && (_DEBUG != 0)
  // The ST must see exactly the generated image.
  if (memcmp((const void *)&__rom_in_ram_start__, target_firmware,
             (size_t)target_firmware_length * sizeof(uint16_t)) != 0) {
    DPRINTF("ERROR: cartridge image in RAM does not match target_firmware\n");
  } else {
    DPRINTF("Cartridge image in RAM verified (%u words)\n",
            (unsigned)target_firmware_length);
  }
  // Nothing from a previous run may survive past the end of the image.
  {
    const uint8_t *window = (const uint8_t *)&__rom_in_ram_start__;
    size_t used = (size_t)target_firmware_length * sizeof(uint16_t);
    size_t leftovers = 0;
    for (size_t i = used; i < ROM_SIZE_BYTES * ROM_BANKS; i++) {
      if (window[i] != 0) leftovers++;
    }
    DPRINTF("Cartridge window after the image: %u non-zero bytes\n",
            (unsigned)leftovers);
  }
#endif

  // Initialize the cartridge ROM4 read engine. ROM4 reads are served entirely
  // by chained DMAs feeding the PIO TX FIFO — no CPU/IRQ involvement.
  // Without this engine the cartridge image is unreadable from the m68k,
  // so a failure here is fatal: panic instead of stumbling on with a half-
  // configured PIO/DMA setup.
  if (init_romemul(false) < 0) {
    panic("init_romemul failed: PIO/DMA claim or program load returned <0");
  }

  // Bring up the ROM3 command capture (PIO + DMA ring on GPIO 26) and the
  // command handler that polls the ring, parses the protocol, and dispatches
  // each command to the registered callbacks. commemul is similarly load-
  // bearing — without it the m68k can issue commands but the RP never sees
  // them, so any non-OK return is fatal.
  if (commemul_init() < 0) {
    panic("commemul_init failed: PIO/DMA claim or program load returned <0");
  }
  chandler_init();
  chandler_addCB(term_command_cb);

  // Register GEMDRIVE before the cartridge boots — the m68k issues
  // CMD_GEMDRIVE_HELLO from CA_INIT (bit 27, after GEMDOS init), which
  // happens once the ST is powered on. The callback computes the
  // effective relocation address / _memtop value from aconfig overrides
  // (or the default place, gemdrive_publishSettings) and publishes them via shared
  // variables before send_sync's random-token ack returns to the m68k.
  gemdrive_init();

  // Register the Runner's chandler callback — receives
  // RUNNER_CMD_DONE_EXECUTE (and future report-back commands) the
  // m68k Runner publishes via send_sync.
  runner_init();

  // Publish the rom4 area before the ST can look for it.
  rom4_init();

  // After this point, the remote computer can execute the code

  // 4. During the setup/configuration mode, the driver code must interact
  // with the user to configure the device. To simplify the process, the
  // terminal emulator is used to interact with the user.
  // The terminal emulator is a simple text-based interface that allows the
  // user to configure the device using text commands.
  // If you want to use a custom app in the remote computer, you can do it.
  // But it's easier to debug and code in the rp2040

  // Initialize the display
  display_setupU8g2();

  // 5. Init the sd card
  // Most of the apps or microfirmwares will need to read and write files
  // to the SD card. The SD card is used to store the ROM, floppies, even
  // full hard disk files, configuration files, and other data.
  // The SD card is initialized here. If the SD card is not present, the
  // app continues and reports SD status in the terminal menu.
  // Each app or microfirmware must have a folder in the SD card where the
  // files are stored. The folder name is defined in the configuration.
  // If there is no folder in the micro SD card, the app will create it.

  // Static: it lives for the whole run and FATFS carries a sector buffer.
  static FATFS fsys;
  SettingsConfigEntry *folder =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_FOLDER);
  char *folderName = "/devops";
  if (folder == NULL) {
    DPRINTF("FOLDER not found in the configuration. Using default value\n");
  } else if (strcmp(folder->value, "/test") == 0) {
    // Up to v1.1.0 the default was the template's "/test", which md-devops
    // never used. Move stored settings to "/devops"; the folder is created
    // below if it does not exist.
    DPRINTF("FOLDER was /test; changing it to /devops\n");
    settings_put_string(aconfig_getContext(), ACONFIG_PARAM_FOLDER, "/devops");
    (void)saveAppSettings();
  } else {
    DPRINTF("FOLDER: %s\n", folder->value);
    folderName = folder->value;
  }
  int sdcardErr = sdcard_initFilesystem(&fsys, folderName);
  if (sdcardErr != SDCARD_INIT_OK) {
    DPRINTF("SD card unavailable (error %i). Continuing without SD.\n",
            sdcardErr);
  } else {
    DPRINTF("SD card found & initialized\n");
    // Also ensure the GEMDRIVE folder exists. When the user boots a
    // fresh card, the directory configured by GEMDRIVE_FOLDER (default
    // "/devops") is missing, and Fsfirst / Fopen fail with FR_NO_PATH
    // even though the SD itself is mounted. Mirrors what the
    // md-drives-emulator firmware does at boot.
    SettingsConfigEntry *gemdriveFolder = settings_find_entry(
        aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER);
    const char *gemdriveFolderName =
        (gemdriveFolder != NULL) ? gemdriveFolder->value : "/devops";
    sdcard_status_t gemdriveStatus = sdcard_ensureFolder(gemdriveFolderName);
    if (gemdriveStatus != SDCARD_INIT_OK) {
      DPRINTF("GEMDRIVE folder '%s' could not be ensured (status %i)\n",
              gemdriveFolderName, gemdriveStatus);
    } else {
      DPRINTF("GEMDRIVE folder '%s' ready.\n", gemdriveFolderName);
    }
  }

  // A failing card can take a few seconds to give up.
  health_feed();

  // Initialize the display again (in case the terminal emulator changed it)
  display_setupU8g2();

  // Pre-init the stuff
  // In this example it only prints the please wait message, but can be used as
  // a place to put other code that needs to be run before the network is
  // initialized
  preinit();

  // 6. Configure the SELECT button and register the reset callbacks.
  //    Short press → reset_device. Long press (≥ SELECT_LONG_RESET ms)
  //    → reset_deviceAndEraseFlash. Edge detection + debounce + long-
  //    press timing run in the foreground via select_checkPushReset(),
  //    polled from the main loop below and from emul_pollTick during a
  //    connect — Core 1 stays idle here, since launching it interferes
  //    with the cyw43_arch_wait_for_work_until poll the main loop relies
  //    on for Wi-Fi service.
  //
  //    This has to come **before** the network, not after it: the boot
  //    connect can take three attempts of 30 s, and until the button is
  //    configured it does nothing at all. A device that cannot reach its
  //    access point was exactly the case where a factory reset was needed
  //    and could not be asked for.
  select_configure();
  select_setResetCallback(reset_device);
  select_setLongResetCallback(reset_deviceAndEraseFlash);

  // 7. Init the network, if needed
  // It's always a good idea to wait for the network to be ready
  // Get the WiFi mode from the settings
  // If you are developing code that does not use the network, you can
  // comment this section
  // It's important to note that the network parameters are taken from the
  // global configuration of the Booster app. The network parameters are
  // ready only for the microfirmware apps.
  SettingsConfigEntry *wifiMode =
      settings_find_entry(gconfig_getContext(), PARAM_WIFI_MODE);
  wifi_mode_t wifiModeValue = WIFI_MODE_STA;
  if (wifiMode == NULL) {
    DPRINTF("No WiFi mode found in the settings. No initializing.\n");
  } else {
    wifiModeValue = (wifi_mode_t)atoi(wifiMode->value);
    if (wifiModeValue != WIFI_MODE_AP) {
      DPRINTF("WiFi mode is STA\n");
      wifiModeValue = WIFI_MODE_STA;
      int err = network_wifiInit(wifiModeValue);
      // Loading the radio firmware takes a while.
      health_feed();
      if (err != 0) {
        DPRINTF("Error initializing the network: %i. No initializing.\n", err);
      } else {
        // Drain commands and run the terminal loop during WiFi polling so
        // commands sent during the (potentially multi-second) connect don't
        // pile up in the ROM3 ring.
        network_setPollingCallback(emul_pollTick);
        // Connect to the WiFi network
        int maxAttempts = 3;  // or any other number defined elsewhere
        int attempt = 0;
        err = NETWORK_WIFI_STA_CONN_ERR_TIMEOUT;

        while ((attempt < maxAttempts) &&
               (err == NETWORK_WIFI_STA_CONN_ERR_TIMEOUT)) {
          err = network_wifiStaConnect();
          attempt++;

          if ((err > 0) && (err < NETWORK_WIFI_STA_CONN_ERR_TIMEOUT)) {
            DPRINTF("Error connecting to the WiFi network: %i\n", err);
          }
        }

        if (err == NETWORK_WIFI_STA_CONN_ERR_TIMEOUT) {
          DPRINTF("Timeout connecting to the WiFi network after %d attempts\n",
                  maxAttempts);
          // Optionally, return an error code here.
        }
        network_setPollingCallback(NULL);

        // Remote HTTP Management API. Started right after
        // Wi-Fi association so it's reachable from the menu phase.
        // Earlier builds deferred this to firmware launch because of
        // an ST-side crash; that turned out to be RAM pressure (the
        // per-conn pool was 47 KB of BSS, pushing the heap into the
        // ROM-in-RAM region). Shrinking the pool to ~5 KB fixed it;
        // the handlers were also moved to RAM at the time, which only
        // added pressure and has since been undone (the download data
        // path stays in RAM for speed). Idempotent —
        // safe even if Wi-Fi connect timed out.
        http_server_init();
      }
    } else {
      DPRINTF("WiFi mode is AP. No initializing.\n");
    }
  }

  // Crash-loop guard: after repeated crash reboots, stay in the menu
  // instead of autobooting into whatever keeps crashing.
  if (health_isCrashLoop()) {
    haltCountdown = true;
  }

  // 8. Now complete the terminal emulator initialization
  // The terminal emulator is used to interact with the user to configure the
  // device.
  init();

  // Blink on
#ifdef BLINK_H
  blink_on();
#endif

  // 9. Start the main loop
  // The main loop is the core of the app. It is responsible for running the
  // app, handling the user input, and performing the tasks of the app.
  // The main loop runs until the user decides to exit.
  // For testing purposes, this app only shows commands to manage the settings
  DPRINTF("Start the app loop here\n");
  lastCountdownTick = get_absolute_time();
  while (getKeepActive()) {
    health_feed();
    health_setPhase(HEALTH_PHASE_MAIN_LOOP);
    // Drain the ROM3 command ring → dispatch to registered callbacks. First,
    // before the wait below: the ST blocks on its answer, and nothing here
    // wakes the wait early for a cartridge command, so a command that arrived
    // during the wait would otherwise sit for the whole SLEEP_LOOP_MS.
    chandler_loop();

#if PICO_CYW43_ARCH_POLL
    network_safePoll();
    // Before the wait below, which would slow an upload down.
    http_server_resumeUploads();
    // Notice a link that has gone away and rejoin. Non-blocking, and the only
    // thing that catches an association lost without a callback.
    network_superviseLink();
    cyw43_arch_wait_for_work_until(make_timeout_time_ms(SLEEP_LOOP_MS));
#else
    sleep_ms(SLEEP_LOOP_MS);
#endif
    chandler_loop();

    // Pump pending debug bytes out the USB CDC interface.
    // Cheap when no host is attached or the debugcap ring is empty.
    usbcdc_drain();
    // And to the `debug tail` clients, every 50 ms.
    http_server_driveStreams();

    // Foreground SELECT-button poll. Edge-debounces in 30 ms windows
    // only at press / release transitions; while the button is held or
    // released-steady this returns immediately, so it doesn't impact
    // the main-loop cadence. Short press fires reset_device; long
    // press (≥ SELECT_LONG_RESET ms) fires reset_deviceAndEraseFlash.
    select_checkPushReset();

    // Bring a reinserted SD card back without a reset.
    // Cheap while the card is mounted.
    sdcard_pollRemount();

    // Follow the card's state on the menu, and lift the launch block as soon
    // as a usable card appears.
    bool sdMountedNow = sdcard_isMounted();
    if (sdMountedNow != lastDrawnSdMounted) {
      lastDrawnSdMounted = sdMountedNow;
      if (sdMountedNow && launchNeedsSdCard) {
        launchNeedsSdCard = false;
        if (restartCountdownOnHello) {
          restartCountdownOnHello = false;
          (void)term_consumeAnyKeyPressed();
          countdown = BOOT_COUNTDOWN_SECONDS;
          lastCountdownTick = get_absolute_time();
          haltCountdown = false;
        }
      }
      if (menuScreenActive) {
        menu();
        display_refresh();
      }
    }

    // Heap sampling, the debug summary and debug test hooks.
    health_tick();
    devhooks_poll();

    // Run the terminal foreground (consume the published command, render
    // output, etc.).
    term_loop();

    // Runner-mode auto-relaunch. Single-shot ticker firing once at
    // +3 s after `runner reset` was racy — if the ST hadn't yet
    // reached its check_commands poll loop the sentinel write was
    // missed (or got overwritten by a still-in-flight RUNNER_CMD_RESET
    // dispatch). Replaced with a self-correcting retry: while
    // runnerRelaunchAtMs is non-zero we re-fire
    // DISPLAY_COMMAND_START_RUNNER every ~500 ms until the m68k
    // Runner's RUNNER_CMD_DONE_HELLO callback (runner.c) lands and
    // calls emul_scheduleRunnerRelaunch(0) to cancel us. Idempotent —
    // writing 5 to the sentinel multiple times is harmless because
    // check_commands only reads it. Stops as soon as the runner is
    // confirmed back on the air.
    if (runnerRelaunchAtMs != 0 && runnerActive) {
      uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
      if ((int32_t)(now_ms - runnerRelaunchAtMs) >= 0) {
        unsigned int start = runnerTsrMode ? DISPLAY_COMMAND_START_TSR
                                           : DISPLAY_COMMAND_START_RUNNER;
        DPRINTF("emul: relaunch tick — firing start command %u\n", start);
        SEND_COMMAND_TO_DISPLAY(start);
        runnerRelaunchAtMs = now_ms + 500;  // try again in 500 ms
      }
    }

    // Any keystroke (bound OR unbound) halts the autoboot countdown,
    // matching md-drives-emulator. Bound keys also trigger their
    // command handler which sets haltCountdown = true on its own;
    // for unbound keys the keystroke flag from term.c is the only
    // signal, so we poll it here and set the flag.
    if (!haltCountdown && term_consumeAnyKeyPressed()) {
      haltCountdown = true;
    }

    showCountdownHalted();

    if (!haltCountdown && menuScreenActive) {
      absolute_time_t now = get_absolute_time();
      if (absolute_time_diff_us(lastCountdownTick, now) >= 1000000) {
        lastCountdownTick = now;
        countdown--;
        showCounter(countdown);
        display_refresh();
        if (countdown <= 0) {
          haltCountdown = true;
          // Autoboot expired — launch the mode launched last, by the same
          // path as pressing its key. [U] until [G] is first used: Runner
          // is the more useful default, as it includes the [G] GEMDRIVE
          // behaviour AND the workstation-driven Runner control surface.
          countdownLaunching = true;
          if (bootModeIsGemdrive()) {
            cmdGemdrive(NULL);
          } else {
            cmdRunner(NULL);
          }
          countdownLaunching = false;
        }
      }
    }

    // live-refresh the USB CDC status line on the
    // menu (independent of countdown halt state — the user should
    // see the plug/unplug transition whether they've stopped the
    // counter or not).
    refreshUsbCdcLine();
    refreshPhystopLine();
    refreshScreenmemLine();
  }

  // 10. Send RESET computer command
  // Ok, so we are done with the setup but we want to reset the computer to
  // reboot in the same microfirmware app or start the booster app

  emul_resetComputer();
  if (getResetDevice()) {
    // Reset the device
    reset_device();
  } else {
    // Before jumping to the booster app, let's clean the settings
    // Set emulation mode to 255 (setup menu)
    settings_put_integer(aconfig_getContext(), ACONFIG_PARAM_MODE,
                         APP_MODE_SETUP);
    (void)saveAppSettings();

    // Jump to the booster app
    DPRINTF("Jumping to the booster app...\n");
    reset_jump_to_booster();
  }
}
