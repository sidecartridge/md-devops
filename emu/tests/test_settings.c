/* The settings library: defaults, what is kept in flash and read back, and
 * the refusals that keep a save from erasing flash that is not its own.
 * UNITS: rp/src/settings/settings.c
 */
#include "debug.h"

/* What the library says on the debug console, to be read back. */
#include <stdio.h>
static char said[4096];
#undef DPRINTF
#define DPRINTF(...)                                              \
  do {                                                            \
    size_t used_ = strlen(said);                                  \
    snprintf(said + used_, sizeof(said) - used_, __VA_ARGS__);    \
  } while (0)

#include "settings.c"

#include "constants.h"
#include "unit.h"

#define AREA ((uint32_t)((uintptr_t)_config_flash_start - XIP_BASE))
#define AREA_SIZE 4096u
#define MAGIC 0x1234
#define VERSION 0x0001

static const SettingsConfigEntry defaults[] = {
    {"FOLDER", SETTINGS_TYPE_STRING, "/devops"},
    {"COUNT", SETTINGS_TYPE_INT, "7"},
    {"FLAG", SETTINGS_TYPE_BOOL, "false"},
};

/* settings_init answers the number of entries when it read them from flash,
 * and -1 both when there was nothing stored (the defaults are loaded then)
 * and when it refused to start (nothing is). */
#define STORED(n) (n)
#define NOTHING_STORED (-1)
#define REFUSED (-1)

static const char *value_of(SettingsContext *ctx, const char *key) {
  SettingsConfigEntry *entry = settings_find_entry(ctx, key);
  return entry ? entry->value : "(none)";
}

static void test_defaults_and_storage(void) {
  SettingsContext ctx;
  memset(&ctx, 0, sizeof(ctx));
  /* Blank flash: the defaults, and the magic in front of them. */
  CHECK_INT(settings_init(&ctx, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION), NOTHING_STORED);
  CHECK_INT(ctx.configData.count, 4);
  CHECK_STR(value_of(&ctx, "FOLDER"), "/devops");
  CHECK_STR(value_of(&ctx, "COUNT"), "7");
  CHECK_STR(value_of(&ctx, "FLAG"), "false");
  CHECK_STR(value_of(&ctx, "MISSING"), "(none)");
  CHECK(settings_find_entry(&ctx, "lower") == NULL); /* not a key */
  CHECK(settings_find_entry(&ctx, "") == NULL);
  CHECK(settings_find_entry(NULL, "FOLDER") == NULL);

  CHECK_INT(settings_put_string(&ctx, "FOLDER", "/games"), 0);
  CHECK_INT(settings_put_integer(&ctx, "COUNT", -12), 0);
  CHECK_INT(settings_put_bool(&ctx, "FLAG", true), 0);
  CHECK_INT(settings_put_string(&ctx, "MISSING", "x"), -1); /* keys are the defaults' */
  CHECK_INT(settings_put_string(&ctx, "bad key", "x"), -1);
  CHECK_STR(value_of(&ctx, "COUNT"), "-12");
  CHECK_STR(value_of(&ctx, "FLAG"), "true");
  /* A value longer than its field is cut to it, NUL included. */
  char longValue[200];
  memset(longValue, 'v', sizeof(longValue) - 1);
  longValue[sizeof(longValue) - 1] = '\0';
  CHECK_INT(settings_put_string(&ctx, "FOLDER", longValue), 0);
  CHECK_INT(strlen(value_of(&ctx, "FOLDER")), SETTINGS_MAX_VALUE_LENGTH - 1);
  CHECK_INT(settings_put_string(&ctx, "FOLDER", "/games"), 0);

  /* Not saved: the next start has the defaults again. */
  SettingsContext again;
  memset(&again, 0, sizeof(again));
  CHECK_INT(settings_init(&again, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION), NOTHING_STORED);
  CHECK_STR(value_of(&again, "FOLDER"), "/devops");
  settings_deinit(&again);

  /* Saved: it has what was saved, and a setting this version adds takes its
   * default beside them. */
  CHECK_INT(settings_save(&ctx, true), 0);
  static const SettingsConfigEntry newer[] = {
      {"FOLDER", SETTINGS_TYPE_STRING, "/devops"},
      {"COUNT", SETTINGS_TYPE_INT, "7"},
      {"FLAG", SETTINGS_TYPE_BOOL, "false"},
      {"ADDED", SETTINGS_TYPE_STRING, "new"},
  };
  memset(&again, 0, sizeof(again));
  CHECK_INT(settings_init(&again, newer, 4, AREA, AREA_SIZE, MAGIC, VERSION), STORED(5));
  CHECK_STR(value_of(&again, "FOLDER"), "/games");
  CHECK_STR(value_of(&again, "COUNT"), "-12");
  CHECK_STR(value_of(&again, "FLAG"), "true");
  CHECK_STR(value_of(&again, "ADDED"), "new");
  settings_deinit(&again);

  /* Stored by another version of the layout: not read, the defaults. */
  memset(&again, 0, sizeof(again));
  CHECK_INT(settings_init(&again, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION + 1), NOTHING_STORED);
  CHECK_STR(value_of(&again, "FOLDER"), "/devops");
  settings_deinit(&again);

  /* Erased: blank flash again. */
  CHECK_INT(settings_erase(&ctx), 0);
  CHECK_INT(mdfw_flash[AREA], 0xFF);
  memset(&again, 0, sizeof(again));
  CHECK_INT(settings_init(&again, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION), NOTHING_STORED);
  CHECK_STR(value_of(&again, "FOLDER"), "/devops");
  settings_deinit(&again);
}

static void test_slots(void) {
  /* The area holds so many entries, and the magic takes one: one fewer
   * defaults fit, every one of them kept, and one more is refused (the last
   * was dropped silently). */
  const size_t slots = AREA_SIZE / sizeof(SettingsConfigEntry);
  SettingsConfigEntry *many = calloc(slots, sizeof(SettingsConfigEntry));
  for (size_t i = 0; i < slots; i++) {
    snprintf(many[i].key, sizeof(many[i].key), "KEY_%u", (unsigned)i);
    many[i].dataType = SETTINGS_TYPE_INT;
    snprintf(many[i].value, sizeof(many[i].value), "%u", (unsigned)i);
  }
  SettingsContext ctx;
  memset(&ctx, 0, sizeof(ctx));
  CHECK_INT(settings_init(&ctx, many, (uint16_t)(slots - 1), AREA, AREA_SIZE, MAGIC, VERSION),
            NOTHING_STORED);
  CHECK_INT(ctx.configData.count, slots);
  char last[SETTINGS_MAX_KEY_LENGTH];
  snprintf(last, sizeof(last), "KEY_%u", (unsigned)(slots - 2));
  CHECK(settings_find_entry(&ctx, last) != NULL);
  CHECK_INT(settings_save(&ctx, true), 0);
  SettingsContext again;
  memset(&again, 0, sizeof(again));
  CHECK_INT(settings_init(&again, many, (uint16_t)(slots - 1), AREA, AREA_SIZE, MAGIC, VERSION),
            STORED((int)slots));
  CHECK(settings_find_entry(&again, last) != NULL);
  settings_deinit(&again);
  settings_erase(&ctx);

  memset(&ctx, 0, sizeof(ctx));
  CHECK_INT(settings_init(&ctx, many, (uint16_t)slots, AREA, AREA_SIZE, MAGIC, VERSION), REFUSED);
  CHECK_INT(ctx.configData.count, 0);
  CHECK(ctx.configData.entries == NULL);
  free(many);
}

static void test_refusals(void) {
  /* The start of flash is the firmware itself. */
  uint8_t before[64];
  memset(mdfw_flash, 0x5A, sizeof(before));
  memcpy(before, mdfw_flash, sizeof(before));

  SettingsContext ctx;
  memset(&ctx, 0, sizeof(ctx));
  /* An area that is not whole flash pages, or does not start on one. */
  CHECK_INT(settings_init(&ctx, defaults, 3, AREA, AREA_SIZE + 100, MAGIC, VERSION), REFUSED);
  CHECK(ctx.configData.entries == NULL);
  CHECK_INT(settings_init(&ctx, defaults, 3, AREA + 256, AREA_SIZE, MAGIC, VERSION), REFUSED);
  CHECK(ctx.configData.entries == NULL);
  /* A start that did not finish has nothing to save: saving it erased a
   * sector and wrote nothing back, with no offset set, the first of flash. */
  memset(&ctx, 0, sizeof(ctx));
  CHECK_INT(settings_save(&ctx, true), -1);
  CHECK_INT(settings_init(&ctx, defaults, 3, AREA + 256, AREA_SIZE, MAGIC, VERSION), REFUSED);
  CHECK_INT(settings_save(&ctx, true), -1);
  CHECK_INT(settings_save(NULL, true), -1);
  CHECK(memcmp(before, mdfw_flash, sizeof(before)) == 0);
  CHECK_INT(mdfw_flash[AREA], 0xFF);
}

/* A key as flash can hold it, with no NUL inside its field: what comes after
 * the field is not part of the key. */
static void test_key_bounds(void) {
  char field[SETTINGS_MAX_KEY_LENGTH + 2];
  memset(field, 'A', SETTINGS_MAX_KEY_LENGTH);
  field[SETTINGS_MAX_KEY_LENGTH] = 'x'; /* not a key's character */
  field[SETTINGS_MAX_KEY_LENGTH + 1] = '\0';
  CHECK_INT(checkKeyFormat(field), 0);
  field[SETTINGS_MAX_KEY_LENGTH - 1] = 'x'; /* the field's last one still counts */
  said[0] = '\0';
  CHECK_INT(checkKeyFormat(field), -1);
  CHECK(strstr(said, "Ax'.") != NULL); /* the message stops there too */

  /* An entry in flash with such a key and a type that is none: the message
   * that names the key does not run on into the value. */
  SettingsContext ctx;
  memset(&ctx, 0, sizeof(ctx));
  CHECK_INT(settings_init(&ctx, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION), NOTHING_STORED);
  CHECK_INT(settings_save(&ctx, true), 0);
  SettingsConfigEntry *stored = (SettingsConfigEntry *)&mdfw_flash[AREA] + 1;
  memset(stored->key, 'A', sizeof(stored->key));
  memset(&stored->dataType, 'T', sizeof(stored->dataType));
  snprintf(stored->value, sizeof(stored->value), "VALUE");
  said[0] = '\0';
  SettingsContext again;
  memset(&again, 0, sizeof(again));
  settings_init(&again, defaults, 3, AREA, AREA_SIZE, MAGIC, VERSION);
  CHECK(strstr(said, "Invalid type format for key AAA") != NULL);
  CHECK(strstr(said, "VALUE") == NULL);
  settings_deinit(&again);
  settings_erase(&ctx);
  settings_deinit(&ctx);
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  test_defaults_and_storage();
  test_slots();
  test_refusals();
  test_key_bounds();
  return UNIT_RESULT();
}
