/*
 * CONTERM.TOS — is conterm ($484) as TOS leaves it once the cartridge's
 * setup screen has gone?
 *
 * The setup screen sets bit 3 of conterm so its Bconin returns the shift
 * keys' state with every key. Left set, Bconin and GEMDOS's character input
 * put that state in bits 24-31 of every key, and a program comparing the
 * whole value missed Return with Caps Lock on. TOS keeps bit 3 clear; the
 * cartridge puts conterm back on the way out of the menu ([G] and [U]).
 *
 * It prints conterm and the shift keys' state on the screen and on the debug
 * channel, and ends with exit code 0 when bit 3 is clear, 1 when it is set.
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL
#define CONTERM 0x484

static void out(const char *s) {
  const char *p;
  for (p = s; *p; p++) (void)*(volatile char *)(DEBUG_BASE_ADDR + 2 * (unsigned char)*p);
  for (p = s; *p; p++) {
    if (*p == '\n') (void)Cconout('\r');
    (void)Cconout(*p);
  }
}

static void outhex(unsigned value) {
  static const char digits[] = "0123456789ABCDEF";
  char s[4] = {'$', digits[(value >> 4) & 15], digits[value & 15], '\0'};
  out(s);
}

static long read_conterm(void) { return *(volatile unsigned char *)CONTERM; }

int main(void) {
  unsigned conterm = (unsigned)Supexec(read_conterm);
  unsigned shift = (unsigned)Kbshift(-1);
  out("CONTERM: conterm ");
  outhex(conterm);
  out(", shift keys ");
  outhex(shift);
  if (conterm & 8) {
    out(" FAIL bit 3 set: every key carries the shift state\n");
    return 1;
  }
  out(" ok, bit 3 clear\n");
  return 0;
}
