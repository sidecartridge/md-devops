/* The command path from the ST: frames out of ROM3 reads, the checksum, one
 * command at a time, and a command sent again answered without running it
 * twice. And the debug bytes: reads outside a frame, once a mode is on.
 * UNITS: rp/src/chandler.c
 */
#include "emul.h"
static bool firmwareMode;
static bool fake_isFirmwareMode(void) { return firmwareMode; }
#define emul_isFirmwareMode fake_isFirmwareMode
#include "chandler.c"

#include "unit.h"

static unsigned runs;
static uint16_t lastCommand;
static uint32_t lastArg;

static void on_command(TransmissionProtocol *protocol, uint16_t *payload) {
  runs++;
  lastCommand = protocol->command_id;
  lastArg = TPROTO_GET_PAYLOAD_PARAM32(payload);
}

/* One word as the ST sends it: a read of ROM3 at that address. */
static void word(uint16_t value) {
  chandler_consume_rom3_sample((uint16_t)(value ^ CHANDLER_ADDRESS_HIGH_BIT));
}

/* A whole command: header, id, payload size, token, one long, checksum. */
static void frame(uint16_t command, uint32_t token, uint32_t arg,
                  uint16_t checksumOff) {
  const uint16_t payload[4] = {(uint16_t)(token >> 16), (uint16_t)token,
                               (uint16_t)arg, (uint16_t)(arg >> 16)};
  uint16_t sum = (uint16_t)(command + 8);
  word(PROTOCOL_HEADER);
  word(command);
  word(8);
  for (int i = 0; i < 4; i++) {
    word(payload[i]);
    sum = (uint16_t)(sum + payload[i]);
  }
  word((uint16_t)(sum + checksumOff));
}

/* What the ST polls for: the token of the command just answered, and the
 * seed its next token comes from. */
static uint32_t answered_token(void) {
  return *(volatile uint32_t *)memoryRandomTokenAddress;
}
static uint32_t answered_seed(void) {
  return *(volatile uint32_t *)(memoryRandomTokenAddress + 4);
}

/* A read of the cartridge at $FB0000 + offset. */
static void read_at(uint16_t offset) { chandler_consume_rom3_sample(offset); }

/* The debug bytes since the last look: how many, and the last one. */
static debugcap_cursor_t debugBytes;
static uint32_t debug_got(uint8_t *last) {
  uint8_t got[1024];
  const uint32_t n = debugcap_cursor_pull(&debugBytes, got, sizeof(got));
  if (n > 0) *last = got[n - 1];
  return n;
}

/* Both forms of a debug byte: $FBFC00 + 2 * c, which has nothing in bit 0, and
 * $FBFF00 + c, which loses it where the machine reads whole words (a Mega STE
 * with its cache on, a 68030). */
static void test_debug_bytes(void) {
  uint8_t got = 0;
  debugcap_cursor_initSnapshot(&debugBytes);
  read_at(0xFC00 + 2 * 'A');
  read_at(0xFF00 + 'A');
  CHECK_INT(debug_got(&got), 0); /* the menu: no mode yet */

  firmwareMode = true;
  int wrong = 0;
  for (unsigned c = 0; c < 256; c++) {
    read_at((uint16_t)(0xFC00 + 2 * c));
    if (debug_got(&got) != 1 || got != c) wrong++;
    read_at((uint16_t)((0xFC00 + 2 * c) | 1)); /* the odd half of the word */
    if (debug_got(&got) != 1 || got != c) wrong++;
    read_at((uint16_t)(0xFF00 + c));
    if (debug_got(&got) != 1 || got != c) wrong++;
  }
  CHECK_INT(wrong, 0);

  /* The words on both sides of the two windows are nobody's. */
  read_at(0xFBFE);
  read_at(0xFE00);
  read_at(0xFEFE);
  CHECK_INT(debug_got(&got), 0);

  /* A command whose own words read like debug bytes sends none, and runs. */
  const unsigned before = runs;
  frame(0x0408, 0x7C827D00u, 0x7F417C10u, 0);
  chandler_loop();
  CHECK_INT(runs, before + 1);
  CHECK_INT(lastArg, 0x7F417C10u);
  CHECK_INT(debug_got(&got), 0);

  /* Nor does any other command: every value in the id, the token and what it
   * carries, and so every high byte in the checksum. All of them run, one by one, with what they were sent. */
  unsigned notRun = 0, leaked = 0;
  for (uint32_t v = 0; v < 0x10000u; v++) {
    const unsigned was = runs;
    frame((uint16_t)v, 0x10000u + v, (v << 16) | (uint16_t)~v, 0);
    chandler_loop();
    if (runs != was + 1 || lastCommand != v ||
        lastArg != ((v << 16) | (uint16_t)~v)) {
      notRun++;
    }
    leaked += debug_got(&got);
  }
  CHECK_INT(notRun, 0);
  CHECK_INT(leaked, 0);

  /* Debug bytes of both forms between two commands disturb neither. */
  const unsigned mixed = runs;
  for (unsigned c = 0; c < 256; c++) {
    read_at((uint16_t)(0xFC00 + 2 * c));
    frame(0x0410, 0x20000u + c, c, 0);
    read_at((uint16_t)(0xFF00 + c));
    chandler_loop();
  }
  CHECK_INT(runs, mixed + 256);
  CHECK_INT(debug_got(&got), 512);
  read_at(0xFC00 + 2 * 'z');
  CHECK_INT(debug_got(&got), 1);
  CHECK_INT(got, 'z');
  firmwareMode = false;
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  chandler_init();
  chandler_addCB(on_command);
  CHECK(answered_token() != 0); /* never the 0 a fresh RAM would have */

  /* A command runs once, in the main loop, with what it was sent. */
  frame(0x0401, 0x11112222u, 5, 0);
  CHECK_INT(runs, 0);
  chandler_loop();
  CHECK_INT(runs, 1);
  CHECK_INT(lastCommand, 0x0401);
  CHECK_INT(lastArg, 5);
  CHECK_INT(answered_token(), 0x11112222u);
  const uint32_t seed = answered_seed();
  chandler_loop();
  CHECK_INT(runs, 1);

  /* The same command sent again (the ST did not see the answer): answered
   * again, as it was, and not run a second time. */
  *(volatile uint32_t *)memoryRandomTokenAddress = 0;
  frame(0x0401, 0x11112222u, 5, 0);
  chandler_loop();
  CHECK_INT(runs, 1);
  CHECK_INT(answered_token(), 0x11112222u);
  CHECK_INT(answered_seed(), seed);
  CHECK_INT(chandlerRepeated, 1);
  frame(0x0401, 0x11112222u, 5, 0);
  chandler_loop();
  CHECK_INT(runs, 1);

  /* Anything different is another command: the token, what it carries, or
   * what it asks for. */
  frame(0x0401, 0x33334444u, 5, 0);
  chandler_loop();
  CHECK_INT(runs, 2);
  CHECK_INT(answered_token(), 0x33334444u);
  CHECK_INT(answered_seed(), seed + 1);
  frame(0x0401, 0x33334444u, 6, 0);
  chandler_loop();
  CHECK_INT(runs, 3);
  CHECK_INT(lastArg, 6);
  frame(0x0402, 0x33334444u, 6, 0);
  chandler_loop();
  CHECK_INT(runs, 4);
  CHECK_INT(lastCommand, 0x0402);
  /* Also when the checksum happens to be the same: another command with the
   * sum made up in what it carries, and a token with its halves swapped. */
  frame(0x0403, 0x33334444u, 5, 0);
  chandler_loop();
  CHECK_INT(runs, 5);
  CHECK_INT(lastCommand, 0x0403);
  frame(0x0403, 0x44443333u, 5, 0);
  chandler_loop();
  CHECK_INT(runs, 6);
  CHECK_INT(answered_token(), 0x44443333u);
  runs = 4;

  /* A frame with a wrong checksum is counted and not run, and the next good
   * one is. */
  frame(0x0403, 0x55556666u, 7, 1);
  chandler_loop();
  CHECK_INT(runs, 4);
  CHECK_INT(chandlerChecksumErrors, 1);
  CHECK_INT(answered_token(), 0x44443333u); /* still the last one answered */
  frame(0x0403, 0x55556666u, 7, 0);
  chandler_loop();
  CHECK_INT(runs, 5);

  /* One command at a time: a second that arrives before the first has run is
   * dropped, for the ST to send again. */
  frame(0x0404, 0x77778888u, 1, 0);
  frame(0x0405, 0x9999AAAAu, 2, 0);
  CHECK_INT(chandlerDropped, 1);
  chandler_loop();
  CHECK_INT(runs, 6);
  CHECK_INT(lastCommand, 0x0404);
  chandler_loop();
  CHECK_INT(runs, 6);

  /* A size no command has is not followed into the words after it. */
  word(PROTOCOL_HEADER);
  word(0x0406);
  word(MAX_PROTOCOL_PAYLOAD_SIZE + 2);
  frame(0x0407, 0xBBBBCCCCu, 3, 0);
  chandler_loop();
  CHECK_INT(runs, 7);
  CHECK_INT(lastCommand, 0x0407);

  /* A frame cut short (the ST was reset) is forgotten after 50 ms of
   * silence: the next one is read from its header. */
  word(PROTOCOL_HEADER);
  word(0x0408);
  word(8);
  word(0x1234);
  sleep_ms(60);
  frame(0x0409, 0xDDDDEEEEu, 4, 0);
  chandler_loop();
  CHECK_INT(runs, 8);
  CHECK_INT(lastCommand, 0x0409);
  CHECK_INT(lastArg, 4);
  CHECK_INT(chandlerHandled, 10);
  test_debug_bytes();
  return UNIT_RESULT();
}
