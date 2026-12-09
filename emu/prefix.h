/* File: prefix.h
 * Description: included ahead of every source in the EmuMD build (mdfw.ini,
 * cflags -include). newlib's headers give the RP2040 build a few names the
 * host's do not.
 */
/* Before the first libc header, which settles what glibc gives: EmuMD's
 * runtime asks for its GNU names (dl_iterate_phdr) with this, and coming
 * after the headers below it asked too late, so the build failed on Linux. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <strings.h>
#include <sys/types.h>
