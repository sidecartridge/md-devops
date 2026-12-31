/* The Runner's reports as the RP takes them, driven with the payload the ST
 * sends: the memory report's bank sizes.
 * UNITS: rp/src/runner.c
 */
#include "runner.c"

#include "unit.h"

/* The report as runner.s and its interrupt hook send it: the token and three
 * long words nobody reads, then the 24-byte struct in the ST's word order. */
static runner_meminfo_t report(uint32_t phystop, uint16_t bank0, uint16_t bank1) {
  uint16_t words[8 + 12] = {0};
  words[8 + 4] = (uint16_t)(phystop >> 16);
  words[8 + 5] = (uint16_t)phystop;
  words[8 + 10] = bank0;
  words[8 + 11] = bank1;
  TransmissionProtocol protocol;
  memset(&protocol, 0, sizeof(protocol));
  protocol.command_id = RUNNER_CMD_DONE_MEMINFO;
  /* chandler hands the payload on past the token. */
  runner_command_cb(&protocol, words + 2);
  runner_meminfo_t got;
  memset(&got, 0xEE, sizeof(got));
  CHECK(emul_getRunnerMeminfo(&got));
  return got;
}

static void test_banks(void) {
  runner_meminfo_t m = report(0x00100000u, 512, 512);
  CHECK_INT(m.phystop, 0x00100000u);
  CHECK_INT(m.bank0_kb, 512);
  CHECK_INT(m.bank1_kb, 512);

  /* The register has one value for a second bank of 128 KB and for none. */
  m = report(0x00080000u, 512, 128); /* 512 KB */
  CHECK_INT(m.bank0_kb, 512);
  CHECK_INT(m.bank1_kb, 0);
  m = report(0x00200000u, 2048, 128); /* 2 MB */
  CHECK_INT(m.bank0_kb, 2048);
  CHECK_INT(m.bank1_kb, 0);
  m = report(0x000A0000u, 512, 128); /* really 640 KB */
  CHECK_INT(m.bank1_kb, 128);

  /* Two banks of 128 KB are reported as they are, as in GEMDRIVE's HELLO. */
  m = report(0x00020000u, 128, 128);
  CHECK_INT(m.bank0_kb, 128);
  CHECK_INT(m.bank1_kb, 128);

  /* _phystop lowered to the end of the first bank: the second is still there. */
  m = report(0x00080000u, 512, 512);
  CHECK_INT(m.bank1_kb, 512);
  /* Banks the ST did not recognise stay unknown. */
  m = report(0x00080000u, 0, 0);
  CHECK_INT(m.bank0_kb, 0);
  CHECK_INT(m.bank1_kb, 0);
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  display_setupU8g2(); /* where the answers clear the ST's command */
  test_banks();
  return UNIT_RESULT();
}
