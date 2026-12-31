/*
 * HOLDOPEN.TOS — keeps a file open on GEMDRIVE for about 15 seconds, so the
 * HTTP API can be checked against a file a program has open: a download or a
 * delete of it answers 409 conflict, and the file is left as it was.
 *
 * It creates HOLD.TXT in the current folder, writes a line to it, says so on
 * the screen and on the debug channel ("HOLDOPEN: open"), waits 750 vertical
 * blanks, closes it ("HOLDOPEN: closed") and ends with exit code 0, or 1 if
 * the file could not be created or written.
 *
 *   tools/dev/device_check.py --check locked
 *
 * Build: ./build.sh (m68k-atari-mint-gcc + libcmini in stcmd's docker).
 */

#include <mint/osbind.h>

#define DEBUG_BASE_ADDR 0xFBFC00UL

static void out(const char *s) {
  const char *p;
  for (p = s; *p; p++) (void)*(volatile char *)(DEBUG_BASE_ADDR + 2 * (unsigned char)*p);
  for (p = s; *p; p++) {
    if (*p == '\n') (void)Cconout('\r');
    (void)Cconout(*p);
  }
}

int main(void) {
  static const char line[] = "held open by HOLDOPEN.TOS\n";
  long fd = Fcreate("HOLD.TXT", 0);
  int i;
  if (fd < 0) {
    out("HOLDOPEN: FAIL cannot create HOLD.TXT\n");
    return 1;
  }
  if (Fwrite((short)fd, sizeof(line) - 1, (void *)line) != (long)(sizeof(line) - 1)) {
    out("HOLDOPEN: FAIL cannot write HOLD.TXT\n");
    Fclose((short)fd);
    return 1;
  }
  out("HOLDOPEN: open\n");
  for (i = 0; i < 750; i++) Vsync();
  Fclose((short)fd);
  out("HOLDOPEN: closed\n");
  return 0;
}
