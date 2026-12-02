/* File: prefix.h
 * Description: included ahead of every source in the EmuMD build (mdfw.ini,
 * cflags -include). newlib's headers give the RP2040 build a few names the
 * host's do not.
 */
#include <stdint.h>
#include <strings.h>
#include <sys/types.h>
