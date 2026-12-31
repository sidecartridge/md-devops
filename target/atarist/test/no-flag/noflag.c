/*
 * NOFLAG.TOS - leave the cartridge's page without its "cache inhibit" flag.
 *
 * Turns the data cache off, clears the flag in the MMU's table and ends, so
 * that everything DevOps sends afterwards goes out as it would on a Falcon
 * where TOS's flag is missing. A reset puts TOS's table back. Before it ends
 * it sends "ABCDEFGH" in the older form and in the even one. Nothing is
 * written to disk. Exit code: 0 done, 2 not a 68030, 3 no page descriptor,
 * 4 the flag is still there.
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

static unsigned long cpu, tc, *desc, dval;

/* The descriptor of the cartridge's page, found with PTEST. */
static long look(void) {
  unsigned long *jar = *(unsigned long **)0x5A0;
  register unsigned long *found __asm__("a1") = 0;
  register unsigned long at __asm__("a0") = OLD;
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

static long clear_flag(void) {
  unsigned long v;
  int i;
  __asm__ volatile(CHIP "movec %%cacr,%0" UNCHIP : "=d"(v));
  v = (v & ~0x3100UL) | 0x0800UL; /* data cache off and emptied */
  __asm__ volatile(CHIP "movec %0,%%cacr" UNCHIP : : "d"(v));
  *(volatile unsigned long *)desc = dval & ~CI;
  __asm__ volatile(CHIP "pflusha" UNCHIP : : : "memory");
  emit_even('<');
  for (i = 0; i < 8; i++) emit('A' + i);
  emit_even('|');
  for (i = 0; i < 8; i++) emit_even('A' + i);
  emit_even('>');
  return (long)*desc;
}

int main(void) {
  long r = Supexec(look);
  if (r != 0) {
    out(r == 2 ? "NOFLAG: not a 68030\r\n" : "NOFLAG: no page descriptor\r\n");
    return (int)r;
  }
  hex("NOFLAG: descriptor at ", (unsigned long)desc);
  hex("was ", dval);
  dval = (unsigned long)Supexec(clear_flag);
  hex("now ", dval);
  if (dval & CI) return 4;
  out("NOFLAG: cleared until a reset\r\n");
  return 0;
}
