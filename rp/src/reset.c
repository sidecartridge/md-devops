#include "reset.h"

#include "health.h"

void reset_device() {
  DPRINTF("Resetting the device\n");

  // A reset the user asked for: the next boot clears the crash-loop guard.
  health_markReset();
  save_and_disable_interrupts();
  // watchdog_enable(RESET_WATCHDOG_TIMEOUT, 0);
  watchdog_reboot(0, 0, RESET_WATCHDOG_TIMEOUT);
  // 20 ms timeout, for example, then the chip will reset
  while (1) {
    // Wait for the reset
    DPRINTF("Waiting for the device to reset\n");
  }
  DPRINTF("You should never reach this point\n");
}

void reset_deviceAndEraseFlash() {
  // Erase the global settings (the sector gconfig owns); the app lookup
  // table is not touched, whatever the old trace here said.
  DPRINTF("Erasing the global settings\n");
  settings_erase(gconfig_getContext());
  sleep_ms(SEC_TO_MS);

  // Reset the device
  DPRINTF("Resetting the device\n");
  reset_device();
}