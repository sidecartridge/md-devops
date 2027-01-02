/*
 * SCRMODE.TOS: a Falcon's TOS gives each screen mode a screen of its own size
 * and needs the memory under the present one for it. With DevOps's 16 KB right
 * there it refused every change; with v1.2.1 a larger screen erased them.
 *
 * It asks TOS for modes of every size, up to the largest the monitor has, and
 * after each one writes a file and reads it back, through GEMDRIVE. The mode
 * at the start is put back. Exit code: the modes that failed; 50 when TOS
 * refused every change and GEMDRIVE worked, as with [R] at 2; 99 when the
 * machine is not a Falcon.
 */
#include <mint/osbind.h>

#define FALCON_MODE 3 /* Setscreen's rez, for a mode as its fourth argument */
#define SET_SCREEN(mode) trap_14_wllww(5, 0L, 0L, FALCON_MODE, (short)(mode))
#define VSETMODE(mode) (short)trap_14_ww(88, (short)(mode))
#define MONITOR() (short)trap_14_w(89)
#define VGA 2
#define PAL 0x20

static void out(const char *s) {
  for (; *s; s++) {
    (void)*(volatile char *)(0xFBFC00UL + 2 * (unsigned char)*s);
    if (*s == '\n') (void)Cconout('\r');
    (void)Cconout(*s);
  }
}

static void hex(const char *name, unsigned long v) {
  char b[10];
  int i;
  for (i = 8; i > 0; i--, v >>= 4) b[i] = "0123456789ABCDEF"[v & 15];
  b[0] = '$';
  b[9] = 0;
  out(name);
  out(b);
}

static long machine(void) {
  long *jar = *(long **)0x5A0;
  /* TOS before 1.06 has no cookie jar; its pointer can hold anything. */
  if (*(unsigned short *)(*(unsigned long *)0x4F2 + 2) < 0x0106) return 0;
  for (; jar && jar[0]; jar += 2)
    if (jar[0] == 0x5F4D4348L) return jar[1]; /* _MCH */
  return 0;
}

static int file_ok(void) {
  static char wrote[512], read[512];
  long f;
  int i;
  for (i = 0; i < 512; i++) {
    wrote[i] = (char)(i * 7);
    read[i] = 0;
  }
  if ((f = Fcreate("SCRMODE.TMP", 0)) < 0) return 0;
  Fwrite((short)f, 512, wrote);
  Fclose((short)f);
  if ((f = Fopen("SCRMODE.TMP", 0)) < 0) return 0;
  Fread((short)f, 512, read);
  Fclose((short)f);
  Fdelete("SCRMODE.TMP");
  for (i = 0; i < 512; i++)
    if (read[i] != wrote[i]) return 0;
  return 1;
}

int main(void) {
  /* From 320 x 200 in 16 colours to 768 x 480 in true colour (737,280 bytes). On
   * a VGA monitor, 320 and 640 across by 240 and 480, in every depth it has: up
   * to 256 colours in 640, true colour in 320. */
  static const short rgb[] = {0x22, 0x2A, 0x12A, 0x12B, 0x12C, 0x16C};
  static const short vga[] = {0x111, 0x112, 0x113, 0x114, 0x11, 0x12, 0x13, 0x14,
                              0x118, 0x119, 0x11A, 0x11B, 0x18, 0x19, 0x1A, 0x1B};
  const int on_vga = MONITOR() == VGA;
  const short *modes = on_vga ? vga : rgb;
  const int count = on_vga ? 16 : 6;
  short start;
  int i, failures = 0, changes = 0, refused = 0, files = 0;
  if ((Supexec(machine) >> 16) != 3) {
    out("SCRMODE: not a Falcon\n");
    return 99;
  }
  start = VSETMODE(-1);
#ifdef LEAVE
  {
    /* A program that ends in another mode: DEVOPS.ACC puts the desktop's back.
     * When TOS refuses the mode, as with [R] at 2, on a screen of its own,
     * which goes back to TOS when the program ends. */
    const short mode = (start & ~PAL) == 0x0A ? 0x02 : 0x2A;
    long own = 0;
    SET_SCREEN(mode);
    Vsync();
    if (VSETMODE(-1) == start && (own = Malloc(65536L)) > 0) {
      VSETMODE(mode);
      Setscreen(own, own, -1);
      Vsync();
    }
    hex("LEAVEMOD: was ", (unsigned short)start);
    hex(", now ", (unsigned short)VSETMODE(-1));
    hex(own ? ", own screen at " : ", screen at ", (unsigned long)Physbase());
    out("\n");
    return VSETMODE(-1) == start ? 1 : 0;
  }
#endif
  for (i = 0; i < count; i++) {
    int set, file;
    SET_SCREEN(modes[i]);
    Vsync();
    set = ((VSETMODE(-1) ^ modes[i]) & ~PAL) == 0; /* a 60 Hz one clears it */
    file = file_ok();
    if (!set || !file) failures++;
    changes += ((start ^ modes[i]) & ~PAL) != 0;
    refused += !set;
    files += file;
    hex(set && file ? "PASS mode " : "FAIL mode ", (unsigned short)modes[i]);
    hex(set ? " screen at " : " refused, screen at ", (unsigned long)Physbase());
    out(file ? "\n" : " and GEMDRIVE fails\n");
  }
  SET_SCREEN(start);
  Vsync();
  hex("SCRMODE: failed ", failures);
  out("\n");
  return refused && refused == changes && files == count ? 50 : failures;
}
