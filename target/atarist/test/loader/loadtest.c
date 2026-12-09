/*
 * LOADTEST.TOS — how a program is loaded when its file or the memory is not
 * what the loader expects. It writes small programs to the current folder,
 * starts each with Pexec(0) and checks the answer, then deletes them:
 *
 *   ok-exit    a plain program runs and ends with exit code $42
 *   abs-flag   a program marked absolute (ph_absflag) is not relocated: its
 *              fixup table points into its own code, which would change
 *   truncated  a file shorter than its header says is refused (any GEMDOS
 *              error), not run
 *   too-big    a program whose BSS does not fit in memory is refused with
 *              ENSMEM (-39), not loaded over the system
 *   no-memory  with all free memory taken, Pexec answers ENSMEM (-39)
 *   mem-kept   after all that, the largest free block is what it was
 *
 * Each check prints one line, with the raw value it got, on the screen and on
 * the debug channel, and the report is left in LOADTEST.LOG; the last line is
 * "All tests completed.". Exit code: the number of failed checks.
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFF00UL

static int failures;
static char report[2048];
static int reportLen;

static void out(const char *s) {
  const char *p;
  for (p = s; *p && reportLen < (int)sizeof(report); p++) report[reportLen++] = *p;
  for (p = s; *p; p++) (void)*(volatile char *)(DEBUG_BASE_ADDR + (unsigned char)*p);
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

/* One line per check, with the value it got whatever the verdict, so a run
 * against another loader (TOS's own) gives its numbers too. */
static void check(const char *name, int ok, const char *what, long got) {
  out(ok ? "PASS " : "FAIL ");
  out(name);
  out("  ");
  out(what);
  out(" ");
  outnum(got);
  if (!ok) failures++;
  out("\n");
}

static void be16(unsigned char *p, unsigned long v) {
  p[0] = (unsigned char)(v >> 8);
  p[1] = (unsigned char)v;
}

static void be32(unsigned char *p, unsigned long v) {
  be16(p, v >> 16);
  be16(p + 2, v);
}

/* move.w #$42,-(sp); move.w #$4C,-(sp); trap #1: Pterm($42). */
static const unsigned char pterm42[10] = {0x3F, 0x3C, 0x00, 0x42, 0x3F,
                                          0x3C, 0x00, 0x4C, 0x4E, 0x41};

/* A program file: the header, `text` (tsize in the header may say more), no
 * data or symbols, then `fix` (the fixup table). */
static int make_prg(const char *name, unsigned long tsize, unsigned long bsize,
                    int absflag, const unsigned char *fix, long fixlen) {
  unsigned char h[28];
  long fd, i;
  for (i = 0; i < 28; i++) h[i] = 0;
  be16(h, 0x601A);
  be32(h + 2, tsize);
  be32(h + 10, bsize);
  be16(h + 26, (unsigned long)absflag);
  fd = Fcreate(name, 0);
  if (fd < 0) return 0;
  Fwrite((short)fd, 28, h);
  Fwrite((short)fd, sizeof(pterm42), (void *)pterm42);
  if (fixlen > 0) Fwrite((short)fd, fixlen, (void *)fix);
  Fclose((short)fd);
  return 1;
}

static long run(const char *name) { return Pexec(0, name, "\0", 0); }

int main(void) {
  static const unsigned char nofix[4] = {0, 0, 0, 0};
  /* First fixup at offset 2: the long there is $00423F3C, the operand of the
   * first instruction and the opcode of the second. */
  static const unsigned char fix2[6] = {0, 0, 0, 2, 0, 0};
  long freeBefore, r;

  out("LOADTEST: how programs are loaded\n");
  freeBefore = (long)Malloc(-1);
  out("largest free block before: ");
  outnum(freeBefore);
  out("\n");
  if (!make_prg("LT1.PRG", 10, 0, 0, nofix, 4) ||
      !make_prg("LT2.PRG", 10, 0, 1, fix2, 6) ||
      !make_prg("LT3.PRG", 0x2000, 0, 0, nofix, 4) ||
      !make_prg("LT4.PRG", 10, 0x00F00000UL, 0, nofix, 4)) {
    out("FAIL cannot write the test programs\n");
    return 99;
  }

  r = run("LT1.PRG");
  check("ok-exit", r == 0x42, "returned", r);
  r = run("LT2.PRG");
  check("abs-flag", r == 0x42, "returned", r);
  r = run("LT3.PRG");
  check("truncated", r < 0, "returned", r);
  r = run("LT4.PRG");
  check("too-big", r == -39, "returned", r);
  {
    long all = (long)Malloc(-1);
    void *block = (void *)Malloc(all);
    r = run("LT1.PRG");
    if (block != 0) Mfree(block);
    check("no-memory", r == -39, "returned", r);
  }
  r = (long)Malloc(-1);
  check("mem-kept", r == freeBefore, "largest free block now", r);

  Fdelete("LT1.PRG");
  Fdelete("LT2.PRG");
  Fdelete("LT3.PRG");
  Fdelete("LT4.PRG");
  out("LOADTEST: ");
  outnum(failures);
  out(" failed\n");
  out("All tests completed.\n");
  r = Fcreate("LOADTEST.LOG", 0);
  if (r >= 0) {
    Fwrite((short)r, reportLen, report);
    Fclose((short)r);
  }
  return failures;
}
