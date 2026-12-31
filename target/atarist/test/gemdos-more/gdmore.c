/* SPDX-License-Identifier: GPL-3.0-only
 *
 * GDMORE.TOS: Dgetpath, Fdatime, and what a program leaves open when it
 * ends, on the GEMDRIVE drive.
 *
 * Run it from the GEMDRIVE folder through the Runner, as GDTEST.TOS. It
 * writes its own files and folders in the current folder, deletes them, and
 * exits with the number of failed checks. Each check prints one line on the
 * screen and on the debug channel ($FBFC00 + 2 * byte), and the report is left in
 * GDMORE.LOG:
 *
 *   getpath-abs    Dgetpath after Dsetpath("\GMDIR") answers "\GMDIR"
 *   getpath-rel    after Dsetpath("SUB") from there, "\GMDIR\SUB"
 *   getpath-drive  Dgetpath with the drive's own number (not 0) answers the same
 *   datime-set     Fdatime sets a file's date and time through its handle, and
 *                  reads them back
 *   datime-handle  ... on that handle's file only: another file open at the
 *                  same time keeps its own date
 *   datime-closed  the date set is the file's after it is closed (Fsfirst)
 *   pterm-files    a program that ends with six files open gets them closed:
 *                  all eight of GEMDRIVE's handles can be opened afterwards
 *   pterm-delete   ... and those files can be deleted (not "in use")
 *   pterm-search   a search it left half way is released too: the folder it
 *                  searched can be removed
 *
 * The child for the pterm checks is this program again, started with the
 * argument "child": it opens six files and a search in GMSRCH and ends
 * without closing any of them. Fdatime's checks need a card that keeps file
 * dates (the device; EmuMD's card is a folder and keeps none), and
 * pterm-search one with FatFs's lock table (the device).
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>
#include <mint/ostruct.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL
#define HANDLES 8   /* GEMDRIVE's open files at once */
#define LEFT_OPEN 6

static int failures;
static char report[2048];
static int reportLen;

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

static void checkpath(const char *name, const char *want, const char *got) {
  int i = 0;
  while (want[i] && want[i] == got[i]) i++;
  out(want[i] == got[i] ? "PASS " : "FAIL ");
  out(name);
  if (want[i] != got[i]) {
    out("  got \"");
    out(got);
    out("\", expected \"");
    out(want);
    out("\"");
    failures++;
  }
  out("\n");
}

static char name_of(int i) { return (char)('0' + i); }

static void make(const char *path) {
  long h = Fcreate(path, 0);
  if (h >= 0) {
    Fwrite((short)h, 4, "data");
    Fclose((short)h);
  }
}

/* The child: six files and a search left open, then the end. */
static int child(void) {
  static _DTA dta;
  char path[] = "GMLEFT0.BIN";
  int i;
  for (i = 0; i < LEFT_OPEN; i++) {
    path[6] = name_of(i);
    (void)Fopen(path, 0);
  }
  Fsetdta(&dta);
  (void)Fsfirst("GMSRCH\\*.*", 0);
  return 0;
}

int main(int argc, char **argv) {
  static char path[128];
  static _DTA dta;
  _DOSTIME set, got;
  long r, a, b, h[HANDLES];
  int i, opened;
  char name[] = "GMLEFT0.BIN";

  if (argc > 1 && argv[1][0] == 'c') return child();

  out("GDMORE: Dgetpath, Fdatime, Pterm\n");

  /* Dgetpath */
  Dcreate("GMDIR");
  Dcreate("GMDIR\\SUB");
  r = Dsetpath("\\GMDIR");
  path[0] = '\0';
  Dgetpath(path, 0);
  checkpath("getpath-abs", "\\GMDIR", path);
  r = Dsetpath("SUB");
  path[0] = '\0';
  Dgetpath(path, 0);
  checkpath("getpath-rel", "\\GMDIR\\SUB", path);
  path[0] = '\0';
  Dgetpath(path, Dgetdrv() + 1);
  checkpath("getpath-drive", "\\GMDIR\\SUB", path);
  Dsetpath("\\");
  Ddelete("GMDIR\\SUB");
  Ddelete("GMDIR");

  /* Fdatime: 13:45:30 on 1999-12-31 on B, through B's handle, with A open. */
  make("GMA.BIN");
  make("GMB.BIN");
  a = Fopen("GMA.BIN", 0);
  b = Fopen("GMB.BIN", 2);
  set.time = (unsigned short)((13 << 11) | (45 << 5) | 15);
  set.date = (unsigned short)(((1999 - 1980) << 9) | (12 << 5) | 31);
  r = Fdatime(&set, (short)b, 1);
  got.time = got.date = 0;
  Fdatime(&got, (short)b, 0);
  check("datime-set", r == 0 && got.time == set.time && got.date == set.date,
        "set answered", r != 0 ? r : (long)got.date);
  got.time = got.date = 0;
  Fdatime(&got, (short)a, 0);
  check("datime-handle", got.date != set.date || got.time != set.time,
        "the other file's date", (long)got.date);
  Fclose((short)a);
  Fclose((short)b);
  Fsetdta(&dta);
  r = Fsfirst("GMB.BIN", 0);
  check("datime-closed", r == 0 && dta.dta_date == set.date && dta.dta_time == set.time,
        "Fsfirst's date", r != 0 ? r : (long)dta.dta_date);
  Fdelete("GMA.BIN");
  Fdelete("GMB.BIN");

  /* Pterm: what the child leaves open is closed when it ends. */
  for (i = 0; i < LEFT_OPEN; i++) {
    name[6] = name_of(i);
    make(name);
  }
  Dcreate("GMSRCH");
  make("GMSRCH\\IN.TXT");
  r = Pexec(0, "GDMORE.TOS", "\005child", 0);
  out("child ended with ");
  outnum(r);
  out("\n");
  opened = 0;
  for (i = 0; i < HANDLES; i++) {
    h[i] = Fopen("GMSRCH\\IN.TXT", 0);
    if (h[i] >= 0) opened++;
  }
  for (i = 0; i < HANDLES; i++) {
    if (h[i] >= 0) Fclose((short)h[i]);
  }
  check("pterm-files", opened == HANDLES, "handles opened", opened);
  a = 0;
  for (i = 0; i < LEFT_OPEN; i++) {
    name[6] = name_of(i);
    r = Fdelete(name);
    if (r != 0) a = r;
  }
  check("pterm-delete", a == 0, "a delete answered", a);
  Fdelete("GMSRCH\\IN.TXT");
  r = Ddelete("GMSRCH");
  check("pterm-search", r == 0, "Ddelete answered", r);

  out("GDMORE: ");
  outnum(failures);
  out(" failed\n");
  r = Fcreate("GDMORE.LOG", 0);
  if (r >= 0) {
    Fwrite((short)r, reportLen, report);
    Fclose((short)r);
  }
  return failures;
}
