/* Finding this app's settings: the Booster's lookup table says which flash
 * sector they are in, and a sector outside the settings area is not followed.
 * UNITS: rp/src/aconfig.c
 */
#include "aconfig.c"

#include "unit.h"

#define OURS "44444444-4444-4444-8444-444444444444"
#define OTHER "11111111-1111-4111-9111-111111111111"

static uint8_t *lookup(void) { return (uint8_t *)_global_lookup_flash_start; }

static void entry(int index, const char *uuid, unsigned sector) {
  uint8_t *at = lookup() + index * ACONFIG_LOOKUP_ENTRY_SIZE;
  memcpy(at, uuid, UUID_SIZE);
  at[UUID_SIZE] = (uint8_t)(sector & 0xFF);
  at[UUID_SIZE + 1] = (uint8_t)(sector >> 8);
}

static void blank(void) {
  memset(lookup(), 0, (size_t)(_global_config_flash_start - _global_lookup_flash_start));
}

static const char *folder(void) {
  SettingsConfigEntry *e = settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_FOLDER);
  return e ? e->value : "(none)";
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  const size_t sectors =
      (size_t)(_global_lookup_flash_start - _config_flash_start) / FLASH_SECTOR_SIZE;
  CHECK_INT(sectors, 30);

  /* No table, or no entry for this app: the Booster's job. */
  blank();
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);
  entry(0, OTHER, 3);
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);
  /* Something that is not a table ends the search. */
  blank();
  entry(0, "not-a-uuid-not-a-uuid-not-a-uuid-not", 0);
  entry(1, OURS, 0);
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);

  /* Ours, after another app's: its sector. Blank, it holds no settings yet
   * (the Booster writes them at the app's first start), which is another
   * answer than "no entry"; the defaults are in memory. */
  blank();
  entry(0, OTHER, 3);
  entry(1, OURS, 5);
  CHECK_INT(aconfig_init(OURS), ACONFIG_INIT_ERROR);
  CHECK_INT(aconfig_getContext()->flashSettingsOffset,
            (uintptr_t)_config_flash_start - XIP_BASE + 5 * FLASH_SECTOR_SIZE);
  CHECK_STR(folder(), "/devops");
  /* What is saved goes to that sector and is there at the next start. */
  CHECK_INT(settings_put_string(aconfig_getContext(), ACONFIG_PARAM_FOLDER, "/games"), 0);
  CHECK_INT(settings_save(aconfig_getContext(), true), 0);
  CHECK(_config_flash_start[5 * FLASH_SECTOR_SIZE] != 0xFF);
  CHECK_INT(_config_flash_start[4 * FLASH_SECTOR_SIZE], 0xFF);
  CHECK_INT(_config_flash_start[6 * FLASH_SECTOR_SIZE], 0xFF);
  CHECK_INT(aconfig_init(OURS), ACONFIG_SUCCESS);
  CHECK_STR(folder(), "/games");

  /* The last sector of the area is good; the one after it is the lookup
   * table itself, and past that is not this app's flash: no entry. */
  blank();
  entry(0, OURS, (unsigned)sectors - 1);
  CHECK_INT(aconfig_init(OURS), ACONFIG_INIT_ERROR); /* followed, and blank */
  CHECK_INT(aconfig_getContext()->flashSettingsOffset,
            (uintptr_t)_config_flash_start - XIP_BASE + (sectors - 1) * FLASH_SECTOR_SIZE);
  blank();
  entry(0, OURS, (unsigned)sectors);
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);
  blank();
  entry(0, OURS, (unsigned)sectors + 1);
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);
  blank();
  entry(0, OURS, 0xFFFF);
  CHECK_INT(aconfig_init(OURS), ACONFIG_APPKEYLOOKUP_ERROR);
  return UNIT_RESULT();
}
