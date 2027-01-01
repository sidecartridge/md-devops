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
 *   appended   a program with 70,000 bytes after its fixup table (data a
 *              program keeps in its own file) runs: the loader has no use
 *              for them
 *   big-text   a program with 90 KB of text (more than 64 KB) and a fixup at
 *              its far end: the program checks that it was applied
 *   big-table  a program whose fixup table is 70 KB long (more than 64 KB),
 *              its last fixup past the 64 KB mark: the program checks it
 *   big-syms   a program with 70 KB of symbol table before its fixups
 *   big-bss    a program with 200 KB of BSS, over memory the programs
 *              before it left written: the program checks that the end of
 *              its BSS is clear
 *   fix-cut    a fixup table that runs to the end of the file with no end
 *              mark is refused, not followed into what lies after it in
 *              memory. TOS 4.04 and EmuTOS refuse it too (EPLFMT); TOS 1.04
 *              and 2.06 start it, and it ends with -1
 *   fix-low    a first fixup so far away that it comes round to just below
 *              the program (in its own basepage) is refused, not applied, as
 *              TOS 1.04, 2.06, 4.04 and EmuTOS refuse it (EPLFMT)
 *   too-big    a program whose BSS does not fit in memory is refused with
 *              ENSMEM (-39), not loaded over the system
 *   st-ram     a program whose flags do not ask for TT RAM is loaded in ST RAM,
 *              where the screen and the DMA can reach it (a TT, or a Falcon
 *              with an accelerator, may have both)
 *   tt-ram     a program whose flags ask for TT RAM is loaded there, when
 *              there is any: one too big for the ST RAM did not start
 *   tt-short   the same with a BSS that the TT RAM left has no room for: it is
 *              loaded in ST RAM
 *   tt-malloc  a program whose flags ask for it gets its own Mallocs from TT
 *              RAM: one in ST RAM, and one that only fell back there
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

#define DEBUG_BASE_ADDR 0xFBFC00UL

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
 * data or symbols, then `fix` (the fixup table) and `extra` bytes of $55. */
static int make_prg(const char *name, unsigned long tsize, unsigned long bsize,
                    int absflag, const unsigned char *fix, long fixlen,
                    long extra) {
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
  if (extra > 0) {
    static unsigned char pad[1000];
    for (i = 0; i < (long)sizeof(pad); i++) pad[i] = 0x55;
    for (; extra > 0; extra -= i) {
      i = extra > (long)sizeof(pad) ? (long)sizeof(pad) : extra;
      Fwrite((short)fd, i, pad);
    }
  }
  Fclose((short)fd);
  return 1;
}

/* A program of nothing but `code`. */
static int make_ending(const char *name, unsigned long flags, unsigned long bsize,
                       const unsigned char *code, unsigned long size) {
  unsigned char h[28];
  long fd;
  int i;
  for (i = 0; i < 28; i++) h[i] = 0;
  be16(h, 0x601A);
  be32(h + 2, size);
  be32(h + 10, bsize);
  be32(h + 22, flags);
  fd = Fcreate(name, 0);
  if (fd < 0) return 0;
  Fwrite((short)fd, 28, h);
  Fwrite((short)fd, size, (void *)code);
  for (i = 0; i < 4; i++) h[i] = 0; /* no fixups */
  Fwrite((short)fd, 4, h);
  Fclose((short)fd);
  return 1;
}

/* A program that ends with $42 plus the top byte of the address it runs at,
 * which is 0 in ST RAM: lea *(pc),a0; move.l a0,d0; swap d0; lsr.w #8,d0;
 * add.w #$42,d0; move.w d0,-(sp); move.w #$4C,-(sp); trap #1. */
static int make_where(const char *name, unsigned long flags, unsigned long bsize) {
  static const unsigned char code[22] = {
      0x41, 0xFA, 0xFF, 0xFE, 0x20, 0x08, 0x48, 0x40, 0xE0, 0x48, 0xD0,
      0x7C, 0x00, 0x42, 0x3F, 0x00, 0x3F, 0x3C, 0x00, 0x4C, 0x4E, 0x41};
  return make_ending(name, flags, bsize, code, sizeof(code));
}

/* The same with the address Malloc(1000) gives it, 0 in ST RAM or for none. */
static int make_mallocs(const char *name, unsigned long flags, unsigned long bsize) {
  static const unsigned char code[28] = {
      0x2F, 0x3C, 0x00, 0x00, 0x03, 0xE8, 0x3F, 0x3C, 0x00, 0x48, 0x4E, 0x41, 0x48, 0x40,
      0xE0, 0x48, 0xD0, 0x7C, 0x00, 0x42, 0x3F, 0x00, 0x3F, 0x3C, 0x00, 0x4C, 0x4E, 0x41};
  return make_ending(name, flags, bsize, code, sizeof(code));
}

/* A program that checks its own relocation and its BSS. Its text is
 *     movea.l #T,a0 / move.l (a0),d0 / sub.l #0,d0 / add.l B,d0 / Pterm(d0)
 * then zeros up to offset T, where a long holds $42; B is the last long of
 * its BSS. Four fixups: the T in the first instruction, the 0 in the third
 * (it becomes the text base), the B in the fourth, and the long at T.
 * Relocated right and with its BSS cleared, d0 is (base + $42) - base + 0,
 * and the program ends with $42; with the fixup at T missed, or something
 * left in its BSS, it ends with something else.
 * `far` is T when the table jumps there with "skip 254" bytes. With `dense`
 * fixups instead, two bytes apart over the zeros on the way, the table is
 * that many bytes long, which is how it gets longer than 64 KB. `syms` is
 * the size of the symbol table (bytes of $55) and `bss` of the BSS. */
static int make_big(const char *name, long far, long dense, long syms,
                    long bss) {
  static unsigned char blk[1000];
  unsigned char h[28], code[28];
  long fd, i, n, t, left;
  t = dense ? 30 + 2 * (dense - 1) + 4 : far;
  for (i = 0; i < 28; i++) h[i] = 0;
  be16(h, 0x601A);
  be32(h + 2, (unsigned long)t + 4);
  be32(h + 10, (unsigned long)bss);
  be32(h + 14, (unsigned long)syms);
  be16(code, 0x207C);
  be32(code + 2, (unsigned long)t);
  be16(code + 6, 0x2010);
  be16(code + 8, 0x90BC);
  be32(code + 10, 0);
  be16(code + 14, 0xD0B9);
  be32(code + 16, (unsigned long)(t + bss)); /* text is t + 4 long */
  be16(code + 20, 0x3F00);
  be32(code + 22, 0x3F3C004CUL);
  be16(code + 26, 0x4E41);
  fd = Fcreate(name, 0);
  if (fd < 0) return 0;
  Fwrite((short)fd, 28, h);
  Fwrite((short)fd, 28, code);
  for (i = 0; i < (long)sizeof(blk); i++) blk[i] = 0;
  for (left = t - 28; left > 0; left -= n) {
    n = left > (long)sizeof(blk) ? (long)sizeof(blk) : left;
    Fwrite((short)fd, n, blk);
  }
  be32(blk, 0x42);
  Fwrite((short)fd, 4, blk);
  for (i = 0; i < (long)sizeof(blk); i++) blk[i] = 0x55;
  for (left = syms; left > 0; left -= n) {
    n = left > (long)sizeof(blk) ? (long)sizeof(blk) : left;
    Fwrite((short)fd, n, blk);
  }
  /* The table: the first fixup at 2, then 8 further on at 10, then at 16. */
  be32(blk, 2);
  blk[4] = 8;
  blk[5] = 6;
  Fwrite((short)fd, 6, blk);
  if (dense) {
    blk[0] = 14; /* from 16 to 30, the first of the dense ones */
    Fwrite((short)fd, 1, blk);
    for (i = 0; i < (long)sizeof(blk); i++) blk[i] = 2;
    for (left = dense - 1; left > 0; left -= n) {
      n = left > (long)sizeof(blk) ? (long)sizeof(blk) : left;
      Fwrite((short)fd, n, blk);
    }
    blk[0] = 4; /* from the last of them to T */
    blk[1] = 0;
    Fwrite((short)fd, 2, blk);
  } else {
    for (i = 0; i < (long)sizeof(blk); i++) blk[i] = 1; /* 1: skip 254 */
    left = (t - 16) / 254;
    for (; left > 0; left -= n) {
      n = left > (long)sizeof(blk) ? (long)sizeof(blk) : left;
      Fwrite((short)fd, n, blk);
    }
    blk[0] = (unsigned char)((t - 16) % 254);
    blk[1] = 0;
    Fwrite((short)fd, 2, blk);
  }
  Fclose((short)fd);
  return 1;
}

static long run(const char *name) { return Pexec(0, name, "\0", 0); }

/* _memtop - _membot, or 0 when _membot is below the end of TOS's own RAM. */
static long membot(void) {
  long low = *(long *)0x432;
  return low < *(long *)0x4FA ? 0 : *(long *)0x436 - low;
}

int main(void) {
  static const unsigned char nofix[4] = {0, 0, 0, 0};
  /* First fixup at offset 2: the long there is $00423F3C, the operand of the
   * first instruction and the opcode of the second. */
  static const unsigned char fix2[6] = {0, 0, 0, 2, 0, 0};
  /* A table that never ends: the first fixup at 2, then one every 4 bytes. */
  /* The fixups land at 64 and up, past the table (10 to 17): over the table
   * they changed it, and at an address ending in $FC its last byte became the
   * end mark. */
  static const unsigned char fixcut[8] = {0, 0, 0, 64, 4, 4, 4, 4};
  /* A first fixup at -16: 16 bytes below the text, in the basepage. */
  static const unsigned char fixlow[5] = {0xFF, 0xFF, 0xFF, 0xF0, 0};
  long freeBefore, r;

  out("LOADTEST: how programs are loaded\n");
  freeBefore = (long)Malloc(-1);
  out("largest free block before: ");
  outnum(freeBefore);
  out("\n");
  if (!make_prg("LT1.PRG", 10, 0, 0, nofix, 4, 0) ||
      !make_prg("LT2.PRG", 10, 0, 1, fix2, 6, 0) ||
      !make_prg("LT3.PRG", 0x2000, 0, 0, nofix, 4, 0) ||
      !make_prg("LT4.PRG", 10, 0x00F00000UL, 0, nofix, 4, 0) ||
      !make_prg("LT5.PRG", 10, 0, 0, nofix, 4, 70000L) ||
      !make_prg("LT6.PRG", 10, 0, 0, fixcut, 8, 0) ||
      !make_prg("LTB.PRG", 10, 0, 0, fixlow, 5, 0) ||
      !make_big("LT7.PRG", 90000L, 0, 0, 4) ||
      !make_big("LT8.PRG", 0, 70000L, 0, 4) ||
      !make_big("LT9.PRG", 1000L, 0, 70000L, 4) ||
      !make_big("LTA.PRG", 1000L, 0, 0, 200000L) || !make_where("LTC.PRG", 0, 0) ||
      !make_where("LTD.PRG", 7, 0) || !make_where("LTE.PRG", 7, 200000L) ||
      !make_mallocs("LTF.PRG", 4, 0) || !make_mallocs("LTG.PRG", 7, 200000L)) {
    out("FAIL cannot write the test programs\n");
    return 99;
  }

  r = run("LT1.PRG");
  check("ok-exit", r == 0x42, "returned", r);
  r = run("LT2.PRG");
  check("abs-flag", r == 0x42, "returned", r);
  r = run("LT3.PRG");
  check("truncated", r < 0, "returned", r);
  r = run("LT5.PRG");
  check("appended", r == 0x42, "returned", r);
  r = run("LT7.PRG");
  check("big-text", r == 0x42, "returned", r);
  r = run("LT8.PRG");
  check("big-table", r == 0x42, "returned", r);
  r = run("LT9.PRG");
  check("big-syms", r == 0x42, "returned", r);
  r = run("LTA.PRG");
  check("big-bss", r == 0x42, "returned", r);
  r = run("LT6.PRG");
  check("fix-cut", r < 0, "returned", r);
  r = run("LTB.PRG");
  check("fix-low", r < 0, "returned", r);
  r = run("LT4.PRG");
  check("too-big", r == -39, "returned", r);
  r = run("LTC.PRG");
  check("st-ram", r == 0x42, "returned", r);
  {
    /* Mxalloc(-1, 1) is the largest block of TT RAM, from GEMDOS 0.25 on. TT
     * RAM starts at $01000000. */
    int tt = (unsigned short)Sversion() >= 0x1900 && (long)Mxalloc(-1L, 1) > 0;
    r = run("LTD.PRG");
    check("tt-ram", r == (tt ? 0x43 : 0x42), tt ? "with TT RAM returned" : "returned", r);
    {
      /* TOS gives TT RAM only while it has 128 KB of it. */
      void *rest = tt ? (void *)Mxalloc((long)Mxalloc(-1L, 1) - 150000L, 1) : 0;
      r = run("LTE.PRG");
      check("tt-short", r == 0x42, "returned", r);
      r = run("LTF.PRG");
      if (r == (tt ? 0x43 : 0x42)) r = run("LTG.PRG");
      check("tt-malloc", r == (tt ? 0x43 : 0x42), "returned", r);
      if (rest) Mfree(rest);
    }
  }
  {
    /* Every block, not only the largest: with TT RAM that one is there, and
     * the ST RAM was left for the program. */
    static void *blocks[32];
    short n = 0;
    long size;
    while (n < 32 && (size = (long)Malloc(-1)) > 0 &&
           (blocks[n] = (void *)Malloc(size)) != 0)
      n++;
    r = run("LT1.PRG");
    while (n > 0) Mfree(blocks[--n]);
    check("no-memory", r == -39, "returned", r);
  }
  r = (long)Malloc(-1);
  check("mem-kept", r == freeBefore, "largest free block now", r);
  /* On a Falcon, [G] raises _membot for TOS's memory test and has to put it
   * back, between TOS's own RAM and _memtop. */
  r = Supexec(membot);
  check("membot", r > 0, "_memtop is above it by", r);

  Fdelete("LT1.PRG");
  Fdelete("LT2.PRG");
  Fdelete("LT3.PRG");
  Fdelete("LT4.PRG");
  Fdelete("LT5.PRG");
  Fdelete("LT6.PRG");
  Fdelete("LT7.PRG");
  Fdelete("LT8.PRG");
  Fdelete("LT9.PRG");
  Fdelete("LTA.PRG");
  Fdelete("LTB.PRG");
  Fdelete("LTC.PRG");
  Fdelete("LTD.PRG");
  Fdelete("LTE.PRG");
  Fdelete("LTF.PRG");
  Fdelete("LTG.PRG");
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
