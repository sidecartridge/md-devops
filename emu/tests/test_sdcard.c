/* The microSD card coming and going: when the firmware says it is gone, and
 * how it comes back. Device-only code (the host build's card is a folder), so
 * the driver under it is faked here: diskio.h in this folder.
 * UNITS:
 */
/* The host build has stand-ins for these: the firmware's own are tested under
 * other names. A function added to sdcard.c needs a line here (the link says
 * "duplicate symbol"). */
#define sdcard_changeSpiSpeed fw_sdcard_changeSpiSpeed
#define sdcard_dirExist fw_sdcard_dirExist
#define sdcard_ensureFolder fw_sdcard_ensureFolder
#define sdcard_getInfo fw_sdcard_getInfo
#define sdcard_getMountedInfo fw_sdcard_getMountedInfo
#define sdcard_getRemountRecoveries fw_sdcard_getRemountRecoveries
#define sdcard_initFilesystem fw_sdcard_initFilesystem
#define sdcard_isMounted fw_sdcard_isMounted
#define sdcard_loadDirectory fw_sdcard_loadDirectory
#define sdcard_mountFilesystem fw_sdcard_mountFilesystem
#define sdcard_noteResult fw_sdcard_noteResult
#define sdcard_pollRemount fw_sdcard_pollRemount
#define sdcard_setSpiSpeedSettings fw_sdcard_setSpiSpeedSettings
#define health_feed unit_health_feed

#include "sdcard.c"

#include "unit.h"

/* --- The card, faked ------------------------------------------------------ */

static bool cardIn = true;    /* answers its reads, and can be initialised */
static int glitches;          /* this many reads fail though the card is in */
static unsigned reads, inits, deinits, feeds;

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
  (void)pdrv;
  (void)buff;
  (void)sector;
  (void)count;
  reads++;
  if (glitches > 0) {
    glitches--;
    return RES_ERROR;
  }
  return cardIn ? RES_OK : RES_ERROR;
}

static void card_deinit(sd_card_t *card) {
  (void)card;
  deinits++;
}
static spi_t spi;
static sd_spi_if_t spiIf = {&spi};
static sd_card_t card = {false, &spiIf, card_deinit};

size_t sd_get_num(void) { return 1; }
sd_card_t *sd_get_by_num(size_t num) { return num == 0 ? &card : NULL; }
bool sd_init_driver(void) {
  inits++;
  return cardIn;
}
void unit_health_feed(void) { feeds++; }

/* One turn of the main loop, `ms` later. */
static void later(uint32_t ms) {
  sleep_ms(ms);
  sdcard_pollRemount();
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  static FATFS fs;

  CHECK_INT(sdcard_initFilesystem(&fs, "/devops"), SDCARD_INIT_OK);
  CHECK(sdcard_isMounted());
  CHECK_INT(inits, 1);

  /* --- The card is read every 2 s to notice a pull ----------------------- */
  sdcard_pollRemount(); /* the first turn only starts the clock */
  CHECK_INT(reads, 0);
  later(SDCARD_PRESENCE_POLL_MS - 100);
  CHECK_INT(reads, 0);
  later(200);
  CHECK_INT(reads, 1);
  CHECK(sdcard_isMounted());

  /* One failed read is a glitch: the card stays, and a good read after it
   * forgets the failure. */
  glitches = 1;
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  glitches = 1;
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  CHECK_INT(sdcard_getRemountRecoveries(), 0);

  /* Two in a row: gone. */
  cardIn = false;
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(!sdcard_isMounted());

  /* --- It is tried again every 2 s, and comes back ----------------------- */
  const unsigned initsBefore = inits;
  sdcard_pollRemount();
  CHECK_INT(inits, initsBefore + 1);
  CHECK_INT(deinits, 1); /* the driver is made to forget the old card */
  sdcard_pollRemount();
  CHECK_INT(inits, initsBefore + 1); /* not on every turn */
  later(SDCARD_REMOUNT_RETRY_MS + 100);
  CHECK_INT(inits, initsBefore + 2);
  CHECK(!sdcard_isMounted());
  CHECK_STR(bootFolder, "/devops"); /* still known, to try again with */
  cardIn = true;
  later(SDCARD_REMOUNT_RETRY_MS + 100);
  CHECK(sdcard_isMounted());
  CHECK_INT(sdcard_getRemountRecoveries(), 1);
  CHECK(feeds > 0); /* a remount is slow: the watchdog is fed around it */

  /* --- What an operation's result says about the card -------------------- */
  /* Nothing, when it is about the file or about resources. */
  unsigned readsBefore = reads;
  static const FRESULT harmless[] = {FR_OK, FR_NO_FILE, FR_NO_PATH, FR_DENIED,
                                     FR_EXIST, FR_LOCKED, FR_TOO_MANY_OPEN_FILES,
                                     FR_NOT_ENOUGH_CORE, FR_INVALID_NAME};
  for (size_t i = 0; i < sizeof(harmless) / sizeof(harmless[0]); i++) {
    sdcard_noteResult(harmless[i]);
    CHECK(sdcard_isMounted());
  }
  CHECK_INT(reads, readsBefore);

  /* A disk error asks the card itself, there and then. It answers: a glitch,
   * the card stays, and the next presence read starts from no failures. */
  feeds = 0;
  sdcard_noteResult(FR_DISK_ERR);
  CHECK_INT(reads, readsBefore + 1);
  CHECK(sdcard_isMounted());
  CHECK(feeds > 0); /* the failed operation may have used up seconds */
  glitches = 1;
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());
  later(SDCARD_PRESENCE_POLL_MS + 100);
  CHECK(sdcard_isMounted());

  /* It does not answer: gone at once, not at the next poll, so the request
   * after it is told there is no card. */
  cardIn = false;
  sdcard_noteResult(FR_DISK_ERR);
  CHECK(!sdcard_isMounted());

  /* Gone already: results are not looked at. */
  readsBefore = reads;
  sdcard_noteResult(FR_DISK_ERR);
  CHECK_INT(reads, readsBefore);
  cardIn = true;
  later(SDCARD_REMOUNT_RETRY_MS + 100);
  CHECK(sdcard_isMounted());
  CHECK_INT(sdcard_getRemountRecoveries(), 2);

  /* "Not ready", "no drive" and "no filesystem" are the card not answering:
   * gone at once, with no read to ask. */
  static const FRESULT gone[] = {FR_NOT_READY, FR_INVALID_DRIVE, FR_NO_FILESYSTEM};
  for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
    readsBefore = reads;
    sdcard_noteResult(gone[i]);
    CHECK(!sdcard_isMounted());
    CHECK_INT(reads, readsBefore);
    later(SDCARD_REMOUNT_RETRY_MS + 100);
    CHECK(sdcard_isMounted());
  }
  CHECK_INT(sdcard_getRemountRecoveries(), 5);
  return UNIT_RESULT();
}
