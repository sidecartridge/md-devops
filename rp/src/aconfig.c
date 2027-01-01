#include "include/aconfig.h"

static SettingsConfigEntry defaultEntries[] = {
    {ACONFIG_PARAM_FOLDER, SETTINGS_TYPE_STRING, "/devops"},
    {ACONFIG_PARAM_MODE, SETTINGS_TYPE_INT, "255"},  // 255: Menu mode
    {ACONFIG_PARAM_BOOT_MODE, SETTINGS_TYPE_STRING, "U"},
    // GEMDRIVE — RELOC_ADDR / DEVOPS_MEMTOP "0" = auto
    // (screen_base - 16 KB, computed from the screen_base the m68k
    // publishes at boot; a Falcon has another place,
    // GEMDRIVE_UNDER_SCREEN). DEVOPS_MEMTOP is a microfirmware-global
    // setting (any future app feature reserving resident RAM shares
    // it); RELOC_ADDR is GEMDRIVE-specific.
    {ACONFIG_PARAM_GEMDRIVE_ENABLED, SETTINGS_TYPE_BOOL, "true"},
    {ACONFIG_PARAM_GEMDRIVE_FOLDER, SETTINGS_TYPE_STRING, "/devops"},
    {ACONFIG_PARAM_GEMDRIVE_DRIVE, SETTINGS_TYPE_STRING, "C"},
    {ACONFIG_PARAM_GEMDRIVE_RELOC_ADDR, SETTINGS_TYPE_INT, "0"},
    {ACONFIG_PARAM_GEMDRIVE_UNDER_SCREEN, SETTINGS_TYPE_BOOL, "false"},
    {ACONFIG_PARAM_DEVOPS_MEMTOP, SETTINGS_TYPE_INT, "0"},
    {ACONFIG_PARAM_GEMDRIVE_RUNNER, SETTINGS_TYPE_BOOL, "true"},
    // Advanced Runner — default "vbl" ($70 hardware VBL exception
    // vector). The full feature set (adv jump / adv load) only
    // works on this vector because we need a stable trap-frame
    // layout to patch the saved PC; "etv_timer" ($400) is the
    // alternative for callers that prefer to ride downstream of
    // TOS' VBL chain at the cost of jump/load support.
    {ACONFIG_PARAM_ADV_HOOK_VECTOR, SETTINGS_TYPE_STRING, "vbl"},
};

// Create a global context for our settings
static SettingsContext gSettingsCtx;

// Helper function to check if a UUID_SIZE-character string is a valid UUID4.
// A valid UUID4 is in the canonical format
// "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx" where x is a hexadecimal digit and y
// is one of [8, 9, A, B] (case-insensitive).
static int isValidUuid4(const char *uuid) {
  // We assume "uuid" is exactly UUID_SIZE characters (no null terminator at
  // index UUID_SIZE) Positions of hyphens and specific checks:
  //   Hyphens at indices UUID_POS_HYPHEN1, UUID_POS_HYPHEN2, UUID_POS_HYPHEN3,
  //   UUID_POS_HYPHEN4. The character at index UUID_POS_VERSION must be '4'.
  //   The character at index UUID_POS_VARIANT must be one of '8', '9', 'A', or
  //   'B' (case-insensitive).

  // Quick initial checks for mandatory hyphens.
  if (uuid[UUID_POS_HYPHEN1] != '-' || uuid[UUID_POS_HYPHEN2] != '-' ||
      uuid[UUID_POS_HYPHEN3] != '-' || uuid[UUID_POS_HYPHEN4] != '-') {
    return 0;
  }

  // Check the version char is '4'.
  if (uuid[UUID_POS_VERSION] != '4') {
    return 0;
  }

  // Check the variant char is one of '8', '9', 'A', or 'B' (case-insensitive).
  char variant = uuid[UUID_POS_VARIANT];
  switch (variant) {
    case '8':
    case '9':
    case 'A':
    case 'B':
    case 'a':
    case 'b':
      break;
    default:
      return 0;
  }

  // Check the rest of the characters for hex digits
  // (excluding the four known hyphen positions)
  static const int hyphenPositions[4] = {UUID_POS_HYPHEN1, UUID_POS_HYPHEN2,
                                         UUID_POS_HYPHEN3, UUID_POS_HYPHEN4};
  int jdx = 0;  // index into hyphen_positions

  for (int i = 0; i < UUID_SIZE; i++) {
    if (jdx < 4 && i == hyphenPositions[jdx]) {
      // we already checked these are '-', so skip
      jdx++;
      continue;
    }
    // Check for hex digit
    if (!isxdigit((unsigned char)uuid[i])) {
      return 0;
    }
  }

  return 1;
}

int aconfig_init(const char *currentAppId) {
  DPRINTF("Finding the configuration flash address for the current app\n");

  // Calculate the lookup table boundaries
  uint8_t *lookupStart = (uint8_t *)&_global_lookup_flash_start;
  uint8_t *lookupEnd =
      (uint8_t *)&_global_config_flash_start;  // one past the last valid lookup
                                               // byte
  size_t lookupLen = (size_t)(lookupEnd - lookupStart);

  // Loop through each lookup entry
  //    ACONFIG_LOOKUP_ENTRY_SIZE bytes per entry:
  //      first UUID_SIZE bytes => UUID
  //      next 2 bytes  => sector index
  //    Stop on zero-filled UUID or invalid data or out-of-bounds.
  uint8_t *ptr = lookupStart;
  uintptr_t flashAddress = 0;  // Will remain 0 if we don't find a match

  while ((size_t)(ptr - lookupStart) + ACONFIG_LOOKUP_ENTRY_SIZE <= lookupLen) {
    DPRINTF("Lookup entry at %X is %s\n", ptr, (const char *)ptr);

    // If the first byte is 0, we consider there are no more valid entries
    if (ptr[0] == 0) {
      break;
    }

    // Check if the UUID_SIZE bytes form a valid UUID4
    // If invalid, assume no further valid data
    if (!isValidUuid4((const char *)ptr)) {
      break;
    }

    // Compare with the given current_app_id
    if (memcmp(ptr, currentAppId, UUID_SIZE) == 0) {
      // We found our app ID
      // Next two bytes (little-endian) represent the sector number
      uint16_t sector =
          (uint16_t)(ptr[UUID_SIZE]) |
          ((uint16_t)(ptr[UUID_SIZE + 1]) << LEFT_SHIFT_EIGHT_BITS);

      // The lookup is the Booster's, but a sector past the config area
      // (30 sectors; index 30 is the lookup sector itself) would have this
      // app erase and rewrite flash it does not own on its next save.
      // Treated as no entry: the Booster takes over.
      size_t configLen = (size_t)((uintptr_t)&_global_lookup_flash_start -
                                  (uintptr_t)&_config_flash_start);
      if ((size_t)sector * FLASH_SECTOR_SIZE + ACONFIG_BUFFER_SIZE >
          configLen) {
        DPRINTF("Configuration sector %u is outside the config area\n",
                sector);
        break;
      }

      // Convert sector number to actual flash address
      flashAddress =
          (uintptr_t)&_config_flash_start + (sector * FLASH_SECTOR_SIZE);
      DPRINTF("Configuration flash address found sector:%u addr: 0x%X\n",
              sector, flashAddress);
      break;
    }

    // Move pointer to the next entry
    ptr += ACONFIG_LOOKUP_ENTRY_SIZE;
  }

  if (flashAddress == 0) {
    DPRINTF("Configuration flash address not found for the current app\n");
    return ACONFIG_APPKEYLOOKUP_ERROR;
  }

  DPRINTF("Initializing app settings\n");
  int err = settings_init(&gSettingsCtx, defaultEntries,
                          sizeof(defaultEntries) / sizeof(defaultEntries[0]),
                          flashAddress - XIP_BASE, ACONFIG_BUFFER_SIZE,
                          ACONFIG_MAGIC_NUMBER, ACONFIG_VERSION_NUMBER);

  // If the settings are not initialized, then we must initialize them with the
  // default values in the Booster application
  if (err < 0) {
    DPRINTF("Error initializing app settings.\n");
    return ACONFIG_INIT_ERROR;
  }

  DPRINTF("Settings app loaded.\n");

  settings_print(&gSettingsCtx, NULL);

  return ACONFIG_SUCCESS;
}

SettingsContext *aconfig_getContext(void) { return &gSettingsCtx; }