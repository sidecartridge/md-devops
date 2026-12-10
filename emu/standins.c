/* File: standins.c
 * Description: what the DevOps firmware needs, in the EmuMD build, from the
 * hardware layer EmuMD leaves out (see mdfw.ini). Hardware only: nothing here
 * stands in for the firmware's own logic.
 */
#include "sdcard.h"

/* The emulated microSD card is a folder on this computer: it is never pulled,
 * so the firmware's remount logic (rp/src/sdcard.c, left out with the rest of
 * the card's hardware) has nothing to notice or recover. */
uint32_t sdcard_getRemountRecoveries(void) { return 0; }
void sdcard_noteResult(FRESULT fres) { (void)fres; }
void sdcard_pollRemount(void) {}

/* health.c keeps why the RP restarted in the RP2040's watchdog scratch
 * registers and guards its stack with the MPU, neither of which EmuMD has: a
 * restart there is a new run. */
#include <string.h>

#include "health.h"
#include "pico/time.h"

void health_init(void) {}
void health_watchdogStart(void) {}
void health_feed(void) {}
void health_markReset(void) {}
void health_prepareJump(void) {}
void health_tick(void) {}
bool health_isCrashLoop(void) { return false; }
bool health_getBootLine(char *buf, int size) {
  (void)buf;
  (void)size;
  return false;
}
/* What the health report shows: a power-on, no heap or stack measured. */
void health_getReport(health_report_t *out) {
  memset(out, 0, sizeof(*out));
  out->uptime_ms = to_ms_since_boot(get_absolute_time());
  out->boot = HEALTH_BOOT_POWER_ON;
}
const char *health_bootName(health_boot_t boot) {
  return boot == HEALTH_BOOT_POWER_ON ? "power_on" : "other";
}
const char *health_phaseName(uint8_t phase) {
  (void)phase;
  return "main_loop";
}
#if defined(_DEBUG) && (_DEBUG != 0)
void health_requestTest(health_test_t test) { (void)test; }
#endif

/* USB CDC (usbcdc.c, TinyUSB): EmuMD has no USB, so no host is ever attached
 * and the debug bytes stay in debugcap's ring for the HTTP endpoint. */
#include "usbcdc.h"

void usbcdc_init(void) {}
void usbcdc_drain(void) {}
void usbcdc_getStats(uint32_t *dropped, bool *attached) {
  if (dropped) *dropped = 0;
  if (attached) *attached = false;
}

/* commemul.c's ROM3 capture: EmuMD stands in for it with its own ring, which
 * counts the samples a full ring drops. */
#include "mdfw.h"

uint32_t commemul_getOverruns(void) { return mdfw_rom3_dropped(); }

/* FatFs's f_utime(), for GEMDRIVE's Fdatime. EmuMD's card is a folder of this
 * computer's files and keeps no FAT dates, so setting one changes nothing. */
#include "ff.h"

FRESULT f_utime(const TCHAR *path, const FILINFO *fno) {
  (void)path;
  (void)fno;
  return FR_OK;
}
