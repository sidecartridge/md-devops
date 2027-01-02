/*
 * DBGBYTES.TOS — does every value arrive on the debug channel as it was sent?
 *
 * Sends four series of bytes, in both forms ($FBFC00 + 2 * c, and the older
 * $FBFF00 + c), and leaves the judging to judge.py, which reads
 * the captured stream (the ST cannot see what arrived):
 *
 *   U  0 to 255 upwards     D  255 to 0 downwards
 *   O  the odd values       R  'A' sixteen times
 *
 * Capitals for the older form, small letters for the even one.
 *
 * On a Mega STE it does so at 8 MHz, at 16 MHz with the cache off, and at
 * 16 MHz with the cache on, and puts the caller's setting back. The cache is
 * emptied before each series, so a value that never arrives was answered by a
 * copy made within its own series. The [name] marks around a series are sent
 * with the cache off. On any other machine, once, as the machine is (setting
 * "x"): the register $FFFF8E21 is a bus error there.
 *
 * Then it writes a file whose words all read like debug bytes when GEMDRIVE
 * sends them ($7C00 to $7FFF), and reads it back: between the marks [Ff<] and
 * [Ff>] nothing may arrive. It has to run from the GEMDRIVE drive for that.
 *
 * Interrupts are off during a series (under 2 ms), so that the Runner's hook does
 * not switch the cache in the middle of one. Exit code: 0, or 1
 * when the file did not come back as it was written.
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFF00UL
#define DEBUG_EVEN_ADDR 0xFBFC00UL
#define SPEED_CACHE ((volatile unsigned char *)0xFFFF8E21UL)
#define MCH_MEGASTE 0x00010010UL

static void emit_even(unsigned c) {
  (void)*(volatile char *)(DEBUG_EVEN_ADDR + 2 * (c & 0xFFu));
}

static void emit(unsigned c) {
  (void)*(volatile char *)(DEBUG_BASE_ADDR + (c & 0xFFu));
}

static void mark(char setting, char series, char edge) {
  emit('[');
  emit((unsigned char)setting);
  emit((unsigned char)series);
  emit((unsigned char)edge);
  emit(']');
}

static void send(char series) {
  int i;
  switch (series) {
    case 'U': for (i = 0; i < 256; i++) emit(i); break;
    case 'D': for (i = 255; i >= 0; i--) emit(i); break;
    case 'O': for (i = 1; i < 256; i += 2) emit(i); break;
    case 'R': for (i = 0; i < 16; i++) emit('A'); break;
    case 'u': for (i = 0; i < 256; i++) emit_even(i); break;
    case 'd': for (i = 255; i >= 0; i--) emit_even(i); break;
    case 'o': for (i = 1; i < 256; i += 2) emit_even(i); break;
    default:  for (i = 0; i < 16; i++) emit_even('A'); break;
  }
}

static int is_mega_ste(void) {
  unsigned long *jar = *(unsigned long **)0x5A0;
  /* TOS before 1.06 has no cookie jar; its pointer can hold anything. */
  if (*(unsigned short *)(*(unsigned long *)0x4F2 + 2) < 0x0106) return 0;
  for (; jar != 0 && jar[0] != 0; jar += 2) {
    if (jar[0] == 0x5F4D4348UL) return jar[1] == MCH_MEGASTE; /* '_MCH' */
  }
  return 0;
}

/* setting: '0' 8 MHz, '2' 16 MHz, '3' 16 MHz and the cache, 'x' untouched. */
static void run(char setting) {
  static const char series[] = "UDORudor";
  const char *s;
  for (s = series; *s; s++) {
    unsigned short sr;
    unsigned char base = 0;
    __asm__ volatile("move.w %%sr,%0\n\tori.w #0x0700,%%sr" : "=d"(sr) : : "cc");
    if (setting != 'x') {
      base = (unsigned char)(*SPEED_CACHE & ~3u);
      *SPEED_CACHE = (unsigned char)(base | ((setting - '0') & 2)); /* empties it */
    }
    mark(setting, *s, '<');
    if (setting == '3') *SPEED_CACHE = (unsigned char)(base | 3);
    send(*s);
    if (setting == '3') *SPEED_CACHE = (unsigned char)(base | 2);
    mark(setting, *s, '>');
    __asm__ volatile("move.w %0,%%sr" : : "d"(sr) : "cc");
  }
}

static long all(void) {
  unsigned char before;
  if (!is_mega_ste()) {
    run('x');
    return 0;
  }
  before = *SPEED_CACHE;
  run('0');
  run('2');
  run('3');
  *SPEED_CACHE = before;
  return 1;
}

/* In the even form: the caller may have left the cache on. */
static void mark_file(const char *s) {
  while (*s) emit_even((unsigned char)*s++);
}

/* $7C00 to $7FFF, 32 times: 64 KB. */
static unsigned short words[1024];
static int file_differs(void) {
  int i, block, bad = 0;
  long fd = Fcreate("DBGBYTES.TMP", 0);
  if (fd < 0) return 1;
  for (i = 0; i < 1024; i++) words[i] = (unsigned short)(0x7C00 + i);
  for (block = 0; block < 32; block++) {
    if (Fwrite((short)fd, sizeof(words), words) != (long)sizeof(words)) bad = 1;
  }
  Fclose((short)fd);
  fd = Fopen("DBGBYTES.TMP", 0);
  if (fd < 0) return 1;
  for (block = 0; block < 32; block++) {
    for (i = 0; i < 1024; i++) words[i] = 0;
    if (Fread((short)fd, sizeof(words), words) != (long)sizeof(words)) bad = 1;
    for (i = 0; i < 1024; i++) {
      if (words[i] != (unsigned short)(0x7C00 + i)) bad = 1;
    }
  }
  Fclose((short)fd);
  Fdelete("DBGBYTES.TMP");
  return bad;
}

int main(void) {
  int bad;
  long mega = Supexec(all);
  mark_file("[Ff<]");
  bad = file_differs();
  mark_file("[Ff>]");
  (void)Cconws(mega ? "DBGBYTES: sent at 8 MHz, 16 MHz, 16 MHz + cache\r\n"
                    : "DBGBYTES: sent, not a Mega STE\r\n");
  (void)Cconws(bad ? "DBGBYTES: the file came back changed\r\n"
                   : "DBGBYTES: the file came back as written\r\n");
  return bad;
}
