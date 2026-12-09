/* The checks the host unit tests are written with: see README.md here. */
#ifndef EMU_TESTS_UNIT_H
#define EMU_TESTS_UNIT_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "emumd_plugin.h"
#include "mdfw.h"

static int unitChecks, unitFails;

#define CHECK(cond)                                                    \
  do {                                                                 \
    unitChecks++;                                                      \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      unitFails++;                                                     \
    }                                                                  \
  } while (0)

#define CHECK_INT(got, want)                                           \
  do {                                                                 \
    long long g_ = (long long)(got), w_ = (long long)(want);           \
    unitChecks++;                                                      \
    if (g_ != w_) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s is %lld, expected %lld\n",       \
              __FILE__, __LINE__, #got, g_, w_);                       \
      unitFails++;                                                     \
    }                                                                  \
  } while (0)

#define CHECK_STR(got, want)                                           \
  do {                                                                 \
    const char *g_ = (got), *w_ = (want);                              \
    unitChecks++;                                                      \
    if (strcmp(g_, w_) != 0) {                                         \
      fprintf(stderr, "FAIL %s:%d: %s is \"%s\", expected \"%s\"\n",   \
              __FILE__, __LINE__, #got, g_, w_);                       \
      unitFails++;                                                     \
    }                                                                  \
  } while (0)

/* The firmware's own main() is not run: a test calls into the firmware. This
 * takes the place of the template's (weak) description of the app. */
const mdfw_app_t mdfw_app = {.name = "unit"};

static char unitCard[512];
static void unitLog(const char *line) { (void)line; }

/* Power the stand-in hardware on: blank flash, cleared RAM and cartridge
 * window, and the folder run.py made for this test as the microSD card. */
static void unit_power_on(int argc, char **argv) {
  static emumd_host_t host;
  snprintf(unitCard, sizeof(unitCard), "%s", argc > 1 ? argv[1] : "unit-card");
  mkdir(unitCard, 0777);
  host = (emumd_host_t){EMUMD_PLUGIN_ABI, unitCard, "", 0, unitLog};
  if (emumd_plugin_v1()->power_on(&host, 1000) != 0) {
    fprintf(stderr, "the stand-in hardware did not power on\n");
    exit(2);
  }
}

/* A folder on the card, by its path from the card's root ("devops/SUB"). */
static void unit_card_dir(const char *path) {
  char full[1024];
  snprintf(full, sizeof(full), "%s/%s", unitCard, path);
  mkdir(full, 0777);
}

/* A file on the card with these bytes. */
static void unit_card_file(const char *path, const void *data, size_t size) {
  char full[1024];
  snprintf(full, sizeof(full), "%s/%s", unitCard, path);
  FILE *f = fopen(full, "wb");
  if (f == NULL) {
    fprintf(stderr, "cannot write %s\n", full);
    exit(2);
  }
  fwrite(data, 1, size, f);
  fclose(f);
}

/* The last line of a test's main(): its exit code. */
#define UNIT_RESULT()                                                  \
  (printf("%d checks, %d failed\n", unitChecks, unitFails), unitFails != 0)

#endif
