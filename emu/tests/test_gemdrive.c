/* GEMDRIVE on the RP side: the path and name rules, and the handlers, each
 * driven with the payload the ST sends and read back where the ST reads its
 * answer.
 * UNITS: rp/src/gemdrive.c
 */
#include "gemdrive.c"

#include "unit.h"

#define EFILNF (-33)
#define EPTHNF (-34)
#define ENHNDL (-35)
#define EACCDN (-36)
#define EIHNDL (-37)
#define ENSAME (-48)
#define ENMFIL (-49)
#define ERANGE (-64)
#define EINVFN (-32)

/* --- The ST's side of a command ------------------------------------------ */

static uint16_t words[700];

static void args(uint32_t d3, uint32_t d4, uint32_t d5, uint32_t d6) {
  const uint32_t d[4] = {d3, d4, d5, d6};
  memset(words, 0, sizeof(words));
  for (int i = 0; i < 4; i++) {
    words[i * 2] = (uint16_t)(d[i] & 0xFFFF);
    words[i * 2 + 1] = (uint16_t)(d[i] >> 16);
  }
}

/* Bytes as the ST sends a buffer: each pair is one big-endian word. */
static void bytes_at(int firstWord, const void *data, size_t size) {
  const uint8_t *b = data;
  for (size_t i = 0; i < size; i += 2) {
    words[firstWord + i / 2] =
        (uint16_t)((b[i] << 8) | (i + 1 < size ? b[i + 1] : 0));
  }
}

static void text_at(int firstWord, const char *text) {
  bytes_at(firstWord, text, strlen(text) + 1);
}

/* `count` characters with no NUL after them: a name longer than the buffer. */
static void endless_at(int firstWord, size_t count) {
  for (size_t i = 0; i < count / 2; i++) words[firstWord + i] = 0x4141; /* AA */
}

static void send(uint16_t command) {
  TransmissionProtocol protocol;
  memset(&protocol, 0, sizeof(protocol));
  protocol.command_id = command;
  gemdrive_command_cb(&protocol, words);
}

/* --- The ST's side of an answer ------------------------------------------ */

static int answer_word(uint32_t offset) {
  return (int16_t)READ_WORD(appFreeAddress(), offset);
}

static long answer_long(uint32_t offset) {
  return (int32_t)READ_AND_SWAP_LONGWORD(appFreeAddress(), offset);
}

/* Text as the ST reads it out of the window, a big-endian word at a time. */
static const char *answer_text(uint32_t offset, size_t size) {
  static char text[256];
  const uint8_t *b = (const uint8_t *)(appFreeAddress() + offset);
  for (size_t i = 0; i + 1 < size && i + 1 < sizeof(text); i += 2) {
    text[i] = (char)b[i + 1];
    text[i + 1] = (char)b[i];
  }
  text[size < sizeof(text) ? size : sizeof(text) - 1] = '\0';
  return text;
}

/* --- GEMDOS calls, as the m68k side makes them ---------------------------- */

#define OWNER 0x00012340u /* a basepage */

static long Fopen_(const char *name, uint32_t mode) {
  args(mode, OWNER, 0, 0);
  text_at(6, name);
  send(GEMDRIVE_CMD_FOPEN_CALL);
  return answer_long(GEMDRIVE_FOPEN_HANDLE_OFFSET);
}

static int Fcreate_(const char *name, uint32_t attribs) {
  args(attribs, OWNER, 0, 0);
  text_at(6, name);
  send(GEMDRIVE_CMD_FCREATE_CALL);
  return answer_word(GEMDRIVE_FCREATE_HANDLE_OFFSET);
}

static int Fclose_(long handle) {
  args((uint32_t)handle, 0, 0, 0);
  send(GEMDRIVE_CMD_FCLOSE_CALL);
  return answer_word(GEMDRIVE_FCLOSE_STATUS_OFFSET);
}

static int Fdelete_(const char *name) {
  args(0, 0, 0, 0);
  text_at(6, name);
  send(GEMDRIVE_CMD_FDELETE_CALL);
  return answer_word(GEMDRIVE_FDELETE_STATUS_OFFSET);
}

static long Frename_(const char *from, const char *to) {
  args(0, 0, 0, 0);
  text_at(6, from);
  text_at(6 + 64, to);
  send(GEMDRIVE_CMD_FRENAME_CALL);
  return answer_long(GEMDRIVE_FRENAME_STATUS_OFFSET);
}

static int Dsetpath_(const char *path) {
  args(0, 0, 0, 0);
  text_at(6, path);
  send(GEMDRIVE_CMD_DSETPATH_CALL);
  return answer_word(GEMDRIVE_SET_DPATH_STATUS_OFFSET);
}

static const char *Dgetpath_(void) {
  args(0, 0, 0, 0);
  send(GEMDRIVE_CMD_DGETPATH_CALL);
  return answer_text(GEMDRIVE_DEFAULT_PATH_OFFSET, GEMDRIVE_DEFAULT_PATH_LEN);
}

static long Fseek_(long handle, long offset, uint32_t mode) {
  args((uint32_t)handle, (uint32_t)offset, mode, 0);
  send(GEMDRIVE_CMD_FSEEK_CALL);
  return answer_long(GEMDRIVE_FSEEK_STATUS_OFFSET);
}

/* One chunk of an Fread: the bytes are left in the window. */
static long read_chunk(long handle, uint32_t total, uint32_t chunk) {
  args((uint32_t)handle, total, chunk, 0);
  send(GEMDRIVE_CMD_READ_BUFF_CALL);
  return answer_long(GEMDRIVE_READ_BYTES_OFFSET);
}

/* One chunk of an Fwrite, with the sequence number the ST gives it. */
static long write_chunk(long handle, const void *data, uint32_t size,
                        uint32_t sequence) {
  args((uint32_t)handle, size, sequence, 0);
  bytes_at(6, data, size);
  send(GEMDRIVE_CMD_WRITE_BUFF_CALL);
  return answer_long(GEMDRIVE_WRITE_BYTES_OFFSET);
}

static int Dcreate_(const char *path) {
  args(0, 0, 0, 0);
  text_at(6, path);
  send(GEMDRIVE_CMD_DCREATE_CALL);
  return answer_word(GEMDRIVE_DCREATE_STATUS_OFFSET);
}

static int Ddelete_(const char *path) {
  args(0, 0, 0, 0);
  text_at(6, path);
  send(GEMDRIVE_CMD_DDELETE_CALL);
  return answer_word(GEMDRIVE_DDELETE_STATUS_OFFSET);
}

/* Fattrib: read the attributes (set = 0) or set them. */
static long Fattrib_(const char *name, uint32_t set, uint32_t attribs) {
  args(set, attribs, 0, 0);
  text_at(6, name);
  send(GEMDRIVE_CMD_FATTRIB_CALL);
  return answer_long(GEMDRIVE_FATTRIB_STATUS_OFFSET);
}

/* Fdatime: read (set = 0) or set a file's time and date. */
static long Fdatime_(long handle, uint32_t set, uint16_t time, uint16_t date) {
  args(set, (uint32_t)handle, ((uint32_t)time << 16) | date, 0);
  send(GEMDRIVE_CMD_FDATETIME_CALL);
  return answer_long(GEMDRIVE_FDATETIME_STATUS_OFFSET);
}

#define DTA 0x00023450u

/* 0 and the name found, or the GEMDOS error. */
static int Fsfirst_(const char *spec, uint32_t attribs, char name[14]) {
  args(DTA, attribs, OWNER, 0);
  text_at(6, spec);
  send(GEMDRIVE_CMD_FSFIRST_CALL);
  const int found = answer_word(GEMDRIVE_DTA_F_FOUND_OFFSET);
  if (found == 0) {
    snprintf(name, 14, "%s", answer_text(GEMDRIVE_DTA_TRANSFER_OFFSET + 30, 14));
  }
  return found;
}

static int Fsnext_(char name[14]) {
  args(DTA, 0, 0, 0);
  send(GEMDRIVE_CMD_FSNEXT_CALL);
  const int found = answer_word(GEMDRIVE_DTA_F_FOUND_OFFSET);
  if (found == 0) {
    snprintf(name, 14, "%s", answer_text(GEMDRIVE_DTA_TRANSFER_OFFSET + 30, 14));
  }
  return found;
}

static void Pterm_(uint32_t basepage) {
  args(basepage, 0, 0, 0);
  send(GEMDRIVE_CMD_PTERM_CALL);
}

/* Every name a search finds, sorted, as "A B C". */
static const char *search_all(const char *spec, uint32_t attribs) {
  static char all[512];
  char names[32][14];
  int count = 0;
  char name[14];
  for (int r = Fsfirst_(spec, attribs, name); r == 0 && count < 32;
       r = Fsnext_(name)) {
    snprintf(names[count++], 14, "%s", name);
  }
  qsort(names, (size_t)count, 14, (int (*)(const void *, const void *))strcmp);
  all[0] = '\0';
  for (int i = 0; i < count; i++) {
    strcat(all, i ? " " : "");
    strcat(all, names[i]);
  }
  return all;
}

static int open_files(void) {
  int open = 0;
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) open += fileTable[i].inUse;
  return open;
}

static int open_searches(void) {
  int open = 0;
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) open += dtaTable[i].inUse;
  return open;
}

/* --- The rules ------------------------------------------------------------ */

static const char *normalized(const char *path) {
  static char out[GEMDRIVE_DEFAULT_PATH_LEN];
  snprintf(out, sizeof(out), "%s", path);
  normalizeEmulatedPath(out, sizeof(out));
  return out;
}

static void test_normalize(void) {
  CHECK_STR(normalized("\\A\\B"), "/A/B");
  CHECK_STR(normalized("/A\\B/"), "/A/B");
  CHECK_STR(normalized(""), "/");
  CHECK_STR(normalized("\\"), "/");
  CHECK_STR(normalized("\\A\\.\\B"), "/A/B");
  CHECK_STR(normalized("\\A\\..\\B"), "/B");
  /* ".." never climbs above the drive's root: no path leaves the folder. */
  CHECK_STR(normalized("\\..\\..\\B"), "/B");
  CHECK_STR(normalized("\\A\\..\\..\\..\\"), "/");
  CHECK_STR(normalized("..\\..\\..\\etc\\passwd"), "/etc/passwd");
}

static const char *sd_path(const char *atari, bool *fits) {
  static char out[GEMDRIVE_DEFAULT_PATH_LEN + 64];
  *fits = getLocalFullPathname(atari, out, sizeof(out));
  return out;
}

static void test_sd_path(void) {
  bool fits;
  snprintf(dpathStr, sizeof(dpathStr), "\\");
  CHECK_STR(sd_path("C:\\FOO\\BAR.PRG", &fits), "/devops/FOO/BAR.PRG");
  CHECK(fits);
  CHECK_STR(sd_path("\\FOO\\BAR.PRG", &fits), "/devops/FOO/BAR.PRG");
  CHECK_STR(sd_path("BAR.PRG", &fits), "/devops/BAR.PRG");
  CHECK_STR(sd_path("", &fits), "/devops/");
  CHECK_STR(sd_path("C:\\..\\..\\X.TXT", &fits), "/devops/X.TXT");
  /* Relative names go under the current folder; absolute ones do not. */
  snprintf(dpathStr, sizeof(dpathStr), "\\SUB");
  CHECK_STR(sd_path("BAR.PRG", &fits), "/devops/SUB/BAR.PRG");
  CHECK_STR(sd_path("..\\BAR.PRG", &fits), "/devops/BAR.PRG");
  CHECK_STR(sd_path("\\BAR.PRG", &fits), "/devops/BAR.PRG");
  CHECK_STR(sd_path("C:BAR.PRG", &fits), "/devops/BAR.PRG");
  snprintf(dpathStr, sizeof(dpathStr), "\\");

  /* Too long for the buffer: said so, never cut to a shorter name. */
  char longName[200];
  memset(longName, 'A', sizeof(longName) - 1);
  longName[0] = '\\';
  longName[sizeof(longName) - 1] = '\0';
  (void)sd_path(longName, &fits);
  CHECK(!fits);
  longName[100] = '\0';
  (void)sd_path(longName, &fits);
  CHECK(fits);
}

static void test_names(void) {
  char name[64];

  /* GEMDOS reads each part of a name as 8.3 and drops the rest. */
  snprintf(name, sizeof(name), "dmalogo.imgg");
  CHECK(cutGemdos83(name));
  CHECK_STR(name, "dmalogo.img");
  snprintf(name, sizeof(name), "\\FOLDERNAME1\\LONGFILENAME.TEXT");
  CHECK(cutGemdos83(name));
  CHECK_STR(name, "\\FOLDERNA\\LONGFILE.TEX");
  snprintf(name, sizeof(name), "\\A\\SHORT.TXT");
  CHECK(!cutGemdos83(name));
  CHECK_STR(name, "\\A\\SHORT.TXT");

  /* What a search reports for a name on the card. */
  char out[14];
  normalizeShort83("readme.txt", out);
  CHECK_STR(out, "README.TXT");
  normalizeShort83("NOEXT", out);
  CHECK_STR(out, "NOEXT");
  normalizeShort83("a b.c", out);
  CHECK_STR(out, "AB.C");

  CHECK(wildcardMatch("*", "ANY.TXT"));
  CHECK(wildcardMatch("*.PRG", "game.prg"));
  CHECK(!wildcardMatch("*.PRG", "GAME.TOS"));
  CHECK(wildcardMatch("G?ME.*", "GAME.PRG"));
  CHECK(!wildcardMatch("G?ME", "GAMES"));

  CHECK_INT(gemdosResourceError(FR_TOO_MANY_OPEN_FILES, EFILNF), ENHNDL);
  CHECK_INT(gemdosResourceError(FR_NOT_ENOUGH_CORE, EFILNF), -39);
  CHECK_INT(gemdosResourceError(FR_NO_FILE, EFILNF), EFILNF);
}

static size_t split(const char *spec, char dir[192], char pattern[16]) {
  return splitDirAndPattern(spec, dir, 192, pattern, 16);
}

static void test_search_rules(void) {
  char dir[192], pattern[16];

  CHECK_INT(split("C:\\GAMES\\*.PRG", dir, pattern), 0);
  CHECK_STR(dir, "\\GAMES\\");
  CHECK_STR(pattern, "*.PRG");
  /* A drive letter alone is that drive's current folder. */
  CHECK_INT(split("C:*.PRG", dir, pattern), 0);
  CHECK_STR(dir, "");
  CHECK_STR(pattern, "*.PRG");
  split("*.*", dir, pattern);
  CHECK_STR(pattern, "*");
  split("\\GAMES\\", dir, pattern);
  CHECK_STR(pattern, "*");
  split("readme.txt", dir, pattern);
  CHECK_STR(pattern, "README.TXT");
  /* "NAME.*" is searched as "NAME*", with the length of NAME to tell
   * NAMEX.TXT apart afterwards. */
  CHECK_INT(split("\\GAMES\\PROG.*", dir, pattern), 4);
  CHECK_STR(pattern, "PROG*");
  CHECK_INT(split("PR*G.*", dir, pattern), 0);

  FILINFO info;
  memset(&info, 0, sizeof(info));
  snprintf(info.fname, sizeof(info.fname), "PROG.TXT");
  CHECK(!nameBeyondStem(4, &info));
  snprintf(info.fname, sizeof(info.fname), "PROG");
  CHECK(!nameBeyondStem(4, &info));
  snprintf(info.fname, sizeof(info.fname), "PROGX.TXT");
  CHECK(nameBeyondStem(4, &info));
  CHECK(!nameBeyondStem(0, &info));

  /* TOS's rule: a file always matches, a folder only with FA_DIR ($10), and
   * a mask of exactly FA_LABEL ($08) matches nothing on this drive. */
  static const uint8_t fileBits[] = {0, AM_RDO, AM_HID, AM_SYS, AM_ARC,
                                     AM_RDO | AM_HID | AM_SYS | AM_ARC};
  static const uint8_t masks[] = {0x00, 0x01, 0x02, 0x04, 0x10, 0x20, 0x27, 0x3F};
  for (size_t f = 0; f < sizeof(fileBits); f++) {
    info.fattrib = fileBits[f];
    for (size_t m = 0; m < sizeof(masks); m++) {
      CHECK(entryMatchesAttribs(&info, masks[m]));
    }
    CHECK(!entryMatchesAttribs(&info, 0x08));
  }
  info.fattrib = AM_DIR;
  CHECK(!entryMatchesAttribs(&info, 0x00));
  CHECK(!entryMatchesAttribs(&info, 0x27));
  CHECK(entryMatchesAttribs(&info, 0x10));
  CHECK(entryMatchesAttribs(&info, 0x3F));
  CHECK(!entryMatchesAttribs(&info, 0x08));

  snprintf(info.fname, sizeof(info.fname), "._RESOURCE");
  CHECK(isHiddenEntry(&info));
  snprintf(info.fname, sizeof(info.fname), "FILE.TXT");
  CHECK(!isHiddenEntry(&info));
}

static void test_payload_path(void) {
  char out[GEMDRIVE_DEFAULT_PATH_LEN];
  args(0, 0, 0, 0);
  text_at(0, "\\DESKTOP.INF");
  CHECK(readPayloadAtariPath(words, out, sizeof(out)));
  CHECK_STR(out, "\\DESKTOP.INF");
  /* No NUL in what the buffer holds: longer than it, refused. */
  endless_at(0, 200);
  CHECK(!readPayloadAtariPath(words, out, sizeof(out)));
}

/* --- The handlers --------------------------------------------------------- */

static void test_open_close(void) {
  CHECK_INT(Fopen_("C:\\NOFILE.TXT", 0), EFILNF);
  CHECK_INT(Fopen_("\\NOFOLDER\\A.TXT", 0), EFILNF);
  /* A folder's name is not a file. */
  CHECK_INT(Fopen_("\\SUB", 0), EFILNF);

  const long h = Fopen_("\\HELLO.TXT", 0);
  CHECK_INT(h, GEMDRIVE_FIRST_FD);
  CHECK_INT(open_files(), 1);
  CHECK_INT(Fclose_(h), 0);
  CHECK_INT(open_files(), 0);
  CHECK_INT(Fclose_(h), EIHNDL); /* twice */
  CHECK_INT(Fclose_(3), EIHNDL); /* not GEMDRIVE's */

  /* Lower case, a relative name and the 8.3 reading of a longer one. */
  CHECK_INT(Fclose_(Fopen_("c:\\hello.txt", 0)), 0);
  CHECK_INT(Fclose_(Fopen_("HELLO.TXT", 0)), 0);
  CHECK_INT(Fclose_(Fopen_("\\HELLO.TXTT", 0)), 0);

  /* The open mode is its low two bits: 3 is read and write, not read-only,
   * and the sharing bits above are ignored. */
  static const struct {
    uint32_t mode;
    bool reads, writes;
  } modes[] = {{0, true, false}, {1, false, true}, {2, true, true},
               {3, true, true},  {0x40, true, false}, {0x42, true, true}};
  for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
    const long handle = Fopen_("\\SCRATCH.TXT", modes[i].mode);
    CHECK(handle >= GEMDRIVE_FIRST_FD);
    FIL *fp = &fileSlotByHandle((uint16_t)handle)->fp;
    UINT n = 0;
    char byte = 'x';
    CHECK_INT(f_write(fp, &byte, 1, &n) == FR_OK && n == 1, modes[i].writes);
    f_lseek(fp, 0);
    CHECK_INT(f_read(fp, &byte, 1, &n) == FR_OK && n == 1, modes[i].reads);
    CHECK_INT(Fclose_(handle), 0);
  }

  /* A name too long for its buffer is a path not found, never another file:
   * cut, "\HELLO.TXT" plus padding would have opened HELLO.TXT. */
  args(0, OWNER, 0, 0);
  endless_at(6, 256);
  send(GEMDRIVE_CMD_FOPEN_CALL);
  CHECK_INT(answer_long(GEMDRIVE_FOPEN_HANDLE_OFFSET), EPTHNF);
  char longName[200];
  memset(longName, 'A', sizeof(longName) - 1);
  longName[0] = '\\';
  longName[sizeof(longName) - 1] = '\0';
  CHECK_INT(Fopen_(longName, 0), EPTHNF);
  CHECK_INT(open_files(), 0);

  /* Every handle taken: out of handles, not "file not found". */
  long handles[GEMDRIVE_MAX_OPEN_FILES];
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) {
    handles[i] = Fopen_("\\HELLO.TXT", 0);
    CHECK_INT(handles[i], GEMDRIVE_FIRST_FD + i);
  }
  CHECK_INT(Fopen_("\\HELLO.TXT", 0), ENHNDL);
  CHECK_INT(Fcreate_("\\MORE.TXT", 0), ENHNDL);
  /* A process that ends closes what it left open, and only its own. */
  fileTable[0].owner = 0x00099990u;
  Pterm_(OWNER);
  CHECK_INT(open_files(), 1);
  CHECK_INT(Fclose_(handles[0]), 0);
}

static void test_create_delete(void) {
  CHECK_INT(Fdelete_("\\NOFILE.TXT"), EFILNF);
  CHECK_INT(Fdelete_("\\NOFOLDER\\A.TXT"), EFILNF);
  /* Fdelete removes files: a folder is "file not found", and stays. */
  CHECK_INT(Fdelete_("\\SUB"), EFILNF);
  CHECK_INT(Dsetpath_("\\SUB"), 0);
  CHECK_INT(Dsetpath_("\\"), 0);

  const int h = Fcreate_("\\NEW.TXT", 0);
  CHECK_INT(h, GEMDRIVE_FIRST_FD);
  /* Open through GEMDRIVE: refused, whatever name it is asked by. */
  CHECK_INT(Fdelete_("\\NEW.TXT"), EACCDN);
  CHECK_INT(Fdelete_("c:\\new.txt"), EACCDN);
  CHECK_INT(Fclose_(h), 0);
  CHECK_INT(Fdelete_("\\NEW.TXT"), 0);
  CHECK_INT(Fdelete_("\\NEW.TXT"), EFILNF);

  CHECK_INT(Fcreate_("\\NOFOLDER\\NEW.TXT", 0), EPTHNF);
  args(0, OWNER, 0, 0);
  endless_at(6, 128);
  send(GEMDRIVE_CMD_FCREATE_CALL);
  CHECK_INT(answer_word(GEMDRIVE_FCREATE_HANDLE_OFFSET), EPTHNF);
  args(0, 0, 0, 0);
  endless_at(6, 128);
  send(GEMDRIVE_CMD_FDELETE_CALL);
  CHECK_INT(answer_word(GEMDRIVE_FDELETE_STATUS_OFFSET), EPTHNF);
  CHECK_INT(open_files(), 0);
}

/* A file on the card, as it is. */
static const char *card_text(const char *sdPath) {
  static char text[64];
  FIL f;
  UINT n = 0;
  text[0] = '\0';
  if (f_open(&f, sdPath, FA_READ) == FR_OK) {
    f_read(&f, text, sizeof(text) - 1, &n);
    f_close(&f);
  }
  text[n] = '\0';
  return text;
}

static void test_write(void) {
  const int h = Fcreate_("\\OUT.TXT", 0);
  CHECK(h >= GEMDRIVE_FIRST_FD);
  CHECK_INT(write_chunk(h, "hello ", 6, 1), 6);
  /* The same chunk again (the ST did not hear the answer): the same answer,
   * and nothing written a second time. */
  CHECK_INT(write_chunk(h, "hello ", 6, 1), 6);
  CHECK_INT(write_chunk(h, "hello ", 6, 1), 6);
  /* An odd count: its last byte too, and nothing after it. */
  CHECK_INT(write_chunk(h, "world", 5, 2), 5);
  CHECK_INT(write_chunk(h, "!", 1, 3), 1);
  CHECK_INT(write_chunk(h, "", 0, 4), 0);
  CHECK_INT(write_chunk(99, "x", 1, 5), EIHNDL);
  CHECK_INT(Fclose_(h), 0);
  CHECK_STR(card_text("/devops/OUT.TXT"), "hello world!");

  /* Created again, it is empty; and one open for reading takes no write. */
  const int again = Fcreate_("\\OUT.TXT", 0);
  CHECK_INT(Fclose_(again), 0);
  CHECK_STR(card_text("/devops/OUT.TXT"), "");
  const long reader = Fopen_("\\HELLO.TXT", 0);
  CHECK(write_chunk(reader, "x", 1, 1) < 0);
  CHECK_INT(Fclose_(reader), 0);
  CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
  CHECK_INT(Fdelete_("\\OUT.TXT"), 0);
}

static void test_folders(void) {
  CHECK_INT(Dcreate_("\\MADE"), 0);
  CHECK_INT(Dsetpath_("\\MADE"), 0);
  CHECK_INT(Dsetpath_("\\"), 0);
  CHECK_INT(Dcreate_("\\MADE"), EACCDN);             /* there already */
  CHECK_INT(Dcreate_("\\NOFOLDER\\MADE"), EPTHNF);
  CHECK_INT(Fclose_(Fcreate_("\\MADE\\IN.TXT", 0)), 0);
  /* Ddelete removes folders, and only empty ones: a file is "path not
   * found", and stays. */
  CHECK_INT(Ddelete_("\\MADE"), EACCDN);
  CHECK_INT(Ddelete_("\\MADE\\IN.TXT"), EPTHNF);
  CHECK_INT(Fdelete_("\\MADE\\IN.TXT"), 0);
  CHECK_INT(Ddelete_("\\MADE"), 0);
  CHECK_INT(Ddelete_("\\MADE"), EPTHNF);
  CHECK_INT(Dsetpath_("\\MADE"), EPTHNF);
  args(0, 0, 0, 0);
  endless_at(6, 128);
  send(GEMDRIVE_CMD_DCREATE_CALL);
  CHECK_INT(answer_word(GEMDRIVE_DCREATE_STATUS_OFFSET), EPTHNF);
  args(0, 0, 0, 0);
  endless_at(6, 128);
  send(GEMDRIVE_CMD_DDELETE_CALL);
  CHECK_INT(answer_word(GEMDRIVE_DDELETE_STATUS_OFFSET), EPTHNF);
}

static void test_attributes_and_dates(void) {
  CHECK_INT(Fattrib_("\\NOFILE.TXT", 0, 0), EFILNF);
  CHECK_INT(Fattrib_("\\SUB", 0, 0) & 0x10, 0x10); /* a folder */
  CHECK_INT(Fattrib_("\\HELLO.TXT", 0, 0) & 0x17, 0);
  /* Setting answers what was asked for, as TOS does. */
  CHECK_INT(Fattrib_("\\HELLO.TXT", 1, 0x02), 0x02);
  CHECK_INT(Fattrib_("\\HELLO.TXT", 1, 0x00), 0x00);

  const long h = Fopen_("\\SCRATCH.TXT", 2);
  const uint16_t time = (uint16_t)((13 << 11) | (45 << 5) | 15);
  const uint16_t date = (uint16_t)(((2026 - 1980) << 9) | (12 << 5) | 10);
  /* Only that both are answered: the card here is a folder on this computer,
   * and its stand-in for f_utime does not keep the time (emu/standins.c). */
  CHECK_INT(Fdatime_(h, 1, time, date), 0);
  CHECK_INT(Fdatime_(h, 0, 0, 0), 0);
  CHECK(answer_long(GEMDRIVE_FDATETIME_DATE_OFFSET) != 0);
  CHECK_INT(Fdatime_(99, 0, 0, 0), EIHNDL);
  CHECK_INT(Fdatime_(99, 1, time, date), EIHNDL);
  CHECK_INT(Fclose_(h), 0);
}

static void test_read_only(void) {
  unit_card_file("devops/RO.TXT", "ro", 2);
  CHECK_INT(f_chmod("/devops/RO.TXT", AM_RDO, AM_RDO), FR_OK);
  CHECK_INT(Fattrib_("\\RO.TXT", 0, 0) & 0x01, 0x01);
  /* It reads; writing it and creating over it are refused with "access
   * denied", not "file not found". (Deleting it is too, on the device: the
   * card here is a folder, which lets a read-only file be removed.) */
  CHECK_INT(Fclose_(Fopen_("\\RO.TXT", 0)), 0);
  CHECK_INT(Fopen_("\\RO.TXT", 1), EACCDN);
  CHECK_INT(Fopen_("\\RO.TXT", 2), EACCDN);
  CHECK_INT(Fcreate_("\\RO.TXT", 0), EACCDN);
  CHECK_INT(open_files(), 0);
  CHECK_STR(card_text("/devops/RO.TXT"), "ro");
  CHECK_INT(Fattrib_("\\RO.TXT", 1, 0x00), 0x00);
  CHECK_INT(Fdelete_("\\RO.TXT"), 0);
}

static void test_rename(void) {
  unit_card_file("devops/OLD.TXT", "old", 3);
  CHECK_INT(Frename_("\\NOFILE.TXT", "\\X.TXT"), EFILNF);
  /* A new name on another drive is ENSAME once the file is found to exist,
   * and the file stays where it was. */
  CHECK_INT(Frename_("\\OLD.TXT", "D:\\OLD.TXT"), ENSAME);
  CHECK_INT(Frename_("\\NOFILE.TXT", "D:\\X.TXT"), EFILNF);
  CHECK_INT(Fclose_(Fopen_("\\OLD.TXT", 0)), 0);
  /* This drive's own letter, in either case, is not another drive. */
  CHECK_INT(Frename_("\\OLD.TXT", "c:\\NEW1.TXT"), 0);
  CHECK_INT(Frename_("C:\\NEW1.TXT", "C:\\SUB\\NEW2.TXT"), 0);
  CHECK_INT(Fclose_(Fopen_("\\SUB\\NEW2.TXT", 0)), 0);
  /* Onto a name that exists. */
  CHECK_INT(Frename_("\\SUB\\NEW2.TXT", "\\HELLO.TXT"), EACCDN);
  CHECK_INT(Fdelete_("\\SUB\\NEW2.TXT"), 0);

  args(0, 0, 0, 0);
  text_at(6, "\\HELLO.TXT");
  endless_at(6 + 64, 128);
  send(GEMDRIVE_CMD_FRENAME_CALL);
  CHECK_INT(answer_long(GEMDRIVE_FRENAME_STATUS_OFFSET), EPTHNF);
}

static void test_paths(void) {
  CHECK_STR(Dgetpath_(), "\\");
  CHECK_INT(Dsetpath_("\\NOFOLDER"), EPTHNF);
  CHECK_INT(Dsetpath_("\\HELLO.TXT"), EPTHNF); /* a file */
  CHECK_STR(Dgetpath_(), "\\");
  CHECK_INT(Dsetpath_("C:\\SUB"), 0);
  CHECK_STR(Dgetpath_(), "\\SUB");
  CHECK_INT(Fclose_(Fopen_("INSIDE.TXT", 0)), 0); /* relative to it */
  CHECK_INT(Dsetpath_("DEEP"), 0);
  CHECK_STR(Dgetpath_(), "\\SUB\\DEEP");
  CHECK_INT(Dsetpath_(".."), 0);
  CHECK_STR(Dgetpath_(), "\\SUB");
  /* ".." stops at the root. */
  CHECK_INT(Dsetpath_("..\\..\\.."), 0);
  CHECK_STR(Dgetpath_(), "\\");
  CHECK_INT(Dsetpath_("c:\\sub"), 0);
  CHECK_INT(Dsetpath_("\\"), 0);

  args(0, 0, 0, 0);
  endless_at(6, 128);
  send(GEMDRIVE_CMD_DSETPATH_CALL);
  CHECK_INT(answer_word(GEMDRIVE_SET_DPATH_STATUS_OFFSET), EPTHNF);
  CHECK_STR(Dgetpath_(), "\\");
}

static void test_seek_read(void) {
  const long h = Fopen_("\\DATA.BIN", 0);
  CHECK(h >= GEMDRIVE_FIRST_FD);
  CHECK_INT(Fseek_(h, 0, 2), 5001);
  CHECK_INT(Fseek_(h, 10, 0), 10);
  CHECK_INT(Fseek_(h, 5, 1), 15);
  CHECK_INT(Fseek_(h, -1, 2), 5000);
  /* Outside the file: ERANGE, and the position stays. */
  CHECK_INT(Fseek_(h, 1, 2), ERANGE);
  CHECK_INT(Fseek_(h, -1, 0), ERANGE);
  CHECK_INT(Fseek_(h, 6000, 0), ERANGE);
  CHECK_INT(Fseek_(h, 0, 1), 5000);
  CHECK_INT(Fseek_(h, 0, 3), EINVFN);
  CHECK_INT(Fseek_(99, 0, 0), EIHNDL);

  /* A chunk is what is still owed, 4 KB at most, and reaches the ST byte for
   * byte, an odd last byte included. */
  CHECK_INT(Fseek_(h, 0, 0), 0);
  CHECK_INT(read_chunk(h, 5001, 5001), GEMDRIVE_READ_BUFFER_SIZE);
  const uint8_t *b = (const uint8_t *)(appFreeAddress() + GEMDRIVE_READ_BUFFER_OFFSET);
  CHECK_INT(b[1], 0);      /* byte 0, as the ST reads the word */
  CHECK_INT(b[0], 1);      /* byte 1 */
  CHECK_INT(b[4094], 4095 % 251);
  CHECK_INT(read_chunk(h, 5001, 905), 905);
  CHECK_INT(b[905], 5000 % 251); /* byte 904, the odd one: swapped too */
  CHECK_INT(b[1], 4096 % 251);
  CHECK_INT(read_chunk(h, 5001, 100), 0); /* the end */
  CHECK_INT(read_chunk(99, 10, 10), EIHNDL);
  CHECK_INT(Fclose_(h), 0);
}

static void test_search(void) {
  char name[14];
  /* TOS's rule on the mask: files whatever it is, folders with $10. */
  CHECK_STR(search_all("\\FIND\\*.*", 0x00), "PROG PROG.TXT PROGX.TXT");
  CHECK_STR(search_all("\\FIND\\*.*", 0x10), "FOLDER PROG PROG.TXT PROGX.TXT");
  CHECK_STR(search_all("\\FIND\\*.*", 0x3F), "FOLDER PROG PROG.TXT PROGX.TXT");
  CHECK_INT(Fsfirst_("\\FIND\\*.*", 0x08, name), EFILNF);
  /* "NAME.*" finds NAME and NAME.TXT, not NAMEX.TXT. */
  CHECK_STR(search_all("\\FIND\\PROG.*", 0x00), "PROG PROG.TXT");
  CHECK_STR(search_all("\\FIND\\*.TXT", 0x00), "PROG.TXT PROGX.TXT");
  CHECK_STR(search_all("c:\\find\\progx.txt", 0x00), "PROGX.TXT");
  CHECK_STR(search_all("\\FIND\\FOLDER", 0x10), "FOLDER");
  CHECK_INT(Fsfirst_("\\FIND\\FOLDER", 0x00, name), EFILNF);
  CHECK_INT(Fsfirst_("\\FIND\\*.PRG", 0x00, name), EFILNF);
  CHECK_INT(Fsfirst_("\\NOFOLDER\\*.*", 0x00, name), EPTHNF);
  /* The end of a search is "no more files". */
  CHECK_INT(Fsfirst_("\\FIND\\*.TXT", 0x00, name), 0);
  CHECK_INT(Fsnext_(name), 0);
  CHECK_INT(Fsnext_(name), ENMFIL);
  /* A search walked to its end, or that found nothing, holds nothing. */
  CHECK_INT(open_searches(), 0);
  CHECK_INT(Fsnext_(name), ENMFIL);

  /* One left half way holds a folder open until its process ends. */
  CHECK_INT(Fsfirst_("\\FIND\\*.*", 0x00, name), 0);
  CHECK_INT(open_searches(), 1);
  Pterm_(0x00099990u);
  CHECK_INT(open_searches(), 1);
  Pterm_(OWNER);
  CHECK_INT(open_searches(), 0);

  args(DTA, 0, OWNER, 0);
  endless_at(6, 192);
  send(GEMDRIVE_CMD_FSFIRST_CALL);
  CHECK_INT(answer_word(GEMDRIVE_DTA_F_FOUND_OFFSET), EPTHNF);
}

/* The ST's boot check-in, HELLO, then which TOS booted. HELLO resets the
 * session, so this runs last. */
static void test_machine(void) {
  gemdrive_machine_t m;
  CHECK(!gemdrive_getMachine(&m));
  CHECK(!m.checkedIn);
  CHECK(!m.tosKnown);

  args(0x000F8000u, 0x00100000u, 1024, 0x00000000u); /* screen, phystop, KB, _MCH */
  send(GEMDRIVE_CMD_HELLO);
  CHECK(gemdrive_getMachine(&m));
  CHECK_INT(m.screenBase, 0x000F8000u);
  CHECK_INT(m.phystop, 0x00100000u);
  CHECK_INT(m.totalRamKb, 1024);
  CHECK(!m.phystopMismatch);
  CHECK_INT(m.machine, 0);
  CHECK(!m.tosKnown); /* HELLO alone says nothing of TOS */

  args(0x01040007u, 0x04061989u, 0, 0); /* os_version << 16 | os_conf, os_date */
  send(GEMDRIVE_CMD_TOS);
  CHECK(gemdrive_getMachine(&m));
  CHECK(m.tosKnown);
  CHECK_INT(m.tosVersion, 0x0104);
  CHECK_INT(m.tosConf, 0x0007);
  CHECK_INT(m.tosDate, 0x04061989u);

  /* The next boot may be another TOS, or another machine: HELLO forgets
   * the TOS until it is sent again. */
  args(0x003F8000u, 0x00400000u, 1024, 0x00010010u);
  send(GEMDRIVE_CMD_HELLO);
  CHECK(gemdrive_getMachine(&m));
  CHECK(!m.tosKnown);
  CHECK_INT(m.tosVersion, 0);
  CHECK_INT(m.machine, 0x00010010u);
  CHECK(m.phystopMismatch); /* 4 MB said, 1 MB in the banks */
}

/* HELLO's RAM against _phystop: {_phystop, KB from the banks, KB reported,
 * mismatch}. The MMU has one value for a second bank of 128 KB and for no
 * second bank, so a 512 KB ST sends 640. */
static void test_ram(void) {
  static const struct {
    uint32_t phystop, sentKb, ramKb;
    bool mismatch;
  } cases[] = {
      {0x00080000u, 640, 512, false},   /* 512 KB */
      {0x00200000u, 2176, 2048, false}, /* 2 MB */
      {0x000A0000u, 640, 640, false},   /* the second bank is there */
      {0x00220000u, 2176, 2176, false},
      {0x00400000u, 4096, 4096, false},
      {0x00080000u, 1024, 1024, true}, /* _phystop lowered */
      {0x000E0000u, 1024, 1024, true}, /* by 128 KB, with 512 KB in each bank */
      {0x003E0000u, 4096, 4096, true},
      {0x00070000u, 640, 640, true},
      {0x00080000u, 0, 0, false}, /* banks the ST did not recognise */
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    gemdrive_machine_t m;
    args(0x00078000u, cases[i].phystop, cases[i].sentKb, 0);
    send(GEMDRIVE_CMD_HELLO);
    CHECK(gemdrive_getMachine(&m));
    CHECK_INT(m.phystop, cases[i].phystop);
    CHECK_INT(m.totalRamKb, cases[i].ramKb);
    CHECK_INT(m.phystopMismatch, cases[i].mismatch);
  }
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  unit_card_dir("devops");
  unit_card_dir("devops/SUB");
  unit_card_dir("devops/SUB/DEEP");
  unit_card_dir("devops/FIND");
  unit_card_dir("devops/FIND/FOLDER");
  unit_card_file("devops/HELLO.TXT", "hello", 5);
  unit_card_file("devops/SCRATCH.TXT", "scratch", 7);
  unit_card_file("devops/SUB/INSIDE.TXT", "inside", 6);
  unit_card_file("devops/FIND/PROG", "1", 1);
  unit_card_file("devops/FIND/PROG.TXT", "2", 1);
  unit_card_file("devops/FIND/PROGX.TXT", "3", 1);
  static uint8_t data[5001];
  for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i % 251);
  unit_card_file("devops/DATA.BIN", data, sizeof(data));

  FATFS fs;
  CHECK_INT(f_mount(&fs, "", 1), FR_OK);
  gemdrive_init();

  test_normalize();
  test_sd_path();
  test_names();
  test_search_rules();
  test_payload_path();
  test_open_close();
  test_create_delete();
  test_write();
  test_folders();
  test_attributes_and_dates();
  test_read_only();
  test_rename();
  test_paths();
  test_seek_read();
  test_search();
  test_machine();
  test_ram();
  return UNIT_RESULT();
}
