/*
 * MSTESPD.TOS — a Mega STE's CPU speed and cache, read or set.
 *
 *   MSTESPD.TOS      prints them
 *   MSTESPD.TOS 8    8 MHz, cache off: the bus timing of an STE
 *   MSTESPD.TOS 16   16 MHz, cache on
 *   MSTESPD.TOS 16 IOSTRESS.TOS
 *                    the same, then runs that program and ends with its exit
 *                    code
 *
 * The register is $FFFF8E21 (bit 0 the cache, bit 1 16 MHz), on a Mega STE
 * only: anywhere else it is a bus error, so the program checks the _MCH
 * cookie first and ends with exit code 2 on another machine. Otherwise it
 * prints the register before and after on the screen and on the debug
 * channel, and ends with exit code 0 (1 for an argument it does not know).
 * A reset puts TOS's own setting back. Under [U] the Runner turns the cache
 * off again when a program ends (the speed stays), so the next one starts
 * without it: name a program here to run it with the cache on.
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL
#define SPEED_CACHE 0xFFFF8E21UL
#define MCH_MEGASTE 0x00010010UL

static void out(const char *s) {
  const char *p;
  for (p = s; *p; p++) (void)*(volatile char *)(DEBUG_BASE_ADDR + 2 * (unsigned char)*p);
  for (p = s; *p; p++) {
    if (*p == '\n') (void)Cconout('\r');
    (void)Cconout(*p);
  }
}

static void describe(unsigned value) {
  out((value & 2) ? "16 MHz" : "8 MHz");
  out((value & 1) ? ", cache on" : ", cache off");
}

static unsigned long mch;
static int wanted = -1;  /* -1: only read; else the value to write */

static long cookie(void) {
  unsigned long *jar = *(unsigned long **)0x5A0;
  mch = 0;
  /* TOS before 1.06 has no cookie jar; its pointer can hold anything. */
  if (*(unsigned short *)(*(unsigned long *)0x4F2 + 2) < 0x0106) return 0;
  for (; jar != 0 && jar[0] != 0; jar += 2) {
    if (jar[0] == 0x5F4D4348UL) mch = jar[1]; /* '_MCH' */
  }
  return 0;
}

static long speed(void) {
  volatile unsigned char *reg = (volatile unsigned char *)SPEED_CACHE;
  unsigned before = *reg;
  if (wanted >= 0) *reg = (unsigned char)((before & ~3u) | (unsigned)wanted);
  return (long)((before << 8) | *reg);
}

int main(int argc, char **argv) {
  long both;
  if (argc > 1) {
    if (argv[1][0] == '8' && argv[1][1] == 0) {
      wanted = 0;
    } else if (argv[1][0] == '1' && argv[1][1] == '6' && argv[1][2] == 0) {
      wanted = 3;
    } else {
      out("MSTESPD: give 8 or 16, or nothing to read\n");
      return 1;
    }
  }
  Supexec(cookie);
  if (mch != MCH_MEGASTE) {
    out("MSTESPD: not a Mega STE, nothing done\n");
    return 2;
  }
  both = Supexec(speed);
  out("MSTESPD: was ");
  describe((unsigned)(both >> 8) & 0xFF);
  out(", now ");
  describe((unsigned)both & 0xFF);
  out("\n");
  if (argc > 2) return (int)Pexec(0, argv[2], "", 0L);
  return 0;
}
