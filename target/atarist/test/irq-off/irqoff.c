/*
 * IRQOFF.TOS — keeps interrupts off for a while (about 20 s of 8 MHz 68000
 * time, less in a fast-forwarded emulator), then ends with exit code 0.
 *
 * While it runs, the Runner's interrupt hook cannot answer, so a
 * `runner adv meminfo` sent meanwhile times out (504): a deterministic way
 * to check what a timed-out meminfo leaves behind.
 *
 *   sidecart runner run IRQOFF.TOS; sidecart runner adv meminfo
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

static long spin(void) {
  /* 250 x 65536 dbf iterations at about 10 cycles each. */
  __asm__ volatile(
      "move.w  %%sr, -(%%sp)\n\t"
      "or.w    #0x0700, %%sr\n\t"
      "move.w  #249, %%d1\n"
      "1:\n\t"
      "move.w  #0xFFFF, %%d0\n"
      "2:\n\t"
      "dbf     %%d0, 2b\n\t"
      "dbf     %%d1, 1b\n\t"
      "move.w  (%%sp)+, %%sr\n\t"
      :
      :
      : "d0", "d1", "cc");
  return 0;
}

int main(void) {
  (void)Cconws("IRQOFF: interrupts off for a while\r\n");
  Supexec(spin);
  (void)Cconws("IRQOFF: done\r\n");
  return 0;
}
