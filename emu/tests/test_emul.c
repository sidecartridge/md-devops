/* The menu's check of an address typed by the user, and what the firmware
 * remembers of the Runner: the memory snapshot and whether it is restarting.
 * UNITS: rp/src/emul.c
 */
#include "emul.c"

#include "unit.h"

#define SPAN 0x4000u /* GEMDRIVE and the Runner take 16 KB from the address up */

static const char *parsed(const char *input, uint32_t *value) {
  *value = 0xDEADBEEFu;
  const char *why = parseStAddress(input, SPAN, value);
  return why ? why : "";
}

static void test_address(void) {
  uint32_t v;
  /* Nothing, "auto" and 0 all mean: let the firmware choose. */
  CHECK_STR(parsed("", &v), "");
  CHECK_INT(v, 0);
  CHECK_STR(parsed("auto", &v), "");
  CHECK_INT(v, 0);
  CHECK_STR(parsed("AUTO", &v), "");
  CHECK_STR(parsed("0", &v), "");
  CHECK_INT(v, 0);
  CHECK_STR(parsed("0x0", &v), "");
  CHECK_INT(v, 0);

  CHECK_STR(parsed("0x78000", &v), "");
  CHECK_INT(v, 0x78000);
  CHECK_STR(parsed("0X78000", &v), "");
  CHECK_INT(v, 0x78000);
  CHECK_STR(parsed("  0x78000\t ", &v), "");
  CHECK_INT(v, 0x78000);
  CHECK_STR(parsed("491520", &v), ""); /* decimal */
  CHECK_INT(v, 0x78000);
  CHECK_STR(parsed("0x800", &v), "");
  CHECK_INT(v, 0x800);

  /* Refused, and the setting is left alone. */
  CHECK_STR(parsed("hello", &v), "not a number");
  CHECK_INT(v, 0xDEADBEEFu);
  CHECK_STR(parsed("0x", &v), "not a number");
  CHECK_STR(parsed("0x78000z", &v), "not a number");
  CHECK_STR(parsed("78000h", &v), "not a number");
  CHECK_STR(parsed("12 34", &v), "not a number");
  CHECK_STR(parsed("-4096", &v), "not a number");
  CHECK_STR(parsed("abc", &v), "not a number"); /* hex needs its 0x */
  CHECK_STR(parsed("0x78001", &v), "odd");
  CHECK_STR(parsed("0x7FE", &v), "below $800");
  CHECK_STR(parsed("2", &v), "below $800");
  CHECK_INT(v, 0xDEADBEEFu);

  /* Until the ST has said how much RAM it has, the limit is its 16 MB of
   * address space, and the 16 KB above the address have to be inside it. */
  CHECK_STR(parsed("0xFFC000", &v), "");
  CHECK_INT(v, 0xFFC000);
  CHECK_STR(parsed("0xFFC002", &v), "past the end of RAM");
  CHECK_STR(parsed("0x1000000", &v), "past the end of RAM");
  CHECK_STR(parsed("0x2000000", &v), "past the end of RAM");
  CHECK_STR(parsed("0xFFFFFFFE", &v), "past the end of RAM");
}

static void test_meminfo(void) {
  runner_meminfo_t snap, got;
  memset(&snap, 0, sizeof(snap));
  snap.memtop = 0x000F8000u;
  snap.phystop = 0x00100000u;

  CHECK(emul_isRunnerMeminfoReady());
  CHECK(!emul_getRunnerMeminfo(&got));

  /* `runner meminfo` from the Runner's prompt: it is the command in flight. */
  emul_recordRunnerMeminfoSubmit(1000, true);
  CHECK(!emul_isRunnerMeminfoReady());
  CHECK(runnerBusy);
  CHECK_INT(runnerLastCommand, RUNNER_LAST_MEMINFO);
  emul_recordRunnerMeminfoDone(&snap, 1100);
  CHECK(emul_isRunnerMeminfoReady());
  CHECK(!runnerBusy);
  CHECK_INT(runnerLastFinishedMs, 1100);
  CHECK(emul_getRunnerMeminfo(&got));
  CHECK_INT(got.memtop, 0x000F8000u);

  /* The interrupt hook's meminfo runs beside a program: the program stays
   * the command in flight, and stays so when the answer comes. */
  runnerBusy = true;
  runnerLastCommand = RUNNER_LAST_EXECUTE;
  runnerLastStartedMs = 2000;
  runnerLastFinishedMs = 0;
  emul_recordRunnerMeminfoSubmit(2500, false);
  CHECK(!emul_isRunnerMeminfoReady());
  CHECK(runnerBusy);
  CHECK_INT(runnerLastCommand, RUNNER_LAST_EXECUTE);
  CHECK_INT(runnerLastStartedMs, 2000);
  snap.memtop = 0x000E0000u;
  emul_recordRunnerMeminfoDone(&snap, 2600);
  CHECK(emul_isRunnerMeminfoReady());
  CHECK(runnerBusy);
  CHECK_INT(runnerLastFinishedMs, 0);
  CHECK(emul_getRunnerMeminfo(&got));
  CHECK_INT(got.memtop, 0x000E0000u);
  /* The same when it is never answered. */
  emul_recordRunnerMeminfoSubmit(2700, false);
  emul_recordRunnerMeminfoTimeout(2900);
  CHECK(emul_isRunnerMeminfoReady());
  CHECK(runnerBusy);
  runnerBusy = false;

  /* Never answered: the wait ends, and the snapshot kept is the last real
   * one, not zeros. */
  emul_recordRunnerMeminfoSubmit(3000, true);
  emul_recordRunnerMeminfoTimeout(3500);
  CHECK(emul_isRunnerMeminfoReady());
  CHECK(!runnerBusy);
  CHECK(emul_getRunnerMeminfo(&got));
  CHECK_INT(got.memtop, 0x000E0000u);

  /* Answered late, when another command is in flight: the snapshot is taken
   * and that command stays in flight. */
  runnerBusy = true;
  runnerLastCommand = RUNNER_LAST_EXECUTE;
  snap.memtop = 0x000D0000u;
  emul_recordRunnerMeminfoDone(&snap, 4000);
  CHECK(runnerBusy);
  CHECK(emul_getRunnerMeminfo(&got));
  CHECK_INT(got.memtop, 0x000D0000u);
  runnerBusy = false;

  /* A cold boot of the ST forgets it all. */
  emul_recordRunnerMeminfoSubmit(5000, false);
  emul_resetRunnerSession();
  CHECK(emul_isRunnerMeminfoReady());
  CHECK(!emul_getRunnerMeminfo(&got));
  /* With no snapshot ever taken, a timeout does not invent one. */
  emul_recordRunnerMeminfoSubmit(6000, true);
  emul_recordRunnerMeminfoTimeout(6500);
  CHECK(!emul_getRunnerMeminfo(&got));
}

/* An Advanced Runner command replaces a foreground command still waiting in
 * the cartridge sentinel (in TSR mode, until the accessory's next turn): when
 * it is answered, the foreground command goes back, so it is not lost with
 * the Runner busy for good, and only while it is still the one in flight, so
 * it never runs twice. */
static void test_adv_keeps_command(void) {
  /* `runner run`, then `adv meminfo` before the ST read the EXECUTE. */
  emul_recordRunnerExecuteSubmit("/QUESTION.TOS", 1000);
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  CHECK_INT(emul_takeRunnerDisplaced(), RUNNER_CMD_EXECUTE);
  CHECK_INT(emul_takeRunnerDisplaced(), 0); /* put back once */

  /* A second Advanced Runner command sent while the first still waits in
   * the sentinel keeps what the first replaced. */
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  emul_recordRunnerAdvSent(RUNNER_ADV_CMD_MEMINFO);
  CHECK_INT(emul_takeRunnerDisplaced(), RUNNER_CMD_EXECUTE);

  /* The program ends before the Advanced Runner command is answered: the ST
   * did read it, so it does not go back. */
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  emul_recordRunnerExecuteDone(42, 2000);
  CHECK_INT(emul_takeRunnerDisplaced(), 0);

  /* An Advanced Runner command that timed out, answered only after the
   * next command started: the old one does not come back with it. */
  emul_recordRunnerExecuteSubmit("/A.TOS", 3000);
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  emul_recordRunnerExecuteDone(0, 3500);
  emul_recordRunnerCdSubmit("/FOLDER", 4000);
  CHECK_INT(emul_takeRunnerDisplaced(), 0);
  emul_recordRunnerCdDone(0, 4100);

  /* A load that timed out is withdrawn and marked done: not put back. */
  emul_recordRunnerLoadSubmit("/A.TOS", 5000);
  emul_recordRunnerAdvSent(RUNNER_CMD_LOAD);
  emul_recordRunnerLoadDone(0, 15000);
  CHECK_INT(emul_takeRunnerDisplaced(), 0);

  /* Nothing to keep: an empty sentinel, the foreground meminfo, or a
   * foreground command with nothing in flight. */
  emul_recordRunnerAdvSent(0);
  CHECK_INT(emul_takeRunnerDisplaced(), 0);
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  CHECK_INT(emul_takeRunnerDisplaced(), 0);

  /* The ST going down forgets it. */
  emul_recordRunnerExecuteSubmit("/B.TOS", 6000);
  emul_recordRunnerAdvSent(RUNNER_CMD_EXECUTE);
  emul_resetRunnerSession();
  CHECK_INT(emul_takeRunnerDisplaced(), 0);
}

static void test_restarting(void) {
  CHECK(!emul_isRunnerRestarting());
  emul_scheduleRunnerRelaunch(1234);
  CHECK(emul_isRunnerRestarting());
  emul_scheduleRunnerRelaunch(0);
  CHECK(!emul_isRunnerRestarting());
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  test_address();
  test_meminfo();
  test_adv_keeps_command();
  test_restarting();
  return UNIT_RESULT();
}
