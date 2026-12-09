/* The ring that holds the bytes ST programs send for the debug log, and the
 * cursors its readers (USB and each HTTP client) keep into it.
 * UNITS: rp/src/debugcap.c
 */
#include "debugcap.c"

#include "unit.h"

static void emit(const char *text) {
  for (; *text; text++) debugcap_emit((uint8_t)*text);
}

static const char *pull(debugcap_cursor_t *cur, uint32_t max) {
  static char text[64];
  const uint32_t n = debugcap_cursor_pull(cur, (uint8_t *)text, max);
  text[n] = '\0';
  return text;
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  uint32_t used = 99, capacity = 0, dropped = 99;
  debugcap_getRingStats(&used, &capacity, &dropped);
  CHECK_INT(used, 0);
  CHECK_INT(capacity, DEBUGCAP_RING_BYTES);

  /* A reader gets what is sent after it started, in order, in the pieces it
   * asks for, and nothing twice. */
  emit("before");
  debugcap_cursor_t a;
  debugcap_cursor_initSnapshot(&a);
  CHECK_STR(pull(&a, 32), "");
  emit("hello world");
  CHECK_STR(pull(&a, 5), "hello");
  CHECK_STR(pull(&a, 32), " world");
  CHECK_STR(pull(&a, 32), "");
  CHECK_INT(a.dropped, 0);

  /* Each reader has its own place. */
  debugcap_cursor_t b;
  debugcap_cursor_initSnapshot(&b);
  emit("xyz");
  CHECK_STR(pull(&a, 2), "xy");
  CHECK_STR(pull(&b, 32), "xyz");
  CHECK_STR(pull(&a, 32), "z");

  /* A reader that asks to start from now counts what it skipped. */
  emit("skipped");
  debugcap_cursor_skipToNow(&b);
  CHECK_INT(b.dropped, 7);
  CHECK_STR(pull(&b, 32), "");
  CHECK_STR(pull(&a, 32), "skipped");

  /* A reader left behind by more than the ring holds gets the newest ring-ful
   * and the count of what it lost, not bytes written over. */
  for (uint32_t i = 0; i < DEBUGCAP_RING_BYTES + 100; i++) {
    debugcap_emit((uint8_t)('0' + i % 10));
  }
  static uint8_t all[DEBUGCAP_RING_BYTES + 16];
  CHECK_INT(debugcap_cursor_pull(&a, all, sizeof(all)), DEBUGCAP_RING_BYTES);
  CHECK_INT(a.dropped, 100);
  CHECK_INT(all[0], '0' + 100 % 10);
  CHECK_INT(all[DEBUGCAP_RING_BYTES - 1], '0' + (DEBUGCAP_RING_BYTES + 99) % 10);
  CHECK_INT(debugcap_cursor_pull(&a, all, sizeof(all)), 0);
  debugcap_getRingStats(&used, &capacity, &dropped);
  CHECK_INT(used, DEBUGCAP_RING_BYTES);

  /* Nothing to read into, or no reader: nothing happens. */
  emit("x");
  CHECK_INT(debugcap_cursor_pull(&a, all, 0), 0);
  CHECK_INT(debugcap_cursor_pull(&a, NULL, 8), 0);
  CHECK_INT(debugcap_cursor_pull(NULL, all, 8), 0);
  debugcap_cursor_initSnapshot(NULL);
  debugcap_cursor_skipToNow(NULL);
  CHECK_STR(pull(&a, 32), "x");
  return UNIT_RESULT();
}
