/*
 * IOSTRESS.TOS — writes a file through GEMDRIVE, reads it back and compares,
 * over and over, so that something else can be done to the cartridge
 * meanwhile: Runner commands served from its interrupt hook
 * (`sidecart runner adv meminfo` in a loop), which send their own commands
 * while GEMDRIVE's are in flight.
 *
 *   tools/dev/emu_check.py --run IOSTRESS.TOS --during "runner adv meminfo"
 *
 * Each pass writes FILE_SIZE bytes in CHUNK-byte writes, each byte a function
 * of its offset and of the pass, closes the file, reads it back the same way
 * and compares. A pass is bad when a write or a read is short, or a byte is
 * not the one written. Exit code: the number of bad passes (0 = all good),
 * 99 if the file could not be made at all. One line per pass goes to the
 * screen and to the debug channel; nothing more is written to the card, so
 * the report does not depend on the path under test.
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL
#define FILE_SIZE 98304L /* 96 KB */
#define CHUNK 8192L
#define PASSES 10

static unsigned char buf[CHUNK];

static unsigned char pat(long i, int pass) {
  return (unsigned char)(i * 7 + (i >> 8) * 13 + pass * 31 + 3);
}

static void out(const char *s) {
  const char *p;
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

/* 0 when the pass is good; otherwise what went wrong, and where in *at. */
static const char *one_pass(int pass, long *at) {
  long h, done, n, r, i;

  h = Fcreate("IOSTRESS.BIN", 0);
  if (h < 0) {
    *at = h;
    return "Fcreate";
  }
  for (done = 0; done < FILE_SIZE; done += n) {
    n = FILE_SIZE - done > CHUNK ? CHUNK : FILE_SIZE - done;
    for (i = 0; i < n; i++) buf[i] = pat(done + i, pass);
    r = Fwrite((short)h, n, buf);
    if (r != n) {
      Fclose((short)h);
      *at = done;
      return "short write at";
    }
  }
  r = Fclose((short)h);
  if (r < 0) {
    *at = r;
    return "Fclose";
  }

  h = Fopen("IOSTRESS.BIN", 0);
  if (h < 0) {
    *at = h;
    return "Fopen";
  }
  for (done = 0; done < FILE_SIZE; done += n) {
    n = FILE_SIZE - done > CHUNK ? CHUNK : FILE_SIZE - done;
    r = Fread((short)h, n, buf);
    if (r != n) {
      Fclose((short)h);
      *at = done + (r > 0 ? r : 0);
      return "short read at";
    }
    for (i = 0; i < n; i++) {
      if (buf[i] != pat(done + i, pass)) {
        Fclose((short)h);
        *at = done + i;
        return "wrong byte at";
      }
    }
  }
  /* One more byte would mean the file is longer than what was written. */
  r = Fread((short)h, 1, buf);
  Fclose((short)h);
  if (r != 0) {
    *at = r;
    return "bytes after the end";
  }
  return 0;
}

int main(void) {
  int pass, bad = 0;

  out("IOSTRESS: write, read back, compare\n");
  for (pass = 0; pass < PASSES; pass++) {
    long at = 0;
    const char *what = one_pass(pass, &at);
    out(what ? "BAD  pass " : "ok   pass ");
    outnum(pass);
    if (what) {
      out("  ");
      out(what);
      out(" ");
      outnum(at);
      bad++;
    }
    out("\n");
  }
  Fdelete("IOSTRESS.BIN");
  out("IOSTRESS: ");
  outnum(bad);
  out(" bad\n");
  return bad;
}
