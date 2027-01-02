/* The menu's check of an address typed by the user, and what the firmware
 * remembers of the Runner: the memory snapshot and whether it is restarting.
 * And where the 16 KB go, on a Falcon and on the others. And the way out of the
 * menu, which resets the ST.
 * UNITS: rp/src/gemdrive.c rp/src/emul.c
 */
#include <unistd.h>

#include "chandler.h"
#include "gemdrive.c"
/* Each time emul.c looks for a command, the ST has had its turn first. */
static void st_turn(void);
#define chandler_loop() (st_turn(), chandler_loop())
#include "emul.c"
#undef chandler_loop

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

/* What the ST is told, for each answer to [R]. */
static uint32_t told(unsigned variable) {
  const uint16_t *slot = (const uint16_t *)(sharedBaseAddress() +
                                            CHANDLER_SHARED_VARIABLES_OFFSET + variable * 4);
  return ((uint32_t)slot[0] << 16) | slot[1];
}

static uint32_t place(const char *answer) {
  term_setCommandLevel(TERM_COMMAND_LEVEL_DATA_INPUT);
  cmdGemdriveRelocAddr(answer);
  /* TOS's free memory ends where the 16 KB start. */
  CHECK_INT(told(GEMDRIVE_SVAR_MEMTOP), told(GEMDRIVE_SVAR_RELOC_ADDR));
  return told(GEMDRIVE_SVAR_RELOC_ADDR);
}

static const char *menu_says(void) {
  static char value[24];
  relocText(value, sizeof(value));
  return value;
}

static void hello(uint32_t screen, uint32_t phystop, uint32_t machine) {
  uint16_t words[8] = {(uint16_t)screen, (uint16_t)(screen >> 16), (uint16_t)phystop,
                       (uint16_t)(phystop >> 16), 0, 0, (uint16_t)machine,
                       (uint16_t)(machine >> 16)};
  TransmissionProtocol protocol;
  memset(&protocol, 0, sizeof(protocol));
  protocol.command_id = GEMDRIVE_CMD_HELLO;
  gemdrive_command_cb(&protocol, words);
}

static void test_place(void) {
  CHECK_STR(menu_says(), "auto (screen-16KB)"); /* no ST has checked in */
  /* An ST: under the screen, and 1 and 2 are bad addresses there. */
  hello(0x003F8000u, 0x00400000u, 0);
  CHECK_INT(place(""), 0x003F4000u);
  CHECK_INT(place("0x78000"), 0x00078000u);
  CHECK_INT(place("2"), 0x00078000u);
  CHECK_INT(place("0"), 0x003F4000u);

  /* A Falcon with 4 MB: room for 768 x 480 in true colour above the 16 KB. */
  hello(0x003E0B00u, 0x00400000u, 0x00030000u);
  CHECK_INT(place(""), 0x00347000u);
  CHECK(0x00347000u + 0x4000u + 768 * 480 * 2 + 256 <= 0x00400000u);
  CHECK_INT(place("2"), 0x003DCB00u);
  CHECK_STR(menu_says(), "2 (one screen mode)");
  CHECK_INT(place("hello"), 0x003DCB00u); /* refused: as it was */
  CHECK(settingIsTrue(ACONFIG_PARAM_GEMDRIVE_UNDER_SCREEN));
  /* Saved: there at the next start. */
  CHECK_INT(aconfig_init(CURRENT_APP_UUID_KEY), ACONFIG_SUCCESS);
  CHECK_STR(menu_says(), "2 (one screen mode)");
  CHECK_INT(place("0x78000"), 0x00078000u);
  CHECK_STR(menu_says(), "0x078000");
  CHECK_INT(place("1"), 0x00347000u);
  CHECK_STR(menu_says(), "1 (all screen modes)");
  /* While it asks, the menu's rows stay off the screen. */
  CHECK(menuScreenActive);
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  cmdGemdriveRelocAddr(NULL);
  CHECK(!menuScreenActive);
  CHECK_INT(place("2"), 0x003DCB00u);
  /* Back in an ST or a TT, the choice made on the Falcon says nothing. */
  hello(0x003DA700u, 0x00400000u, 0x00020000u);
  CHECK_INT(place(""), 0x003D6700u);
  CHECK_STR(menu_says(), "auto (screen-16KB)");
  hello(0x003E0B00u, 0x00400000u, 0x00030000u);
  CHECK_INT(place("0"), 0x00347000u);
  /* A program left _phystop under 1 MB: no room below the largest screen. */
  hello(0x00078000u, 0x00080000u, 0x00030000u);
  CHECK_INT(place(""), 0x00074000u);
  hello(0x000D8000u, 0x000FFFFEu, 0x00030000u);
  CHECK_INT(place(""), 0x000D4000u);
}

/* What the ST shows. */
static void look(uint8_t *shown) {
  display_refresh();
  memcpy(shown, (const void *)(sharedBaseAddress() + CHANDLER_FRAMEBUFFER_OFFSET),
         CHANDLER_FRAMEBUFFER_SIZE);
}

static void draw_menu(uint8_t *shown) {
  term_clearScreen();
  menu();
  look(shown);
}

/* The menu is up before the Falcon checks in: its [R] line, and the rest, are
 * then as in a menu drawn afterwards. */
static void test_menu_at_check_in(void) {
  static uint8_t before[CHANDLER_FRAMEBUFFER_SIZE];
  static uint8_t after[CHANDLER_FRAMEBUFFER_SIZE];
  static uint8_t fresh[CHANDLER_FRAMEBUFFER_SIZE];
  hello(0x003E0B00u, 0x00400000u, 0); /* the same numbers, not a Falcon */
  draw_menu(before);
  hello(0x003E0B00u, 0x00400000u, 0x00030000u);
  look(after);
  draw_menu(fresh);
  CHECK(memcmp(before, fresh, CHANDLER_FRAMEBUFFER_SIZE) != 0);
  CHECK(memcmp(after, fresh, CHANDLER_FRAMEBUFFER_SIZE) == 0);
}

/* A key as the ST sends it; ESC goes as "start terminal". */
static void key(char chr) {
  uint16_t words[4] = {0, 0, (uint16_t)chr, 0};
  TransmissionProtocol protocol;
  memset(&protocol, 0, sizeof(protocol));
  protocol.command_id = chr == 27 ? APP_TERMINAL_START : APP_TERMINAL_KEYSTROKE;
  protocol.payload_size = chr == 27 ? 4 : 8;
  memcpy(protocol.payload, words, sizeof(words));
  term_command_cb(&protocol, (uint16_t *)protocol.payload);
  term_loop();
}

/* SPACE after a refused answer, and ESC, bring the menu back. */
static void test_back_to_menu(void) {
  static FATFS fs;
  CHECK_INT(f_mount(&fs, "", 1), FR_OK); /* the folder picker reads the card */
  settings_put_string(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER, "/");
  term_setCommands(commands, numCommands);
  menu();
  key('r');
  CHECK(!menuScreenActive);
  key('5');
  key('\r');
  CHECK(!menuScreenActive);
  key(' ');
  CHECK(menuScreenActive);

  key('o');
  CHECK(!menuScreenActive);
  CHECK(navState != NULL);
  key(27);
  CHECK(menuScreenActive);
  CHECK(navState == NULL);
}

/* A key stops the countdown: the menu says so, and a question that the key
 * opened keeps its last row. */
static void test_countdown_halted(void) {
  static uint8_t before[CHANDLER_FRAMEBUFFER_SIZE];
  static uint8_t after[CHANDLER_FRAMEBUFFER_SIZE];
  for (int question = 0; question < 2; question++) {
    haltCountdown = false;
    showCountdownHalted();
    draw_menu(before);
    if (question) key('r');
    look(before);
    haltCountdown = true;
    showCountdownHalted();
    look(after);
    CHECK((memcmp(before, after, CHANDLER_FRAMEBUFFER_SIZE) == 0) == question);
    if (question) key(27);
  }
  CHECK(menuScreenActive);
}

static bool rows_empty(const uint8_t *shown, int first, int last) {
  const int row = CHANDLER_FRAMEBUFFER_SIZE / TERM_SCREEN_SIZE_Y;
  for (int i = first * row; i < last * row; i++) {
    if (shown[i] != shown[first * row]) return false;
  }
  return true;
}

/* The ST reset during a question: its check-in draws nothing over it. A Falcon
 * is asked about its two places, and an ST is not. */
static void test_question_at_check_in(void) {
  static uint8_t asked[2][CHANDLER_FRAMEBUFFER_SIZE];
  static uint8_t after[CHANDLER_FRAMEBUFFER_SIZE];
  for (const char *k = "odtr"; *k != 0; k++) {
    for (uint32_t falcon = 0; falcon < 2; falcon++) {
      hello(0x003E0B00u, 0x00400000u, falcon * 0x00030000u);
      term_clearScreen();
      menu();
      key(*k);
      look(asked[falcon]);
      hello(0x002E0B00u, 0x00300000u, falcon * 0x00030000u);
      look(after);
      CHECK(memcmp(after, asked[falcon], CHANDLER_FRAMEBUFFER_SIZE) == 0);
      key(27);
      CHECK(menuScreenActive);
    }
    CHECK((memcmp(asked[0], asked[1], CHANDLER_FRAMEBUFFER_SIZE) != 0) == (*k == 'r'));
    if (*k == 'r') CHECK(rows_empty(asked[0], 10, 14) && !rows_empty(asked[1], 10, 14));
  }
}

static uint32_t window_long(uint32_t offset) { /* as the ST reads it */
  const uint16_t *w = (const uint16_t *)((uintptr_t)&__rom_in_ram_start__ + offset);
  return ((uint32_t)w[0] << 16) | w[1];
}

/* The ST at the other end: a turn is 1 ms of the emulated clock. In the 200th it
 * sends the key G, once, and notes what the sentinel holds and when the answer
 * comes. */
static bool stOn;
static uint64_t stNow;
static uint32_t stMs, stToken, keySentinel, keyAnswerMs;
static int keyActed;

static void st_reads(uint16_t word) {
  emumd_plugin_v1()->rom3_read(word ^ CHANDLER_ADDRESS_HIGH_BIT, stNow);
}

static void st_turn(void) {
  if (!stOn) return;
  stMs++;
  stNow += 1000;
  emumd_plugin_v1()->rom4_read(CHANDLER_CMD_SENTINEL_OFFSET, stNow);
  if (stMs == 200) {
    const uint16_t words[] = {APP_TERMINAL_KEYSTROKE, 8, (uint16_t)stToken,
                              (uint16_t)(stToken >> 16), 'g', 0x22};
    uint16_t sum = 0;
    keySentinel = window_long(CHANDLER_CMD_SENTINEL_OFFSET);
    st_reads(PROTOCOL_HEADER);
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
      st_reads(words[i]);
      sum = (uint16_t)(sum + words[i]);
    }
    st_reads(sum);
  } else if (stMs > 200 && keyAnswerMs == 0 &&
             window_long(CHANDLER_RANDOM_TOKEN_OFFSET) == stToken) {
    keyAnswerMs = stMs - 200;
  }
}

static void key_acted(const char *arg) {
  (void)arg;
  keyActed++;
}

/* The ST reads the reset command once per pass of its menu loop, and not while
 * a key it sent waits for its answer: the command is held, and the key gets
 * its answer and starts nothing. */
static void test_reset_computer(void) {
  static const Command keys[] = {{"g", key_acted}};
  chandler_init();
  chandler_addCB(term_command_cb);
  term_setCommands(keys, 1);
  term_setCommandLevel(TERM_COMMAND_LEVEL_SINGLE_KEY);
  key('g');
  CHECK_INT(keyActed, 1); /* so 0 below means something */
  keyActed = 0;
  stToken = window_long(CHANDLER_RANDOM_TOKEN_SEED_OFFSET);
  stNow = mdfw_time_us();
  stOn = true;
  const uint64_t start = mdfw_time_us();
  emul_resetComputer();
  stOn = false;
  CHECK(mdfw_time_us() - start >= 500 * 1000);
  CHECK_INT(window_long(CHANDLER_CMD_SENTINEL_OFFSET), DISPLAY_COMMAND_RESET);
  CHECK_INT(keySentinel, DISPLAY_COMMAND_RESET);
  CHECK_INT(keyAnswerMs, 1);
  CHECK_INT(keyActed, 0);
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  alarm(60); /* a wait that no longer serves the ST would never end */
  test_address();
  test_meminfo();
  test_adv_keeps_command();
  test_restarting();
  /* The app's settings: sector 0, blank, so the defaults. */
  memset(_global_lookup_flash_start, 0, ACONFIG_LOOKUP_ENTRY_SIZE);
  memcpy(_global_lookup_flash_start, CURRENT_APP_UUID_KEY, UUID_SIZE);
  CHECK_INT(aconfig_init(CURRENT_APP_UUID_KEY), ACONFIG_INIT_ERROR);
  display_termStart(DISPLAY_TILES_WIDTH, DISPLAY_TILES_HEIGHT); /* the menu is drawn again */
  display_termClear();
  test_place();
  test_menu_at_check_in();
  test_back_to_menu();
  test_countdown_halted();
  test_question_at_check_in();
  test_reset_computer();
  return UNIT_RESULT();
}
