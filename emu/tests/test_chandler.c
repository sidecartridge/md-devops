/* The command path from the ST: frames out of ROM3 reads, the checksum, one
 * command at a time, and a command sent again answered without running it
 * twice.
 * UNITS: rp/src/chandler.c
 */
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
  return UNIT_RESULT();
}
