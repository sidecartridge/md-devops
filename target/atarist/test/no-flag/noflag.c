/*
 * NOFLAG.TOS - leave the cartridge's page without its "cache inhibit" flag.
 *
 * Turns the data cache off, clears the flag in the MMU's table and ends, so
 * that everything DevOps sends afterwards goes out as it would on a Falcon
 * where TOS's flag is missing. A reset puts TOS's table back. Before it ends
 * it sends "ABCDEFGH" in the older form and in the even one. Nothing is
 * written to disk. Exit code: 0 done, 2 not a 68030, 3 no page descriptor,
 * 4 the flag is still there.
 *
 * CACHEON.TOS is the harder half, with the data cache left on, as TOS turns it
 * on. TOS's page is $F00000-$FFFFFF, the hardware registers too, and a Falcon
 * that caches those stops. So CACHEON splits it into the MMU's 32 KB pages and
 * clears the flag on the cartridge's only, $FA0000-$FBFFFF. The table for that
 * is in the program, which stays in memory until a reset. It then writes
 * CACHEON.TMP in 16 pieces, every second one after debug bytes whose addresses
 * a later send uses again: answered from the cache, the send is lost and goes
 * out again after its timeout. Exit code also 4, a page has the flag that
 * should not or the other way round, 5, a write failed, 6, half of the writes
 * after debug bytes were slow, and 7, TOS's MMU table is not the one this
 * splits (after NOFLAG too, until a reset), or the new one is wrong.
 */
#include <mint/osbind.h>

#define OLD 0xFBFF00UL
#define EVEN 0xFBFC00UL
#define CHIP ".chip 68030\n\t"
#define UNCHIP "\n\t.chip 68000"
#define CI 0x40UL

static void emit(unsigned c) { (void)*(volatile char *)(OLD + (c & 0xFFu)); }
static void emit_even(unsigned c) { (void)*(volatile char *)(EVEN + 2 * (c & 0xFFu)); }

static void out(const char *s) {
  const char *p;
  for (p = s; *p; p++) emit_even((unsigned char)*p);
  (void)Cconws(s);
}
static void hex(const char *name, unsigned long v) {
  char b[12];
  int i;
  for (i = 0; i < 8; i++) b[i] = "0123456789ABCDEF"[(v >> (28 - 4 * i)) & 15];
  b[8] = '\r'; b[9] = '\n'; b[10] = 0;
  out(name); out(b);
}

static unsigned long cpu, tc, *desc, dval, cacr;

/* The descriptor of the cartridge's page, found with PTEST. */
static long look(void) {
  unsigned long *jar = *(unsigned long **)0x5A0;
  register unsigned long *found __asm__("a1") = 0;
  register unsigned long at __asm__("a0") = OLD;
  /* TOS before 1.06 has no cookie jar; its pointer can hold anything. */
  if (*(unsigned short *)(*(unsigned long *)0x4F2 + 2) < 0x0106) return 2;
  for (; jar != 0 && jar[0] != 0; jar += 2) {
    if (jar[0] == 0x5F435055UL) cpu = jar[1]; /* '_CPU' */
  }
  if (cpu != 30) return 2;
  __asm__ volatile(CHIP "pmove %%tc,%0@" UNCHIP : : "a"(&tc) : "memory");
  if (!(tc & 0x80000000UL)) return 3; /* the MMU is off */
  at = OLD;
  found = 0;
  __asm__ volatile(CHIP "ptestr #5,%1@,#7,%0" UNCHIP : "+a"(found) : "a"(at) : "cc", "memory");
  desc = found;
  if (desc == 0 || ((unsigned long)desc & 3) != 0) return 3;
  dval = *desc;
  return (dval & 3) == 1 ? 0 : 3; /* 1: a page descriptor */
}

#ifdef CACHE_ON
#define TOS4_TC 0x80F04445UL   /* 32 KB pages, levels of 4, 4, 4 and 5 bits */
#define PAGES 32               /* of 32 KB in the 1 MB of TOS's descriptor */
#define FIRST ((0xFA0000UL - 0xF00000UL) >> 15)
#define LAST ((0xFBFFFFUL - 0xF00000UL) >> 15)
static unsigned long room[PAGES + 4], *pages;

/* The MMU's own answer for an address: its page's descriptor. */
static unsigned long descriptor_of(unsigned long address) {
  register unsigned long *found __asm__("a1") = 0;
  register unsigned long at __asm__("a0") = address;
  __asm__ volatile(CHIP "ptestr #5,%1@,#7,%0" UNCHIP : "+a"(found) : "a"(at) : "cc", "memory");
  return *found;
}

/* A table of pages for TOS's one descriptor; the last level's, 4 bytes each,
 * on a multiple of 16. */
static long fill_pages(void) {
  unsigned long i;
  if (tc != TOS4_TC || (dval & 0xFFFFFF00UL) != 0xF00000UL || !(dval & CI)) return 7;
  pages = (unsigned long *)(((unsigned long)room + 15) & ~15UL);
  for (i = 0; i < PAGES; i++) {
    pages[i] = dval + (i << 15);
    if (i >= FIRST && i <= LAST) pages[i] &= ~CI;
  }
  return 0;
}

/* Only the cartridge's pages are without the flag, and each is where it was. */
static long check_pages(void) {
  unsigned long i;
  for (i = 0; i < PAGES; i++) {
    unsigned long d = descriptor_of(0xF00000UL + (i << 15));
    if ((d & 0xFFFFFF00UL) != 0xF00000UL + (i << 15)) return 7;
    if (!(d & CI) != (i >= FIRST && i <= LAST)) return 4;
  }
  return 0;
}
#endif

static long clear_flag(void) {
  unsigned long v;
  int i;
  __asm__ volatile(CHIP "movec %%cacr,%0" UNCHIP : "=d"(v));
#ifdef CACHE_ON
  v = v | 0x3900UL; /* data cache on and emptied, as TOS has it */
#else
  v = (v & ~0x3100UL) | 0x0800UL; /* data cache off and emptied */
#endif
  __asm__ volatile(CHIP "movec %0,%%cacr" UNCHIP : : "d"(v));
#ifdef CACHE_ON
  *(volatile unsigned long *)desc = (unsigned long)pages | 2; /* a table of short ones */
#else
  *(volatile unsigned long *)desc = dval & ~CI;
#endif
  __asm__ volatile(CHIP "pflusha" UNCHIP : : : "memory");
  emit_even('<');
  for (i = 0; i < 8; i++) emit('A' + i);
  emit_even('|');
  for (i = 0; i < 8; i++) emit_even('A' + i);
  emit_even('>');
  return (long)*desc;
}

static long read_cacr(void) {
  __asm__ volatile(CHIP "movec %%cacr,%0" UNCHIP : "=d"(cacr));
  return 0;
}

#ifdef CACHE_ON
#define WRITES 16
#define SLOW 20 /* ticks of 200 Hz; a write that is not sent twice takes 2 */
static unsigned long ticks[WRITES];
static int bad;

/* In supervisor mode, GEMDRIVE's own: the cache keeps its entries apart from
 * those of user mode. */
static long write_pieces(void) {
  static char buf[256];
  long f = Fcreate("CACHEON.TMP", 0);
  int i, k;
  if (f < 0) return bad = 1;
  for (k = 0; k < WRITES; k++) {
    unsigned long start;
    if (k & 1) for (i = 128; i < 256; i++) emit_even(i);
    start = *(volatile unsigned long *)0x4BA;
    if (Fwrite((short)f, 256, buf) != 256) bad = 1;
    ticks[k] = *(volatile unsigned long *)0x4BA - start;
  }
  Fclose((short)f);
  Fdelete("CACHEON.TMP");
  return 0;
}

static int writes(void) {
  int k, slow = 0;
  long old = Super(0L);
  write_pieces();
  Super((void *)old);
  for (k = 0; k < WRITES; k++) {
    hex(k & 1 ? "ticks after debug bytes " : "ticks ", ticks[k]);
    /* A card is slow now and then: one or two say nothing. */
    if ((k & 1) && ticks[k] > SLOW) slow++;
  }
  return bad ? 5 : slow >= WRITES / 4 ? 6 : 0;
}
#endif

int main(void) {
  long r = Supexec(look);
  if (r != 0) {
    out(r == 2 ? "NOFLAG: not a 68030\r\n" : "NOFLAG: no page descriptor\r\n");
    return (int)r;
  }
  hex("NOFLAG: descriptor at ", (unsigned long)desc);
  hex("was ", dval);
#ifdef CACHE_ON
  r = fill_pages();
  if (r != 0) {
    out("CACHEON: not TOS 4's table\r\n");
    return (int)r;
  }
#endif
  dval = (unsigned long)Supexec(clear_flag);
  hex("now ", dval);
  Supexec(read_cacr);
  hex("CACR ", cacr);
#ifdef CACHE_ON
  r = Supexec(check_pages);
  out(r == 0 ? "CACHEON: cleared on the cartridge only, until a reset\r\n"
             : "CACHEON: wrong pages\r\n");
  if (r == 0) r = writes();
  /* The MMU uses the table: keep the program, and only that. */
  Ptermres(256 + _base->p_tlen + _base->p_dlen + _base->p_blen, (short)r);
  return 0;
#else
  if (dval & CI) return 4;
  out("NOFLAG: cleared until a reset\r\n");
  return 0;
#endif
}
