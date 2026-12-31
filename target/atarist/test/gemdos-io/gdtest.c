/* SPDX-License-Identifier: GPL-3.0-only
 *
 * GDTEST.TOS: GEMDOS file reads and seeks on the GEMDRIVE drive.
 *
 * Run it from the GEMDRIVE folder through the Runner. It writes its own
 * files in the current folder, checks what GEMDOS gives back, deletes them,
 * and exits with the number of failed checks, which the Runner reports
 * (sidecart.py runner status: "exit=N"). Each check prints one line on the
 * screen and on the debug channel ($FBFC00 + 2 * byte), and the whole report is
 * also left in GDTEST.LOG in the same folder, written last, so it survives
 * a crash on the way out:
 *
 *   odd-read     a 1-byte read returns the file's byte, not a byte left over
 *                from an earlier read
 *   odd-length   a file of odd length read whole ends with its own last byte
 *   read-4130    Fread of 4130 bytes returns 4130 and writes no byte past them
 *   seek-end     Fseek(0, SEEK_END) returns the file's size
 *   seek-cur     Fseek(0, SEEK_CUR) returns the position
 *   seek-set     Fseek(0, SEEK_SET) returns 0, and the next read starts there
 *   seek-mid     Fseek(1000, SEEK_SET), then a read from offset 1000
 *   err-dsetpath Dsetpath of a missing folder returns EPTHNF (-34)
 *   err-fclose   Fclose of a handle that is not open returns EIHNDL (-37)
 *   dotdot-root  ".." at the drive's root stays there: the folder's own
 *                files are still found (the root of the card is not)
 *   pat-name     Fsfirst("PAT.*") finds PAT.BIN
 *   pat-drive    Fsfirst("C:*.BIN") finds the .BIN files
 *   fsnext-end   the end of a search is ENMFIL (-49)
 *   ddel-file    Ddelete of a file fails and leaves the file
 *   fdel-dir     Fdelete of a folder answers EFILNF (-33), as TOS; Ddelete
 *                removes it
 *   fdel-missing Fdelete of a missing file, and in a missing folder, answer
 *                EFILNF (-33)
 *   seek-mode    Fseek with an unknown mode answers EINVFN (-32)
 *   ren-drive    Frename to a name on another drive answers ENSAME (-48),
 *                and EFILNF (-33) when the file to rename is missing
 *   open-mode3   Fopen with mode 3 opens for writing as well, as TOS does
 *   del-open     Fdelete of a file that is open answers EACCDN (-36)
 *   path-long    a path longer than GEMDOS takes answers EPTHNF (-34),
 *                rather than acting on the name cut short
 *   fread-neg    Fread with a negative count answers the count back and
 *                reads nothing, as TOS 1.04 to 2.06: buffer and position
 *                untouched
 *   attr-zero    a file whose attributes are all clear (no archive bit) is
 *                found by Fsfirst with mask 0
 *   attr-dir     a folder is found only with FA_DIR ($10) in the mask; a
 *                mask of FA_LABEL ($08) alone finds no file or folder
 *   drive-lower  "c:\NAME" opens a file on the GEMDRIVE drive, as "C:\NAME"
 *   open-ro      a read-only file opened for writing, or Fcreate over it,
 *                answers EACCDN (-36); opened for reading it opens
 *   open-dir     Fopen of a folder's name answers EFILNF (-33)
 *   dfree        Dfree's free bytes fit in a positive 32-bit long
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL
#define PAT_SIZE 20000L
#define ODD_SIZE 4097L
#define BUF_SIZE 8192
#define GUARD 0xAA

static unsigned char buf[BUF_SIZE];
static int failures;
static char report[3072];
static int reportLen;

static unsigned char pat(long i) { return (unsigned char)(i * 7 + 3); }

static void out(const char *s) {
  const char *p;
  for (p = s; *p && reportLen < (int)sizeof(report); p++) report[reportLen++] = *p;
  for (p = s; *p; p++) (void)*(volatile char *)(DEBUG_BASE_ADDR + 2 * (unsigned char)*p);
  for (p = s; *p; p++) {
    if (*p == '\n') (void)Cconout('\r');
    (void)Cconout(*p);
  }
}

static void outnum(long n) {
  char s[12];
  int i = sizeof(s) - 1;
  int neg = n < 0;
  unsigned long u = neg ? (unsigned long)-n : (unsigned long)n;
  s[i] = '\0';
  do {
    s[--i] = (char)('0' + u % 10);
    u /= 10;
  } while (u && i > 1);
  if (neg) s[--i] = '-';
  out(&s[i]);
}

static void check(const char *name, int ok, const char *what, long got) {
  out(ok ? "PASS " : "FAIL ");
  out(name);
  if (!ok) {
    out("  ");
    out(what);
    out(" ");
    outnum(got);
    failures++;
  }
  out("\n");
}

/* A file of len bytes of the pattern, its first byte replaced by first
 * (when first >= 0), written in chunks of at most BUF_SIZE. */
static int make_file(const char *name, long len, int first) {
  long h = Fcreate(name, 0);
  long done = 0;
  if (h < 0) return 0;
  while (done < len) {
    long n = len - done > BUF_SIZE ? BUF_SIZE : len - done;
    long i;
    for (i = 0; i < n; i++) buf[i] = pat(done + i);
    if (done == 0 && first >= 0) buf[0] = (unsigned char)first;
    if (Fwrite((short)h, n, buf) != n) break;
    done += n;
  }
  Fclose((short)h);
  return done == len;
}

/* The index of the first byte of buf[from, to) that is not the pattern at
 * offset base + i, or -1. */
static long first_bad(long from, long to, long base) {
  long i;
  for (i = from; i < to; i++)
    if (buf[i] != pat(base + i)) return i;
  return -1;
}

int main(void) {
  long h, r, i;

  out("GDTEST: GEMDOS reads and seeks on GEMDRIVE\n");
  if (!make_file("A.BIN", 16, 0x76) || !make_file("B.BIN", 16, 0x1E) ||
      !make_file("PAT.BIN", PAT_SIZE, -1) || !make_file("ODD.BIN", ODD_SIZE, -1)) {
    out("FAIL cannot write the test files\n");
    return 99;
  }

  /* odd-read: B.BIN's first byte must not come back for A.BIN. */
  h = Fopen("B.BIN", 0);
  Fread((short)h, 2, buf);
  Fclose((short)h);
  h = Fopen("A.BIN", 0);
  r = Fread((short)h, 1, buf);
  Fclose((short)h);
  check("odd-read", r == 1 && buf[0] == 0x76, "byte", buf[0]);

  /* odd-length: ODD.BIN read whole. */
  h = Fopen("ODD.BIN", 0);
  r = Fread((short)h, ODD_SIZE, buf);
  Fclose((short)h);
  check("odd-length", r == ODD_SIZE && first_bad(0, ODD_SIZE, 0) < 0,
        r == ODD_SIZE ? "bad byte at" : "returned",
        r == ODD_SIZE ? first_bad(0, ODD_SIZE, 0) : r);

  /* read-4130: count and guard bytes. */
  for (i = 0; i < BUF_SIZE; i++) buf[i] = GUARD;
  h = Fopen("PAT.BIN", 0);
  r = Fread((short)h, 4130, buf);
  Fclose((short)h);
  {
    long over = 0;
    for (i = 4130; i < BUF_SIZE; i++) over += buf[i] != GUARD;
    if (r != 4130)
      check("read-4130", 0, "returned", r);
    else if (first_bad(0, 4130, 0) >= 0)
      check("read-4130", 0, "bad byte at", first_bad(0, 4130, 0));
    else
      check("read-4130", over == 0, "guard bytes overwritten", over);
  }

  /* The seeks, after a 24-byte read as an asset loader does. */
  h = Fopen("PAT.BIN", 0);
  Fread((short)h, 24, buf);
  r = Fseek(0, (short)h, 2);
  check("seek-end", r == PAT_SIZE, "returned", r);
  r = Fseek(0, (short)h, 1);
  check("seek-cur", r == PAT_SIZE, "returned", r);
  r = Fseek(0, (short)h, 0);
  if (r != 0) {
    check("seek-set", 0, "returned", r);
  } else {
    Fread((short)h, 16, buf);
    check("seek-set", first_bad(0, 16, 0) < 0, "read from offset",
          buf[0] == pat(24) ? 24 : -1);
  }
  r = Fseek(1000, (short)h, 0);
  if (r != 1000) {
    check("seek-mid", 0, "returned", r);
  } else {
    Fread((short)h, 4, buf);
    check("seek-mid", first_bad(0, 4, 1000) < 0, "bad byte at",
          first_bad(0, 4, 1000));
  }
  Fclose((short)h);

  /* Error codes that reached programs as -1. */
  r = Dsetpath("\\NOPE");
  check("err-dsetpath", r == -34, "returned", r);
  r = Fclose(70);
  check("err-fclose", r == -37, "returned", r);

  /* ".." at the root of the drive must not reach the card's root. */
  Dsetpath("\\");
  r = Dsetpath("..\\..");
  h = Fopen("PAT.BIN", 0);
  check("dotdot-root", r == 0 && h >= 0, "Fopen after Dsetpath(..)", h);
  if (h >= 0) Fclose((short)h);
  Dsetpath("\\");

  /* Searches. */
  {
    static char dta[44];
    Fsetdta(dta);
    r = Fsfirst("PAT.*", 0);
    check("pat-name", r == 0 && dta[30] == 'P', "returned", r);
    r = Fsfirst("C:*.BIN", 0);
    check("pat-drive", r == 0, "returned", r);
    r = Fsfirst("A.BIN", 0);
    if (r == 0) r = Fsnext();
    check("fsnext-end", r == -49, "returned", r);
  }

  /* Ddelete and Fdelete each only remove their own kind. */
  r = Ddelete("A.BIN");
  h = Fopen("A.BIN", 0);
  check("ddel-file", r != 0 && h >= 0, "Ddelete returned", r);
  if (h >= 0) Fclose((short)h);
  Dcreate("TDIR");
  r = Fdelete("TDIR");
  i = Ddelete("TDIR");
  check("fdel-dir", r == -33 && i == 0, "Fdelete returned", r);
  r = Fdelete("NOFILE.XYZ");
  i = Fdelete("NODIR\\X.TXT");
  check("fdel-missing", r == -33 && i == -33, "returned", r == -33 ? i : r);
  h = Fopen("PAT.BIN", 0);
  r = Fseek(0, (short)h, 7);
  check("seek-mode", r == -32, "returned", r);
  Fclose((short)h);

  /* Renames across drives, Fopen's mode, deleting an open file. */
  r = Frename(0, "A.BIN", "A:\\A2.BIN");
  i = Frename(0, "NOFILE.XYZ", "A:\\A2.BIN");
  check("ren-drive", r == -48 && i == -33, "returned", r == -48 ? i : r);
  h = Fopen("B.BIN", 3);
  r = h >= 0 ? Fwrite((short)h, 1, "Z") : h;
  if (h >= 0) Fclose((short)h);
  check("open-mode3", r == 1, "Fwrite returned", r);
  h = Fopen("B.BIN", 0);
  r = Fdelete("B.BIN");
  if (h >= 0) Fclose((short)h);
  check("del-open", r == -36, "returned", r);

  /* Fread with a negative count. */
  h = Fopen("PAT.BIN", 0);
  for (i = 0; i < 16; i++) buf[i] = GUARD;
  r = Fread((short)h, -1L, buf);
  i = Fseek(0, (short)h, 1);
  Fclose((short)h);
  check("fread-neg", r == -1 && i == 0 && buf[0] == GUARD && buf[15] == GUARD,
        "returned", r != -1 ? r : (i != 0 ? i : buf[0]));

  /* Fsfirst's attribute rule. */
  {
    static char dta2[44];
    Fsetdta(dta2);
    h = Fcreate("ATTR0.TXT", 0);
    if (h >= 0) Fclose((short)h);
    Fattrib("ATTR0.TXT", 1, 0);
    r = Fsfirst("ATTR0.TXT", 0);
    check("attr-zero", r == 0, "returned", r);
    Fdelete("ATTR0.TXT");
    Dcreate("ADIR");
    r = Fsfirst("ADIR", 0);
    i = Fsfirst("ADIR", 0x10);
    h = Fsfirst("PAT.BIN", 0x08);
    check("attr-dir", r == -33 && i == 0 && h == -33, "returned",
          r != -33 ? r : (i != 0 ? i : h));
  }

  /* A lowercase drive letter is the same drive. */
  {
    static char lower[16] = "c:\\PAT.BIN";
    lower[0] = (char)('a' + Dgetdrv());
    h = Fopen(lower, 0);
    if (h >= 0) Fclose((short)h);
    check("drive-lower", h >= 0, "returned", h);
  }

  /* A read-only file, and a folder's name, for Fopen and Fcreate. */
  Fattrib("A.BIN", 1, 0x01);
  r = Fopen("A.BIN", 1);
  if (r >= 0) Fclose((short)r);
  h = Fopen("A.BIN", 0);
  if (h >= 0) Fclose((short)h);
  i = Fcreate("A.BIN", 0);
  if (i >= 0) Fclose((short)i);
  Fattrib("A.BIN", 1, 0);
  check("open-ro", r == -36 && h >= 0 && i == -36, "returned",
        r != -36 ? r : (h < 0 ? h : i));
  r = Fopen("ADIR", 0);
  if (r >= 0) Fclose((short)r);
  Ddelete("ADIR");
  check("open-dir", r == -33, "returned", r);

  /* A path longer than the 128 bytes GEMDOS takes. */
  {
    static char longpath[200];
    for (i = 0; i < 190; i++) longpath[i] = (i % 9 == 8) ? '\\' : 'D';
    longpath[190] = '\0';
    r = Fopen(longpath, 0);
    check("path-long", r == -34, "returned", r);
  }

  /* Free space as TOS multiplies it: a positive 32-bit long. */
  {
    _DISKINFO di;
    r = Dfree(&di, 3);
    check("dfree", r == 0 && (long)(di.b_free * di.b_clsiz * di.b_secsiz) > 0,
          "b_free", (long)di.b_free);
  }

  Fdelete("A.BIN");
  Fdelete("B.BIN");
  Fdelete("PAT.BIN");
  Fdelete("ODD.BIN");
  out("GDTEST: ");
  outnum(failures);
  out(" failed\n");
  h = Fcreate("GDTEST.LOG", 0);
  if (h >= 0) {
    Fwrite((short)h, reportLen, report);
    Fclose((short)h);
  }
  return failures;
}
