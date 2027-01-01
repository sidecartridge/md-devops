/**
 * File: gemdrive.c
 * Description: GEMDRIVE —
 *   S1: HELLO handshake.
 *   S2: SAVE_VECTORS / RESET_GEM.
 *   S3 Phase 1: drive bitmap publish, REENTRY_LOCK/UNLOCK, DFREE, DGETPATH.
 *   S3 Phase 2: FOPEN, FCLOSE, FSEEK, READ_BUFF, FSFIRST, FSNEXT,
 *     DTA_RELEASE — file-handle and DTA tables, FAT 8.3 pattern matcher,
 *     path translation between Atari ST conventions and the SD-card
 *     subdirectory configured by GEMDRIVE_FOLDER.
 */

#include "include/gemdrive.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "sdcard.h"
#include "aconfig.h"
#include "chandler.h"
#include "debug.h"
#include "emul.h"
#include "ff.h"
#include "health.h"
#include "memfunc.h"
#include "runner.h"
#include "settings.h"
#include "tprotocol.h"

extern unsigned char __rom_in_ram_start__[];

// Layout invariants (mirror gemdrive.h / gemdrive.s):
//   handles ≥ GEMDRIVE_FIRST_FD belong to GEMDRIVE; below = pass-through.
//   GEMDRIVE_MAX_OPEN_FILES caps how many we can hold simultaneously.

static struct {
  bool installed;
  uint32_t old_vector;
  uint32_t old_vector_cell;
  uint8_t drive_number;
  char drive_letter;
} gemdriveVectors;

static char dpathStr[GEMDRIVE_DEFAULT_PATH_LEN] = "\\";

typedef struct {
  bool inUse;
  FIL fp;
  // Last write chunk accepted on this handle. The m68k
  // bumps its sequence once per chunk and re-sends the same one on every
  // retry, so a repeat means the ST never heard the answer -- not that there
  // is more data. Writing it again is what duplicated a chunk and lost the
  // tail of the file.
  uint32_t lastWriteSeq;
  uint32_t lastWriteBytes;
  // The SD path it was opened with: FatFs keeps no date or time in a FIL,
  // so Fdatime reaches the file through its directory entry.
  char path[GEMDRIVE_DEFAULT_PATH_LEN + 64];
  // Basepage of the process that opened it, closed by that process's Pterm.
  uint32_t owner;
} GemFileSlot;
static GemFileSlot fileTable[GEMDRIVE_MAX_OPEN_FILES];

typedef struct {
  bool inUse;
  bool hasDir;            // true if `dir` was opened by Fsfirst
  uint32_t dtaAddr;       // m68k-side DTA pointer (key)
  uint32_t lruStamp;      // bumped each time the slot is touched
  DIR dir;                // FatFs iterator (only valid if hasDir)
  char pattern[16];       // pattern with wildcards (UPPER-CASE)
  uint8_t attribs;
  // "NAME.*" is searched as "NAME*" (FatFs needs the dot that a file called
  // NAME does not have); a match whose name part is not this long, NAMEX.TXT,
  // is not GEMDOS's and is skipped. 0: every match is.
  uint8_t stemLen;
  char sdDir[256];        // resolved SD path of the search directory
  // The basepage of the process that started this search, so that a search
  // abandoned half way is released when that process ends, as its files are.
  uint32_t owner;
} GemDtaSlot;
static GemDtaSlot dtaTable[GEMDRIVE_MAX_DTAS];
static uint32_t dtaLruCounter;

// Cached HELLO payload — phystop, screenmem (= XBIOS Logbase, same as
// _v_bas_ad at $44E), and the MMU-derived total RAM. The setup-menu
// uses these to render Phystop and Screenmem rows; the Phystop row
// gets an optional `(!)` marker when TOS' phystop disagrees with the
// silicon (a sign that a reset-resistant program lowered phystop and
// the user must power-cycle to recover). Populated on every
// CMD_GEMDRIVE_HELLO; until the first HELLO lands gemdriveHelloLanded
// is false.
static bool gemdriveHelloLanded = false;
static uint32_t gemdrivePhystop = 0;       // TOS-reported, raw
static uint32_t gemdriveScreenmem = 0;     // logical screen base
static bool gemdrivePhystopMismatch = false;
static uint32_t gemdriveMachine = 0;     // _MCH
static uint32_t gemdriveTotalRamKb = 0;  // from the MMU, 0 = unknown
// The TOS that booted (GEMDRIVE_CMD_TOS), forgotten at every HELLO: a new
// boot may be another TOS.
static bool gemdriveTosKnown = false;
static uint16_t gemdriveTosVersion = 0;
static uint16_t gemdriveTosConf = 0;
static uint32_t gemdriveTosDate = 0;

// ---------------------------------------------------------------------------
// aconfig helpers
// ---------------------------------------------------------------------------

static uint32_t __not_in_flash_func(aconfigInt)(const char *key) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), key);
  if (entry == NULL) return 0;
  return (uint32_t)strtoul(entry->value, NULL, 0);
}

static bool __not_in_flash_func(aconfigBool)(const char *key, bool defaultValue) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), key);
  if (entry == NULL) return defaultValue;
  return strcmp(entry->value, "true") == 0;
}

static const char *__not_in_flash_func(aconfigString)(const char *key, const char *defaultValue) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), key);
  if (entry == NULL) return defaultValue;
  return entry->value;
}

static char __not_in_flash_func(resolveDriveLetter)(void) {
  const char *value = aconfigString(ACONFIG_PARAM_GEMDRIVE_DRIVE, "C");
  if (value == NULL || value[0] == '\0') return 'C';
  char letter = (char)toupper((unsigned char)value[0]);
  if (letter < 'A' || letter > 'P') return 'C';
  return letter;
}

// ---------------------------------------------------------------------------
// Shared-region writers. The cartridge bus presents each RP-side uint16_t
// as one word in m68k order, so SET_SHARED_VAR's "high word at +0, low
// word at +2" pattern is what the m68k expects when it reads a longword
// at the same offset. WRITE_AND_SWAP_LONGWORD has the same net effect
// (a single uint32_t store with halves reversed), used here for the
// DFREE struct fields. Single-word fields use WRITE_WORD; raw bytes
// (filename) use memcpy + CHANGE_ENDIANESS_BLOCK16.
// ---------------------------------------------------------------------------

static uintptr_t __not_in_flash_func(sharedBaseAddress)(void) {
  return (uintptr_t)&__rom_in_ram_start__;
}

static uintptr_t __not_in_flash_func(appFreeAddress)(void) {
  return sharedBaseAddress() + CHANDLER_APP_FREE_OFFSET;
}

static void __not_in_flash_func(writeAppFreeLong)(uint32_t offsetFromAppFree, uint32_t value) {
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(), offsetFromAppFree, value);
}

static void __not_in_flash_func(writeAppFreeWord)(uint32_t offsetFromAppFree, uint16_t value) {
  WRITE_WORD(appFreeAddress(), offsetFromAppFree, value);
}

static void __not_in_flash_func(writeAppFreeBytes)(uint32_t offsetFromAppFree, const void *data,
                              size_t length) {
  uint8_t *dst = (uint8_t *)(appFreeAddress() + offsetFromAppFree);
  memcpy(dst, data, length);
}

static void __not_in_flash_func(writeAppFreeBytesSwapped)(uint32_t offsetFromAppFree,
                                     const void *data, size_t length) {
  uint8_t *dst = (uint8_t *)(appFreeAddress() + offsetFromAppFree);
  memcpy(dst, data, length);
  // m68k reads byte-pairs in BE order; CHANGE_ENDIANESS_BLOCK16 swaps
  // each uint16 so the bytes appear in the right order to the m68k.
  CHANGE_ENDIANESS_BLOCK16(dst, length & ~1);
}

static void __not_in_flash_func(publishDefaultPath)(void);

// ---------------------------------------------------------------------------
// Path translation: Atari "C:\FOO\BAR.PRG" → SD "/devops/FOO/BAR.PRG"
// ---------------------------------------------------------------------------

// Direct port of md-drives-emulator's getLocalFullPathname. Translates
// an Atari path (drive-letter-prefixed, '\'-separated, possibly
// relative to dpathStr) into an SD path beneath GEMDRIVE_FOLDER.
//
// Three cases:
//   1. "X:..." → strip drive letter, take what follows verbatim under
//      hdFolder (ignore dpathStr).
//   2. "\foo"  → absolute on the emulated drive, take verbatim under
//      hdFolder (ignore dpathStr).
//   3. "foo"   → relative, prepend hdFolder + dpathStr.
// Normalises a path on the emulated drive in place: '\\' and '/' both
// separate, "." is dropped and ".." removes the previous segment but never
// climbs above the drive's root, so no path can reach outside the GEMDRIVE
// folder (FatFs itself would follow "..", FF_FS_RPATH is 2). The result is
// "/A/B", or "/" for the root. From md-drives-emulator's
// sdcard_normalizePath, with the segment count bounded.
static void __not_in_flash_func(normalizeEmulatedPath)(char *path,
                                                       size_t size) {
  char temp[GEMDRIVE_DEFAULT_PATH_LEN];
  const char *segments[GEMDRIVE_DEFAULT_PATH_LEN / 2];
  size_t count = 0;
  strncpy(temp, path, sizeof(temp) - 1);
  temp[sizeof(temp) - 1] = '\0';
  for (char *tok = strtok(temp, "/\\"); tok != NULL;
       tok = strtok(NULL, "/\\")) {
    if (strcmp(tok, "..") == 0) {
      if (count > 0) count--;
    } else if (strcmp(tok, ".") != 0 &&
               count < sizeof(segments) / sizeof(segments[0])) {
      segments[count++] = tok;
    }
  }
  char result[GEMDRIVE_DEFAULT_PATH_LEN] = "";
  for (size_t i = 0; i < count; i++) {
    strncat(result, "/", sizeof(result) - strlen(result) - 1);
    strncat(result, segments[i], sizeof(result) - strlen(result) - 1);
  }
  snprintf(path, size, "%s", count == 0 ? "/" : result);
}

static void findGemdos83Name(const char *atariPath, char *out, size_t outSize);

// Returns false when the path did not fit, joined with the current folder:
// cutting it would act on another, shorter name. Callers answer EPTHNF (-34).
static bool __not_in_flash_func(getLocalFullPathname)(const char *atariPath, char *out,
                                 size_t outSize) {
  bool fits = true;
  const char *folder =
      aconfigString(ACONFIG_PARAM_GEMDRIVE_FOLDER, "/devops");

  // The path on the emulated drive: a drive letter or a leading '\\'
  // makes it absolute, anything else is relative to dpathStr.
  const char *working = (atariPath[0] != '\0' && atariPath[1] == ':')
                            ? atariPath + 2
                            : atariPath;
  char onDrive[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  int n;
  if (working[0] == '\\' || working[0] == '/' || working != atariPath) {
    n = snprintf(onDrive, sizeof(onDrive), "/%s", working);
  } else {
    const char *dpath = (dpathStr[1] == ':') ? dpathStr + 2 : dpathStr;
    n = snprintf(onDrive, sizeof(onDrive), "/%s/%s", dpath, working);
  }
  if (n < 0 || (size_t)n >= sizeof(onDrive)) fits = false;
  normalizeEmulatedPath(onDrive, sizeof(onDrive));

  n = snprintf(out, outSize, "%s/%s", folder, onDrive);
  if (n < 0 || (size_t)n >= outSize) fits = false;

  // Convert backslashes to forward slashes (sdcard_back2ForwardSlash).
  for (char *p = out; *p; p++) {
    if (*p == '\\') *p = '/';
  }

  // Collapse duplicate slashes (sdcard_removeDupSlashes).
  char *read = out;
  char *write = out;
  bool prevSlash = false;
  while (*read) {
    if (*read == '/') {
      if (!prevSlash) {
        *write++ = '/';
        prevSlash = true;
      }
    } else {
      *write++ = *read;
      prevSlash = false;
    }
    read++;
  }
  *write = '\0';

  findGemdos83Name(atariPath, out, outSize);
  return fits;
}

// GEMDOS reads each part of a name as 8.3 - 8 characters before the dot, 3
// after it - and drops the rest: a program can ask for "dmalogo.imgg" and get
// DMALOGO.IMG (PP's Gamex Lemmings does). Cut `name` that way, in place, and
// say whether anything was dropped.
static bool cutGemdos83(char *name) {
  bool cut = false;
  int room = 8;  // what is left of this part's name, then of its extension
  char *out = name;
  for (const char *in = name; *in; in++) {
    if (*in == '\\' || *in == '/') {
      room = 8;
    } else if (*in == '.') {
      room = 3;
    } else if (room == 0) {
      cut = true;
      continue;
    } else {
      room--;
    }
    *out++ = *in;
  }
  *out = '\0';
  return cut;
}

// A name only TOS's 8.3 reading finds: when the name as it came is not on
// the card and its 8.3 form is, use that, as GEMDOS would. Only the
// program's part is cut, never the card's folder or the current path, and
// only when one of its parts is longer than 8.3, so a name that is on the
// card as it came - a long name included - opens as before, with no extra
// card access. In flash and never inlined, as unforceHandles; the second
// getLocalFullPathname has nothing left to cut.
static __noinline void findGemdos83Name(const char *atariPath, char *out,
                                        size_t outSize) {
  char cutAtari[256];
  snprintf(cutAtari, sizeof(cutAtari), "%s", atariPath);
  char *name =
      (cutAtari[0] != '\0' && cutAtari[1] == ':') ? cutAtari + 2 : cutAtari;
  if (!cutGemdos83(name)) return;
  char cutPath[GEMDRIVE_DEFAULT_PATH_LEN + 64];
  (void)getLocalFullPathname(cutAtari, cutPath, sizeof(cutPath));
  if (f_stat(out, NULL) != FR_OK && f_stat(cutPath, NULL) == FR_OK) {
    DPRINTF("GEMDRIVE: not on the card: %s. As 8.3: %s\n", out, cutPath);
    snprintf(out, outSize, "%s", cutPath);
  }
}

// ---------------------------------------------------------------------------
// FAT 8.3 wildcard matcher. Pattern can use '*' and '?'. Compares
// case-insensitively; FatFs returns LFN-friendly names but on FAT
// volumes the short name is what the Atari sees.
// ---------------------------------------------------------------------------

static bool __not_in_flash_func(wildcardMatch)(const char *pat, const char *name) {
  while (*pat) {
    if (*pat == '*') {
      pat++;
      if (*pat == '\0') return true;
      while (*name) {
        if (wildcardMatch(pat, name)) return true;
        name++;
      }
      return false;
    }
    if (*name == '\0') return false;
    if (*pat != '?' &&
        toupper((unsigned char)*pat) != toupper((unsigned char)*name)) {
      return false;
    }
    pat++;
    name++;
  }
  return *name == '\0';
}

// ---------------------------------------------------------------------------
// File-handle table
// ---------------------------------------------------------------------------

static int __not_in_flash_func(allocFileSlot)(void) {
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) {
    if (!fileTable[i].inUse) {
      fileTable[i].inUse = true;
      memset(&fileTable[i].fp, 0, sizeof(FIL));
      fileTable[i].lastWriteSeq = 0;
      fileTable[i].lastWriteBytes = 0;
      return i;
    }
  }
  return -1;
}

static GemFileSlot *__not_in_flash_func(fileSlotByHandle)(uint16_t handle) {
  if (handle < GEMDRIVE_FIRST_FD) return NULL;
  int idx = handle - GEMDRIVE_FIRST_FD;
  if (idx < 0 || idx >= GEMDRIVE_MAX_OPEN_FILES) return NULL;
  if (!fileTable[idx].inUse) return NULL;
  return &fileTable[idx];
}

static int __not_in_flash_func(handleFromSlotIndex)(int idx) { return GEMDRIVE_FIRST_FD + idx; }

static void __not_in_flash_func(releaseFileSlot)(int idx) {
  if (idx < 0 || idx >= GEMDRIVE_MAX_OPEN_FILES) return;
  fileTable[idx].inUse = false;
}

// Forget every Fforce alias whose file handle is `fd` (0: all of them) or
// whose forcing process is `owner` (0: any).
//
// In flash, and never inlined into the handlers that run from RAM: it is not
// on any hot path, and RAM code is short of room. Past 0x2000A000 the end of
// the initialised data pushes the 8 KB-aligned command ring, and the whole
// of .bss behind it, up by 8 KB, and the heap below its floor.
static __noinline void unforceHandles(uint16_t fd, uint32_t owner) {
  for (int std = 0; std < GEMDRIVE_FORCED_COUNT; std++) {
    uint32_t offset = GEMDRIVE_FORCED_OFFSET + (uint32_t)std * 8u;
    uint32_t forced = READ_AND_SWAP_LONGWORD(appFreeAddress(), offset);
    uint32_t forcer = READ_AND_SWAP_LONGWORD(appFreeAddress(), offset + 4);
    if (forced == 0) continue;
    if ((fd == 0 || forced == fd) && (owner == 0 || forcer == owner)) {
      writeAppFreeLong(offset, 0);
      writeAppFreeLong(offset + 4, 0);
      DPRINTF("GEMDRIVE Fforce: standard handle %d released\n", std);
    }
  }
}

// ---------------------------------------------------------------------------
// DTA tracking
// ---------------------------------------------------------------------------

static GemDtaSlot *__not_in_flash_func(findDtaSlot)(uint32_t dtaAddr) {
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) {
    if (dtaTable[i].inUse && dtaTable[i].dtaAddr == dtaAddr) {
      dtaTable[i].lruStamp = ++dtaLruCounter;
      return &dtaTable[i];
    }
  }
  return NULL;
}

// LRU-evicting allocator. Source uses an uncapped malloc'd linked list;
// we approximate with a fixed table + LRU eviction so the table can
// never refuse an Fsfirst (which would crash the desktop's directory
// walk). The slot least-recently-touched wins eviction.
static GemDtaSlot *__not_in_flash_func(allocDtaSlot)(uint32_t dtaAddr) {
  GemDtaSlot *existing = findDtaSlot(dtaAddr);
  if (existing != NULL) {
    if (existing->hasDir) {
      f_closedir(&existing->dir);
    }
    memset(existing, 0, sizeof(*existing));
    existing->inUse = true;
    existing->dtaAddr = dtaAddr;
    existing->lruStamp = ++dtaLruCounter;
    return existing;
  }
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) {
    if (!dtaTable[i].inUse) {
      memset(&dtaTable[i], 0, sizeof(dtaTable[i]));
      dtaTable[i].inUse = true;
      dtaTable[i].dtaAddr = dtaAddr;
      dtaTable[i].lruStamp = ++dtaLruCounter;
      return &dtaTable[i];
    }
  }
  // Table full — evict LRU.
  int victim = 0;
  for (int i = 1; i < GEMDRIVE_MAX_DTAS; i++) {
    if (dtaTable[i].lruStamp < dtaTable[victim].lruStamp) victim = i;
  }
  DPRINTF("GEMDRIVE DTA: evicting LRU slot %d (addr=0x%08lX)\n", victim,
          (unsigned long)dtaTable[victim].dtaAddr);
  if (dtaTable[victim].hasDir) {
    f_closedir(&dtaTable[victim].dir);
  }
  memset(&dtaTable[victim], 0, sizeof(dtaTable[victim]));
  dtaTable[victim].inUse = true;
  dtaTable[victim].dtaAddr = dtaAddr;
  dtaTable[victim].lruStamp = ++dtaLruCounter;
  return &dtaTable[victim];
}

static void __not_in_flash_func(releaseDtaSlot)(uint32_t dtaAddr) {
  GemDtaSlot *slot = findDtaSlot(dtaAddr);
  if (slot == NULL) return;
  if (slot->hasDir) {
    f_closedir(&slot->dir);
  }
  slot->inUse = false;
  slot->hasDir = false;
}

// ---------------------------------------------------------------------------
// DTA writer — fills the GEMDRIVE_DTA_TRANSFER region from a FILINFO.
// Layout: 0..11 reserved (the search mark at offset 2, drive number at
// offset 12), 21=attrib, 22-23=DOS time, 24-25=DOS date, 26-29=size,
// 30-43=8.3 filename.
// ---------------------------------------------------------------------------

static void __not_in_flash_func(normalizeShort83)(const char *src, char out[14]);

static void __not_in_flash_func(writeDtaFromFilinfo)(const FILINFO *info) {
  // The mark that says the search is ours: the m68k routes Fsnext on it.
  // Two words, as the size below: the mark is not 4-byte aligned on this
  // side, and a long store there is a HardFault on the Cortex-M0+.
  WRITE_WORD(appFreeAddress(),
             GEMDRIVE_DTA_TRANSFER_OFFSET + GEMDRIVE_DTA_MAGIC_OFFSET,
             (uint16_t)(GEMDRIVE_DTA_MAGIC >> 16));
  WRITE_WORD(appFreeAddress(),
             GEMDRIVE_DTA_TRANSFER_OFFSET + GEMDRIVE_DTA_MAGIC_OFFSET + 2,
             (uint16_t)(GEMDRIVE_DTA_MAGIC & 0xFFFF));
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(),
                          GEMDRIVE_DTA_TRANSFER_OFFSET + 12,
                          (uint32_t)gemdriveVectors.drive_number);
  *(volatile uint8_t *)(appFreeAddress() + GEMDRIVE_DTA_TRANSFER_OFFSET + 20) =
      (uint8_t)info->fattrib;
  WRITE_WORD(appFreeAddress(), GEMDRIVE_DTA_TRANSFER_OFFSET + 22, info->ftime);
  WRITE_WORD(appFreeAddress(), GEMDRIVE_DTA_TRANSFER_OFFSET + 24, info->fdate);
  // Match md-drives-emulator's populateDTA exactly: LSW at +28, MSW at
  // +26. (My earlier ordering had them swapped, so file sizes were
  // showing as size << 16 + size >> 16 to TOS.)
  WRITE_WORD(appFreeAddress(), GEMDRIVE_DTA_TRANSFER_OFFSET + 28,
             (uint16_t)(info->fsize & 0xFFFF));
  WRITE_WORD(appFreeAddress(), GEMDRIVE_DTA_TRANSFER_OFFSET + 26,
             (uint16_t)((info->fsize >> 16) & 0xFFFF));
  // Filename: shorten to TOS 8.3 (matches source's sdcard_filterFname /
  // upperFname / shortenFname pipeline). LFN-only names (e.g. macOS-
  // created entries) get truncated to STEM~1.EXT. Then byte-swap the
  // pairs so m68k sees them in order.
  char name[14] = {0};
  const char *src = (info->altname[0] != '\0') ? info->altname : info->fname;
  normalizeShort83(src, name);
  writeAppFreeBytesSwapped(GEMDRIVE_DTA_TRANSFER_OFFSET + 30, name, 14);
  writeAppFreeWord(GEMDRIVE_DTA_F_FOUND_OFFSET, 0);  // 0 = found
}

static void __not_in_flash_func(clearDtaFound)(uint16_t errorCode) {
  writeAppFreeWord(GEMDRIVE_DTA_F_FOUND_OFFSET, errorCode);
}

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

// GEMDOS code for a FatFs failure, when the failure is about resources rather
// than the file: running out of lock entries or of heap says nothing about
// whether the file or path exists, and reporting "file not found" or "access
// denied" for it made the desktop show an empty folder or claim the disk was
// full. Anything else gets the caller's own code.
static int16_t __not_in_flash_func(gemdosResourceError)(FRESULT fr,
                                                        int16_t otherwise) {
  switch (fr) {
    case FR_TOO_MANY_OPEN_FILES:
      return -35;  // ENHNDL
    case FR_NOT_ENOUGH_CORE:
      return -39;  // ENSMEM
    default:
      return otherwise;
  }
}

static void __not_in_flash_func(publishDriveAndReentry)(uint8_t driveNumber, char driveLetter) {
  uintptr_t base = sharedBaseAddress();
  SET_SHARED_VAR(GEMDRIVE_SVAR_DRIVE_NUMBER, driveNumber, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);
  SET_SHARED_VAR(GEMDRIVE_SVAR_DRIVE_LETTER, (uint32_t)(uint8_t)driveLetter,
                 base, CHANDLER_SHARED_VARIABLES_OFFSET);
  SET_SHARED_VAR(GEMDRIVE_SVAR_REENTRY_TRAP, 0, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);
  SET_SHARED_VAR(GEMDRIVE_SVAR_FIRST_FILE_DESCRIPTOR, GEMDRIVE_FIRST_FD,
                 base, CHANDLER_SHARED_VARIABLES_OFFSET);
}

static void __not_in_flash_func(handleSaveVectors)(uint16_t *payload) {
  uint32_t oldVec = TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint32_t cellAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);

  gemdriveVectors.old_vector = oldVec;
  gemdriveVectors.old_vector_cell = cellAddr;
  gemdriveVectors.installed = true;
  publishDefaultPath();

  DPRINTF(
      "GEMDRIVE SAVE_VECTORS: trap #1 hook installed, old vector=0x%08lX, "
      "cell=0x%08lX\n",
      (unsigned long)oldVec, (unsigned long)cellAddr);
}

static void __not_in_flash_func(handleResetGem)(void) {
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) {
    if (fileTable[i].inUse) {
      f_close(&fileTable[i].fp);
      fileTable[i].inUse = false;
    }
  }
  unforceHandles(0, 0);
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) {
    if (dtaTable[i].inUse) {
      if (dtaTable[i].hasDir) f_closedir(&dtaTable[i].dir);
      dtaTable[i].inUse = false;
      dtaTable[i].hasDir = false;
    }
  }
  gemdriveVectors.installed = false;
  gemdriveVectors.old_vector = 0;
  gemdriveVectors.old_vector_cell = 0;
  strcpy(dpathStr, "\\");
  publishDefaultPath();
  DPRINTF("GEMDRIVE RESET_GEM: cleared file/DTA state.\n");
}

static void __not_in_flash_func(handleReentryLock)(void) {
  SET_SHARED_VAR(GEMDRIVE_SVAR_REENTRY_TRAP, 1, sharedBaseAddress(),
                 CHANDLER_SHARED_VARIABLES_OFFSET);
}

static void __not_in_flash_func(handleReentryUnlock)(void) {
  SET_SHARED_VAR(GEMDRIVE_SVAR_REENTRY_TRAP, 0, sharedBaseAddress(),
                 CHANDLER_SHARED_VARIABLES_OFFSET);
}

static void __not_in_flash_func(handleDfreeCall)(void) {
  FATFS *fs = NULL;
  DWORD freeClusters = 0;
  uint32_t status = 0, totalFree = 0, totalClusters = 0;
  uint32_t bytesPerSector = 0, sectorsPerCluster = 0;

  FRESULT res = f_getfree("", &freeClusters, &fs);
  sdcard_noteResult(res);
  if (res != FR_OK || fs == NULL) {
    status = (uint32_t)-1;
    DPRINTF("GEMDRIVE Dfree: f_getfree failed (%d)\n", (int)res);
  } else {
    totalFree = (uint32_t)freeClusters;
    totalClusters = (uint32_t)(fs->n_fatent - 2);
#if FF_MAX_SS == FF_MIN_SS
    bytesPerSector = FF_MIN_SS;
#else
    bytesPerSector = (uint32_t)fs->ssize;
#endif
    sectorsPerCluster = (uint32_t)fs->csize;
    // TOS and the desktop compute bytes as b_free * b_clsize * b_secsize
    // in 32-bit longs, so anything past 2 GiB - 1 wraps (a 32 GB card
    // showed about 720 MB: the free space modulo 4 GiB). Cap the reported
    // cluster counts so that product stays a positive 32-bit value, as
    // HDDRIVER, ACSI2STM, Hatari's GEMDOS drive and md-drives-emulator do.
    // Only the report is capped; the whole card stays usable.
    uint32_t maxClusters = 0x7FFFFFFFu / (bytesPerSector * sectorsPerCluster);
    if (totalFree > maxClusters) totalFree = maxClusters;
    if (totalClusters > maxClusters) totalClusters = maxClusters;
  }

  writeAppFreeLong(GEMDRIVE_DFREE_STATUS_OFFSET, status);
  writeAppFreeLong(GEMDRIVE_DFREE_STRUCT_OFFSET + 0, totalFree);
  writeAppFreeLong(GEMDRIVE_DFREE_STRUCT_OFFSET + 4, totalClusters);
  writeAppFreeLong(GEMDRIVE_DFREE_STRUCT_OFFSET + 8, bytesPerSector);
  writeAppFreeLong(GEMDRIVE_DFREE_STRUCT_OFFSET + 12, sectorsPerCluster);
}

// Direct port of md-drives-emulator's GEMDRVEMUL_DSETPATH_CALL handler.
// Receives a 256-byte path buffer; concatenates with existing dpathStr
// if relative, replaces it if absolute. Validates with f_stat under
// hdFolder. Writes status to GEMDRIVE_SET_DPATH_STATUS.
static void __not_in_flash_func(handleDsetpathCall)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d3
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d4
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d5

  char incoming[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  COPY_AND_CHANGE_ENDIANESS_BLOCK16(payload, incoming,
                                    GEMDRIVE_DEFAULT_PATH_LEN);
  // No NUL in the buffer: a path too long for it. The copies below read up to
  // a NUL, past the end of `incoming`.
  if (memchr(incoming, '\0', sizeof(incoming)) == NULL) {
    writeAppFreeWord(GEMDRIVE_SET_DPATH_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF
    return;
  }

  // Strip drive prefix if any.
  char path[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (incoming[1] == ':') {
    snprintf(path, sizeof(path), "%s", incoming + 2);
  } else {
    snprintf(path, sizeof(path), "%s", incoming);
  }

  // Resolve to a candidate dpathStr (TOS-side), and to the SD path.
  char newDpath[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  int joined;
  if (path[0] == '\\' || path[0] == '/') {
    // Absolute → replace dpathStr.
    joined = snprintf(newDpath, sizeof(newDpath), "%s", path);
  } else {
    // Relative → concatenate.
    size_t curLen = strlen(dpathStr);
    bool needSep = (curLen == 0) || (dpathStr[curLen - 1] != '\\' &&
                                     dpathStr[curLen - 1] != '/');
    joined = snprintf(newDpath, sizeof(newDpath), "%s%s%s", dpathStr,
                      needSep ? "\\" : "", path);
  }
  // Too long with the current folder in front: refused, not cut to another.
  if (joined < 0 || (size_t)joined >= sizeof(newDpath)) {
    writeAppFreeWord(GEMDRIVE_SET_DPATH_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF
    return;
  }

  // ".." stops at the drive's root: the path never leaves the folder.
  normalizeEmulatedPath(newDpath, sizeof(newDpath));

  // Build the SD-side absolute path under hdFolder for f_stat.
  const char *folder =
      aconfigString(ACONFIG_PARAM_GEMDRIVE_FOLDER, "/devops");
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  snprintf(sdPath, sizeof(sdPath), "%s%s", folder, newDpath);
  // Strip trailing slash for f_stat (FatFs is picky about that).
  size_t sdLen = strlen(sdPath);
  while (sdLen > 1 && (sdPath[sdLen - 1] == '/' || sdPath[sdLen - 1] == '\\')) {
    sdPath[--sdLen] = '\0';
  }

  FILINFO info;
  FRESULT res = f_stat(sdPath, &info);
  sdcard_noteResult(res);
  if (res != FR_OK || !(info.fattrib & AM_DIR)) {
    DPRINTF("GEMDRIVE Dsetpath: '%s' not a directory (fr=%d, attr=0x%X)\n",
            sdPath, (int)res, (unsigned)info.fattrib);
    writeAppFreeWord(GEMDRIVE_SET_DPATH_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF
    return;
  }

  strncpy(dpathStr, newDpath, sizeof(dpathStr) - 1);
  dpathStr[sizeof(dpathStr) - 1] = '\0';
  // Convert any forward slashes in dpathStr back to TOS '\\' so Dgetpath
  // returns the path the way TOS expects.
  for (char *p = dpathStr; *p; p++) {
    if (*p == '/') *p = '\\';
  }
  DPRINTF("GEMDRIVE Dsetpath: dpathStr='%s' (sd '%s')\n", dpathStr, sdPath);
  writeAppFreeWord(GEMDRIVE_SET_DPATH_STATUS_OFFSET, 0);
}

// Forward declarations: definitions live further down.
static bool __not_in_flash_func(readPayloadAtariPath)(uint16_t *payload, char *out, size_t outSize);
static void __not_in_flash_func(normalizeShort83)(const char *src, char out[14]);
static uint8_t __not_in_flash_func(attribsStToFat)(uint8_t stAttribs);

// ---- S5: Fsetdta / DTA exist / Pexec / SAVE_BASEPAGE / SAVE_EXEC_HEADER ----

static void __not_in_flash_func(handleFsetdtaCall)(uint16_t *payload) {
  uint32_t dtaAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);
  // Just note where the caller wants its results. The table holds
  // searches, and Fsfirst is what starts one: it releases whatever is at
  // this address and takes a fresh slot. Taking a slot here instead left one
  // behind for every address that never began a search at all, each pushing
  // a live search towards eviction.
  DPRINTF("GEMDRIVE Fsetdta: 0x%08lX\n", (unsigned long)dtaAddr);
  (void)dtaAddr;
}

static void __not_in_flash_func(handleDtaExistCall)(uint16_t *payload) {
  uint32_t dtaAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);
  GemDtaSlot *slot = findDtaSlot(dtaAddr);
  uint32_t result = (slot != NULL) ? dtaAddr : 0;
  writeAppFreeLong(GEMDRIVE_DTA_EXIST_OFFSET, result);
}

// PEXEC_CALL ships the 32-byte GEMDOS args frame at a0. Source's
// handler reads d3=a0 (stack addr), then walks 6 words into the buffer
// to skip past the frame's leading 6 bytes (PC.l + SR.w + funcCode.w =
// 8 bytes, but the protocol layout starts the buffer 8 words into
// payload — see md-drives-emulator/rp/src/gemdrive.c line 2170).
static void __not_in_flash_func(handlePexecCall)(uint16_t *payload) {
  uint32_t stackAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);

  // Source skips 6 words to reach the buffer start (4 d-regs + framing),
  // then 4 more words to land on the args frame inside the buffer. That
  // puts us at the m68k func code word — followed by mode at +0,
  // fname.l at +2, cmdline.l at +6, envstr.l at +10.
  uint16_t *args = payload + 6 + 4;
  uint16_t mode = TPROTO_GET_PAYLOAD_PARAM16(args);
  args++;
  uint32_t fname = SWAP_LONGWORD(TPROTO_GET_PAYLOAD_PARAM32(args));
  args += 2;
  uint32_t cmdline = SWAP_LONGWORD(TPROTO_GET_PAYLOAD_PARAM32(args));
  args += 2;
  uint32_t envstr = SWAP_LONGWORD(TPROTO_GET_PAYLOAD_PARAM32(args));

  DPRINTF("GEMDRIVE Pexec: mode=0x%X stack=0x%08lX fname=0x%08lX\n",
          (unsigned)mode, (unsigned long)stackAddr, (unsigned long)fname);

  WRITE_WORD(appFreeAddress(), GEMDRIVE_PEXEC_MODE_OFFSET, mode);
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(), GEMDRIVE_PEXEC_STACK_ADDR_OFFSET,
                          stackAddr);
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(), GEMDRIVE_PEXEC_FNAME_OFFSET, fname);
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(), GEMDRIVE_PEXEC_CMDLINE_OFFSET,
                          cmdline);
  WRITE_AND_SWAP_LONGWORD(appFreeAddress(), GEMDRIVE_PEXEC_ENVSTR_OFFSET,
                          envstr);
}

// SAVE_EXEC_HEADER: m68k just shipped 28 bytes of PRG header, copy as-is.
static void __not_in_flash_func(handleSaveExecHeader)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d3
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d4
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d5
  uint8_t *dst =
      (uint8_t *)(appFreeAddress() + GEMDRIVE_EXEC_HEADER_OFFSET);
  memcpy(dst, payload, 28);
  DPRINTF("GEMDRIVE Pexec: exec header saved (28 bytes)\n");
}

// SAVE_BASEPAGE: 256 bytes of basepage.
static void __not_in_flash_func(handleSaveBasepage)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint8_t *dst = (uint8_t *)(appFreeAddress() + GEMDRIVE_EXEC_PD_OFFSET);
  memcpy(dst, payload, 256);
  DPRINTF("GEMDRIVE Pexec: basepage saved (256 bytes)\n");
}

// ---- Write-side handlers (direct ports of md-drives-emulator) ----

static void __not_in_flash_func(handleDcreateCall)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d3
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d4
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d5
  char atari[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (!readPayloadAtariPath(payload, atari, sizeof(atari))) {
    writeAppFreeWord(GEMDRIVE_DCREATE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(atari, sdPath, sizeof(sdPath))) {
    writeAppFreeWord(GEMDRIVE_DCREATE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  FRESULT res = f_mkdir(sdPath);
  sdcard_noteResult(res);
  uint16_t status =
      (res == FR_OK)
          ? 0
          : (uint16_t)gemdosResourceError(
                res, (res == FR_NO_PATH) ? -34 : -36);  // EPTHNF : EACCDN
  DPRINTF("GEMDRIVE Dcreate: '%s' -> fr=%d\n", sdPath, (int)res);
  writeAppFreeWord(GEMDRIVE_DCREATE_STATUS_OFFSET, status);
}

static void __not_in_flash_func(handleDdeleteCall)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  char atari[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (!readPayloadAtariPath(payload, atari, sizeof(atari))) {
    writeAppFreeWord(GEMDRIVE_DDELETE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(atari, sdPath, sizeof(sdPath))) {
    writeAppFreeWord(GEMDRIVE_DDELETE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  // f_unlink removes files too: Ddelete must only remove a folder, as
  // md-drives-emulator checks, or Ddelete("FILE.TXT") deleted the file.
  FILINFO info;
  FRESULT res = f_stat(sdPath, &info);
  if (res == FR_OK && !(info.fattrib & AM_DIR)) {
    res = FR_NO_PATH;
  } else if (res == FR_OK) {
    res = f_unlink(sdPath);
  }
  sdcard_noteResult(res);
  uint16_t status;
  if (res == FR_OK) {
    status = 0;
  } else if (res == FR_DENIED) {
    status = (uint16_t)-36;  // EACCDN — non-empty
  } else if (res == FR_NO_PATH || res == FR_NO_FILE) {
    status = (uint16_t)-34;  // EPTHNF
  } else if (res == FR_NOT_ENOUGH_CORE) {
    status = (uint16_t)-39;  // ENSMEM
  } else {
    status = (uint16_t)-65;  // EINTRN
  }
  DPRINTF("GEMDRIVE Ddelete: '%s' -> fr=%d\n", sdPath, (int)res);
  writeAppFreeWord(GEMDRIVE_DDELETE_STATUS_OFFSET, status);
}

static void __not_in_flash_func(handleFcreateCall)(uint16_t *payload) {
  uint16_t mode = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint32_t owner = TPROTO_GET_PAYLOAD_PARAM32(payload);  // d4
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  char atari[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (!readPayloadAtariPath(payload, atari, sizeof(atari))) {
    writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(atari, sdPath, sizeof(sdPath))) {
    writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }

  int slotIdx = allocFileSlot();
  if (slotIdx < 0) {
    writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, (uint16_t)-35);  // ENHNDL
    return;
  }
  FRESULT res = f_open(&fileTable[slotIdx].fp, sdPath,
                       FA_READ | FA_WRITE | FA_CREATE_ALWAYS);
  sdcard_noteResult(res);
  if (res != FR_OK) {
    DPRINTF("GEMDRIVE Fcreate: '%s' -> fr=%d\n", sdPath, (int)res);
    releaseFileSlot(slotIdx);
    // A read-only file, or one open elsewhere, is EACCDN, as by TOS.
    uint16_t err = (res == FR_DENIED || res == FR_LOCKED)
                       ? (uint16_t)-36
                       : (uint16_t)gemdosResourceError(res, -34);  // EPTHNF
    writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, err);
    return;
  }
  // Match source: apply the GEMDOS attrib mode via f_chmod immediately
  // after the open. Mask is AM_RDO|AM_HID|AM_SYS — those are the bits
  // FatFs lets us toggle.
  BYTE wantAttribs = (BYTE)attribsStToFat((uint8_t)(mode & 0xFF));
  FRESULT chmodRes =
      f_chmod(sdPath, wantAttribs, AM_RDO | AM_HID | AM_SYS);
  if (chmodRes != FR_OK) {
    DPRINTF("GEMDRIVE Fcreate: f_chmod('%s', 0x%X) failed (%d)\n", sdPath,
            (unsigned)wantAttribs, (int)chmodRes);
    f_close(&fileTable[slotIdx].fp);
    releaseFileSlot(slotIdx);
    writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, (uint16_t)-36);  // EACCDN
    return;
  }
  snprintf(fileTable[slotIdx].path, sizeof(fileTable[slotIdx].path), "%s",
           sdPath);
  fileTable[slotIdx].owner = owner;
  int handle = handleFromSlotIndex(slotIdx);
  DPRINTF("GEMDRIVE Fcreate: '%s' (mode=0x%X attribs=0x%X) -> handle %d\n",
          sdPath, (unsigned)mode, (unsigned)wantAttribs, handle);
  writeAppFreeWord(GEMDRIVE_FCREATE_HANDLE_OFFSET, (uint16_t)handle);
}

// Whether a GEMDRIVE handle has this file open (sdPath as the open made it).
static bool __not_in_flash_func(fileIsOpen)(const char *sdPath) {
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) {
    if (fileTable[i].inUse && strcasecmp(fileTable[i].path, sdPath) == 0) {
      return true;
    }
  }
  return false;
}

static void __not_in_flash_func(handleFdeleteCall)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  char atari[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (!readPayloadAtariPath(payload, atari, sizeof(atari))) {
    writeAppFreeWord(GEMDRIVE_FDELETE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(atari, sdPath, sizeof(sdPath))) {
    writeAppFreeWord(GEMDRIVE_FDELETE_STATUS_OFFSET, (uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  // f_unlink removes empty folders too: Fdelete must only remove a file.
  // TOS looks the name up as a plain file (xunlink in fsopnclo.c), so a
  // folder, a missing file and a missing folder all answer EFILNF (-33);
  // only a read-only file gives EACCDN (-36).
  FILINFO info;
  FRESULT res = f_stat(sdPath, &info);
  if (res == FR_OK && (info.fattrib & AM_DIR)) {
    res = FR_NO_FILE;
  } else if (res == FR_OK && fileIsOpen(sdPath)) {
    // Open through GEMDRIVE: refused, as md-drives-emulator does, before
    // FatFs is asked. Its lock table says the same on the device, but not
    // every FatFs keeps one.
    res = FR_LOCKED;
  } else if (res == FR_OK) {
    res = f_unlink(sdPath);
  }
  sdcard_noteResult(res);
  uint32_t status;
  if (res == FR_OK) {
    status = 0;
  } else if (res == FR_NO_FILE || res == FR_NO_PATH) {
    status = (uint32_t)-33;  // EFILNF
  } else if (res == FR_DENIED || res == FR_LOCKED) {
    // Open (FR_LOCKED): TOS deletes it and leaves the handle reading freed
    // clusters; GEMDRIVE refuses, as md-drives-emulator does. It was -65.
    status = (uint32_t)-36;
  } else if (res == FR_NOT_ENOUGH_CORE) {
    status = (uint32_t)-39;  // ENSMEM
  } else {
    status = (uint32_t)-65;
  }
  DPRINTF("GEMDRIVE Fdelete: '%s' -> fr=%d\n", sdPath, (int)res);
  // A word: the m68k reads it with move.w (a long put the sign half there,
  // so every error reached the program as -1).
  writeAppFreeWord(GEMDRIVE_FDELETE_STATUS_OFFSET, (uint16_t)status);
}

static void __not_in_flash_func(handleFattribCall)(uint16_t *payload) {
  uint16_t flag = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint16_t newAttribs = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  char atari[GEMDRIVE_DEFAULT_PATH_LEN] = {0};
  if (!readPayloadAtariPath(payload, atari, sizeof(atari))) {
    writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET, (uint32_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  char sdPath[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(atari, sdPath, sizeof(sdPath))) {
    writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET, (uint32_t)-34);  // EPTHNF: too long, not cut
    return;
  }

  FILINFO info;
  FRESULT res = f_stat(sdPath, &info);
  sdcard_noteResult(res);
  if (res != FR_OK) {
    writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET, (uint32_t)-33);
    return;
  }
  if (flag != 0) {
    // Set new attributes (low byte). FatFs accepts AM_RDO/AM_HID/AM_SYS.
    BYTE fatAttr = (BYTE)(newAttribs & (AM_RDO | AM_HID | AM_SYS));
    res = f_chmod(sdPath, fatAttr, AM_RDO | AM_HID | AM_SYS);
    if (res != FR_OK) {
      writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET, (uint32_t)-36);
      return;
    }
    // Inquire answers with what the file has. Set answers with what it was
    // asked to set: that is what TOS's own Fattrib returns (`xchmod` ends
    // with `return mod & 0xff`), and what Hatari's GEMDOS drive returns.
    // The Compendium says "the file's old attributes", and contradicts
    // itself in the same entry; the ROM and Hatari agree, so they win.
    writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET,
                     (uint32_t)(newAttribs & 0xFF));
  } else {
    writeAppFreeLong(GEMDRIVE_FATTRIB_STATUS_OFFSET,
                     (uint32_t)(uint8_t)info.fattrib);
  }
  DPRINTF("GEMDRIVE Fattrib: '%s' flag=%u newAttribs=0x%X fr=%d\n", sdPath,
          (unsigned)flag, (unsigned)newAttribs, (int)res);
}

static void __not_in_flash_func(handleFrenameCall)(uint16_t *payload) {
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  // Buffer is 256 bytes: [0..127] src, [128..255] dst (m68k handler packs them).
  char srcAtari[128] = {0};
  char dstAtari[128] = {0};
  COPY_AND_CHANGE_ENDIANESS_BLOCK16(payload, srcAtari, 128);
  COPY_AND_CHANGE_ENDIANESS_BLOCK16(payload + 64, dstAtari, 128);
  // The m68k copies 128 bytes of each name: no NUL in them is a name longer
  // than that, refused rather than cut to another.
  if (memchr(srcAtari, '\0', sizeof(srcAtari)) == NULL ||
      memchr(dstAtari, '\0', sizeof(dstAtari)) == NULL) {
    writeAppFreeLong(GEMDRIVE_FRENAME_STATUS_OFFSET, (uint32_t)-34);  // EPTHNF
    return;
  }

  char srcSd[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  char dstSd[GEMDRIVE_DEFAULT_PATH_LEN + 64] = {0};
  if (!getLocalFullPathname(srcAtari, srcSd, sizeof(srcSd)) ||
      !getLocalFullPathname(dstAtari, dstSd, sizeof(dstSd))) {
    writeAppFreeLong(GEMDRIVE_FRENAME_STATUS_OFFSET, (uint32_t)-34);  // EPTHNF
    return;
  }

  // A new name on another drive is ENSAME (-48) on every TOS, once the source
  // is found to exist (a missing one is EFILNF first). The drive letter was
  // dropped with the rest of the path, and the file renamed inside this
  // folder.
  FRESULT res;
  bool otherDrive = dstAtari[0] != '\0' && dstAtari[1] == ':' &&
                    toupper((unsigned char)dstAtari[0]) != resolveDriveLetter();
  if (otherDrive) {
    FILINFO info;
    res = f_stat(srcSd, &info);
  } else {
    res = f_rename(srcSd, dstSd);
  }
  sdcard_noteResult(res);
  uint32_t status;
  if (res == FR_OK && otherDrive) {
    status = (uint32_t)-48;  // ENSAME
  } else if (res == FR_OK) {
    status = 0;
  } else if (res == FR_NO_FILE || res == FR_NO_PATH) {
    status = (uint32_t)-33;
  } else if (res == FR_DENIED || res == FR_EXIST) {
    status = (uint32_t)-36;
  } else if (res == FR_NOT_ENOUGH_CORE) {
    status = (uint32_t)-39;  // ENSMEM
  } else {
    status = (uint32_t)-65;
  }
  DPRINTF("GEMDRIVE Frename: '%s' -> '%s' fr=%d\n", srcSd, dstSd, (int)res);
  writeAppFreeLong(GEMDRIVE_FRENAME_STATUS_OFFSET, status);
}

// Fdatime: get or set a file's DOS date/time. Mirrors source's
// CMD_FDATETIME_CALL handler. Args (post-token): d3=flag (0=get, 1=set),
// d4=handle, d5=DOS time word in low half, d6=DOS date word in low half.
// On get: read fattrib's date/time from f_stat by looking up the open
// file's path (we keep one in the slot for tracking — see below).
static void __not_in_flash_func(handleFdatetimeCall)(uint16_t *payload) {
  // d3 = flag (0 = get, 1 = set), d4 = handle, d5 = the caller's DOSTIME:
  // the time word, then the date word.
  uint16_t flag = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint16_t handle = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint32_t dosTime = TPROTO_GET_PAYLOAD_PARAM32(payload);

  GemFileSlot *slot = fileSlotByHandle(handle);
  if (slot == NULL) {
    writeAppFreeLong(GEMDRIVE_FDATETIME_STATUS_OFFSET, (uint32_t)-37);
    return;
  }

  FILINFO fno;
  FRESULT res;
  if (flag == 0) {
    res = f_stat(slot->path, &fno);
    if (res == FR_OK) {
      writeAppFreeLong(GEMDRIVE_FDATETIME_TIME_OFFSET, fno.ftime);
      writeAppFreeLong(GEMDRIVE_FDATETIME_DATE_OFFSET, fno.fdate);
    }
  } else {
    // f_close stamps a file it wrote with the time it closes, so write out
    // what is pending first: the time set here is then the one it keeps.
    res = f_sync(&slot->fp);
    if (res == FR_OK) {
      fno.ftime = (WORD)(dosTime >> 16);
      fno.fdate = (WORD)dosTime;
      res = f_utime(slot->path, &fno);
    }
  }
  sdcard_noteResult(res);
  writeAppFreeLong(GEMDRIVE_FDATETIME_STATUS_OFFSET,
                   (res == FR_OK) ? 0 : (uint32_t)-33);  // EFILNF
}

#if defined(_DEBUG) && (_DEBUG != 0)
// Debug-only fault injection for the retried-chunk path: stall after
// committing a chunk so the ST's synchronous wait times out and it re-sends
// that chunk.
static volatile uint16_t gemdriveWriteStallChunks = 0;
static volatile uint16_t gemdriveWriteStallDs = 20;  // 100 ms units

void gemdrive_setWriteStall(uint16_t chunks, uint16_t deciseconds) {
  gemdriveWriteStallChunks = chunks;
  if (deciseconds > 0) {
    gemdriveWriteStallDs = deciseconds;
  }
}

static void gemdrive_stallIfRequested(void) {
  if (gemdriveWriteStallChunks == 0) {
    return;
  }
  gemdriveWriteStallChunks--;
  DPRINTF("GEMDRIVE Fwrite: stalling this answer on purpose\n");
  // Long enough to outlast the ST's COMMAND_TIMEOUT, short enough that the
  // watchdog never fires -- fed on the way through.
  for (uint16_t i = 0; i < gemdriveWriteStallDs; i++) {
    health_feed();
    sleep_ms(100);
  }
  health_feed();
}
#endif

static void __not_in_flash_func(handleWriteBuffCall)(uint16_t *payload) {
  uint16_t handle = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint32_t bytes = TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  // d5 carries the chunk sequence number.
  uint32_t seq = TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);

  if (bytes > GEMDRIVE_WRITE_BUFFER_SIZE) bytes = GEMDRIVE_WRITE_BUFFER_SIZE;

  GemFileSlot *slot = fileSlotByHandle(handle);
  if (slot == NULL) {
    writeAppFreeLong(GEMDRIVE_WRITE_BYTES_OFFSET, (uint32_t)-37);  // EIHNDL
    return;
  }

  // The same chunk again: the write already happened, only the answer was
  // lost. Report what it wrote and do not touch the file -- appending it a
  // second time is exactly the corruption this guards against.
  if (seq != 0 && seq == slot->lastWriteSeq) {
    DPRINTF("GEMDRIVE Fwrite: repeat of chunk %lu, answering %lu again\n",
            (unsigned long)seq, (unsigned long)slot->lastWriteBytes);
    writeAppFreeLong(GEMDRIVE_WRITE_BYTES_OFFSET, slot->lastWriteBytes);
    return;
  }

  // Swap the chunk where it already sits, in the parser's payload buffer: a
  // 1 KB copy on the stack for every chunk.
  uint8_t *tmp = (uint8_t *)payload;
  CHANGE_ENDIANESS_BLOCK16(tmp, (bytes + 1) & ~1u);

  UINT bw = 0;
  // An SD write can block for tens of milliseconds, and much longer on a card
  // that stalls; the dispatcher already set the GEMDRIVE phase, so just keep
  // the watchdog fed either side of it (CLAUDE.md).
  health_feed();
#if defined(_DEBUG) && (_DEBUG != 0)
  // A write that blocks longer than the ST is willing to wait breaks its
  // synchronous handshake, so report only the slow ones.
  uint32_t writeStartUs = (uint32_t)time_us_32();
#endif
  FRESULT res = f_write(&slot->fp, tmp, (UINT)bytes, &bw);
  sdcard_noteResult(res);
#if defined(_DEBUG) && (_DEBUG != 0)
  uint32_t writeUs = (uint32_t)time_us_32() - writeStartUs;
  if (writeUs > GEMDRIVE_SLOW_WRITE_US) {
    DPRINTF("GEMDRIVE Fwrite: slow, %lu us for %u bytes\n",
            (unsigned long)writeUs, (unsigned)bytes);
  }
#endif
  health_feed();
  if (res == FR_OK) {
    // Remember it before answering: if this answer is the one that gets lost,
    // the retry has to find it here.
    slot->lastWriteSeq = seq;
    slot->lastWriteBytes = (uint32_t)bw;
  }
#if defined(_DEBUG) && (_DEBUG != 0)
  gemdrive_stallIfRequested();
#endif
  if (res != FR_OK) {
    // A negative GEMDOS code tells the ST the write failed: it stops there
    // and reports it, or the short count when earlier chunks went through,
    // rather than retrying a chunk this side may already have written. Zero
    // is what a full card answers: nothing written, and no error.
    DPRINTF("GEMDRIVE Fwrite: handle=%u fr=%d\n", (unsigned)handle, (int)res);
    writeAppFreeLong(GEMDRIVE_WRITE_BYTES_OFFSET, (uint32_t)-65);  // EINTRN
    return;
  }
  writeAppFreeLong(GEMDRIVE_WRITE_BYTES_OFFSET, (uint32_t)bw);
}

static void __not_in_flash_func(handleDgetpathCall)(void) { publishDefaultPath(); }

// The current path, where the m68k's Dgetpath copies it from. Every writer
// goes through here: two wrote it unswapped, which only went unnoticed
// because Dgetpath rewrote it before the ST read it.
static void __not_in_flash_func(publishDefaultPath)(void) {
  size_t len = strlen(dpathStr);
  if (len >= GEMDRIVE_DEFAULT_PATH_LEN) len = GEMDRIVE_DEFAULT_PATH_LEN - 1;
  // The m68k copies the path out of a window it reads as big-endian words,
  // so the bytes go in swapped, the NUL and a pad byte to an even length
  // included. Written as it was, "\STDL" reached the ST as "S\DT".
  char path[GEMDRIVE_DEFAULT_PATH_LEN];
  memset(path, 0, sizeof(path));
  memcpy(path, dpathStr, len);
  writeAppFreeBytesSwapped(GEMDRIVE_DEFAULT_PATH_OFFSET, path,
                           (len + 2) & ~(size_t)1);
}

// Read a path string out of the protocol payload. m68k stored each
// pair of bytes as one BE word, but the protocol delivers each word as
// a uint16_t in RP-LE byte order — so a raw memcpy yields a string
// with every pair swapped (e.g. "DESKTOP.INF" → "EDKSOT.PNI"). Use the
// shared CHANGE_ENDIANESS helper to undo that, matching what
// md-drives-emulator's getLocalFullPathname does.
// Copies the path the ST sent into out, NUL-terminated. Returns false when
// its NUL did not fit: the name is longer than out holds, and cutting it
// would act on another, shorter name. Callers answer EPTHNF (-34) then.
static bool __not_in_flash_func(readPayloadAtariPath)(uint16_t *payload, char *out,
                                 size_t outSize) {
  if (outSize == 0) return false;
  size_t copy = outSize - 1;
  if (copy & 1) copy &= ~(size_t)1;  // round down to even for word swap
  COPY_AND_CHANGE_ENDIANESS_BLOCK16(payload, out, copy);
  out[copy] = '\0';
  return memchr(out, '\0', copy) != NULL;
}

static void __not_in_flash_func(handleFopenCall)(uint16_t *payload) {
  // The send_write_sync_far macro sent: d0=cmd, d1=size, d3=mode,
  // d4=owner, d5 unused, d6=size. Then the buffer (256 bytes from a4 =
  // pattern address) follows. Chandler's ring captures both the args
  // and the bytes. payload pointer here is at the post-token args.
  //
  // First longword = mode (from d3); buffer follows from offset 16 (post
  // d3/d4/d5/d6).
  uint32_t mode = TPROTO_GET_PAYLOAD_PARAM32(payload);
  uint32_t owner = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);  // d4
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d5
  TPROTO_NEXT32_PAYLOAD_PTR(payload);  // skip d6

  char atariPath[256] = {0};
  if (!readPayloadAtariPath(payload, atariPath, sizeof(atariPath))) {
    writeAppFreeLong(GEMDRIVE_FOPEN_HANDLE_OFFSET, (uint32_t)-34);  // EPTHNF: too long, not cut
    return;
  }

  char sdPath[384] = {0};
  if (!getLocalFullPathname(atariPath, sdPath, sizeof(sdPath))) {
    writeAppFreeLong(GEMDRIVE_FOPEN_HANDLE_OFFSET, (uint32_t)-34);  // EPTHNF: too long, not cut
    return;
  }

  // honour the GEMDOS open mode now that Fwrite is wired up.
  // 0 = read, 1 = write, 2 = read+write, by the low two bits: TOS refuses no
  // mode (sharing bits, $40 and up, are ignored), and 3 opened read-only
  // here, so the program's writes failed.
  BYTE faMode = FA_READ;
  switch (mode & 3u) {
    case 1:
      faMode = FA_WRITE;
      break;
    case 2:
    case 3:
      faMode = FA_READ | FA_WRITE;
      break;
    default:
      faMode = FA_READ;
      break;
  }

  int slotIdx = allocFileSlot();
  if (slotIdx < 0) {
    DPRINTF("GEMDRIVE Fopen: handle table full\n");
    writeAppFreeLong(GEMDRIVE_FOPEN_HANDLE_OFFSET, (uint32_t)-35);  // EHANDLE
    return;
  }

  FRESULT res = f_open(&fileTable[slotIdx].fp, sdPath, faMode);
  sdcard_noteResult(res);
  if (res != FR_OK) {
    DPRINTF("GEMDRIVE Fopen: '%s' (mode=%lu) failed (%d)\n", sdPath,
            (unsigned long)mode, (int)res);
    releaseFileSlot(slotIdx);
    // FatFs's lock table is shared with the HTTP server; a full one is out of
    // handles, not a missing file. A read-only file opened for writing
    // (FatFs: FR_DENIED), or one open elsewhere, is EACCDN, as by TOS; a
    // folder's name stays EFILNF (FatFs answers FR_NO_FILE for it), as on
    // TOS 1.04 to 2.06.
    uint32_t err = (res == FR_DENIED || res == FR_LOCKED)
                       ? (uint32_t)-36
                       : (uint32_t)(int32_t)gemdosResourceError(res, -33);  // EFILNF
    writeAppFreeLong(GEMDRIVE_FOPEN_HANDLE_OFFSET, err);
    return;
  }
  snprintf(fileTable[slotIdx].path, sizeof(fileTable[slotIdx].path), "%s",
           sdPath);
  fileTable[slotIdx].owner = owner;
  int handle = handleFromSlotIndex(slotIdx);
  DPRINTF("GEMDRIVE Fopen: '%s' (mode=%lu) -> handle %d\n", sdPath,
          (unsigned long)mode, handle);
  writeAppFreeLong(GEMDRIVE_FOPEN_HANDLE_OFFSET, (uint32_t)handle);
}

static void __not_in_flash_func(handleFcloseCall)(uint16_t *payload) {
  uint16_t handle = (uint16_t)TPROTO_GET_PAYLOAD_PARAM32(payload);
  GemFileSlot *slot = fileSlotByHandle(handle);
  if (slot == NULL) {
    writeAppFreeWord(GEMDRIVE_FCLOSE_STATUS_OFFSET, (uint16_t)-37);  // EIHNDL
    return;
  }
  FRESULT res = f_close(&slot->fp);
  sdcard_noteResult(res);
  releaseFileSlot(handle - GEMDRIVE_FIRST_FD);
  unforceHandles(handle, 0);
  writeAppFreeWord(GEMDRIVE_FCLOSE_STATUS_OFFSET,
                   (res == FR_OK) ? 0 : (uint16_t)-37);
}

// Pterm0, Ptermres or Pterm, with the ending process's basepage in d3. TOS
// closes the files a process leaves open when it ends; these are GEMDRIVE's,
// and each would otherwise keep a FatFs file and lock entry until the next
// boot, the file locked against every other open.
static void __not_in_flash_func(handlePtermCall)(uint16_t *payload) {
  uint32_t basepage = TPROTO_GET_PAYLOAD_PARAM32(payload);
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) {
    if (fileTable[i].inUse && fileTable[i].owner == basepage) {
      DPRINTF("GEMDRIVE Pterm: closing handle %d left open by 0x%08lX\n",
              handleFromSlotIndex(i), (unsigned long)basepage);
      sdcard_noteResult(f_close(&fileTable[i].fp));
      releaseFileSlot(i);
    }
  }
  unforceHandles(0, basepage);
  // A search the process walked to its end is already gone; one it
  // abandoned is not, and it holds an open directory. It ends with its
  // process, as the files do.
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) {
    if (dtaTable[i].inUse && dtaTable[i].owner == basepage) {
      DPRINTF("GEMDRIVE Pterm: ending search at 0x%08lX left by 0x%08lX\n",
              (unsigned long)dtaTable[i].dtaAddr, (unsigned long)basepage);
      releaseDtaSlot(dtaTable[i].dtaAddr);
    }
  }
}

// Fforce(std, handle): make a standard handle an alias of a GEMDRIVE file
// (handle 0: drop the alias). TOS cannot, it refuses any handle it did not
// allocate. d3 = the standard handle, d4 = the GEMDRIVE handle, d5 = the
// basepage of the forcing process. In flash, as unforceHandles.
static __noinline void handleFforceCall(uint16_t *payload) {
  uint16_t std = TPROTO_GET_PAYLOAD_PARAM16(payload);
  uint32_t handle = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload) & 0xFFFFu;
  uint32_t forcer = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
  uint32_t status = 0;
  if (std >= GEMDRIVE_FORCED_COUNT) {
    status = (uint32_t)-37;  // EIHNDL
  } else if (handle == 0) {
    uint32_t offset = GEMDRIVE_FORCED_OFFSET + (uint32_t)std * 8u;
    writeAppFreeLong(offset, 0);
    writeAppFreeLong(offset + 4, 0);
    DPRINTF("GEMDRIVE Fforce: standard handle %u released\n", std);
  } else if (fileSlotByHandle((uint16_t)handle) == NULL) {
    status = (uint32_t)-37;  // EIHNDL
  } else {
    uint32_t offset = GEMDRIVE_FORCED_OFFSET + (uint32_t)std * 8u;
    writeAppFreeLong(offset, handle);
    writeAppFreeLong(offset + 4, forcer);
    DPRINTF("GEMDRIVE Fforce: standard handle %u -> %lu (basepage %lx)\n",
            std, (unsigned long)handle, (unsigned long)forcer);
  }
  writeAppFreeLong(GEMDRIVE_FFORCE_STATUS_OFFSET, status);
}

static void __not_in_flash_func(handleFseekCall)(uint16_t *payload) {
  // The ST sends the handle in d3, the offset in d4 and the mode in d5.
  uint16_t handle = TPROTO_GET_PAYLOAD_PARAM16(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  int32_t offset = (int32_t)TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  uint16_t mode = TPROTO_GET_PAYLOAD_PARAM16(payload);

  GemFileSlot *slot = fileSlotByHandle(handle);
  if (slot == NULL) {
    writeAppFreeLong(GEMDRIVE_FSEEK_STATUS_OFFSET, (uint32_t)-37);
    return;
  }
  int64_t newPos;
  switch (mode) {
    case 0:  // SEEK_SET
      newPos = offset;
      break;
    case 1:  // SEEK_CUR
      newPos = (int64_t)f_tell(&slot->fp) + offset;
      break;
    case 2:  // SEEK_END
      newPos = (int64_t)f_size(&slot->fp) + offset;
      break;
    default:
      // An unknown mode is EINVFN (-32) in TOS (xlseek in fsopnclo.c).
      writeAppFreeLong(GEMDRIVE_FSEEK_STATUS_OFFSET, (uint32_t)-32);  // EINVFN
      return;
  }
  // TOS refuses a seek outside the file with ERANGE and leaves the position
  // where it was. FatFs would grow a file open for writing instead, and
  // mintlib's isatty() probes every file it opens with a seek one byte ahead.
  if (newPos < 0 || newPos > (int64_t)f_size(&slot->fp)) {
    writeAppFreeLong(GEMDRIVE_FSEEK_STATUS_OFFSET, (uint32_t)-64);  // ERANGE
    return;
  }
  FRESULT res = f_lseek(&slot->fp, (FSIZE_t)newPos);
  sdcard_noteResult(res);
  if (res != FR_OK) {
    writeAppFreeLong(GEMDRIVE_FSEEK_STATUS_OFFSET, (uint32_t)-64);
    return;
  }
  writeAppFreeLong(GEMDRIVE_FSEEK_STATUS_OFFSET, (uint32_t)f_tell(&slot->fp));
}

static void __not_in_flash_func(handleReadBuffCall)(uint16_t *payload) {
  uint16_t handle = (uint16_t)TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  /* uint32_t totalBytes = */ TPROTO_GET_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);
  // Size the chunk from what is still owed, not from the whole request:
  // the m68k copies every byte a chunk returns, so the last chunk of an
  // Fread over 4 KB ran up to 4 KB past the end of the caller's buffer.
  uint32_t bytesThisChunk = TPROTO_GET_PAYLOAD_PARAM32(payload);

  GemFileSlot *slot = fileSlotByHandle(handle);
  if (slot == NULL) {
    writeAppFreeLong(GEMDRIVE_READ_BYTES_OFFSET, (uint32_t)-37);
    return;
  }

  if (bytesThisChunk > GEMDRIVE_READ_BUFFER_SIZE) {
    bytesThisChunk = GEMDRIVE_READ_BUFFER_SIZE;
  }

  // Read into the window the ST reads from and swap there: a 4 KB copy on the
  // stack was the deepest frame in the firmware.
  uint8_t *dst = (uint8_t *)(appFreeAddress() + GEMDRIVE_READ_BUFFER_OFFSET);
  UINT bytesRead = 0;
  FRESULT res = f_read(&slot->fp, dst, (UINT)bytesThisChunk, &bytesRead);
  sdcard_noteResult(res);
  if (res != FR_OK) {
    writeAppFreeLong(GEMDRIVE_READ_BYTES_OFFSET, (uint32_t)-93);  // EIO_READ
    return;
  }
  // m68k reads byte-pairs in BE order. An odd count is swapped up to the
  // next pair, or its last byte reaches the ST as whatever the buffer
  // held before: for a program with an odd size that is the 0 ending its
  // fixup table, and the relocation runs on into the rest of memory.
  CHANGE_ENDIANESS_BLOCK16(dst, bytesRead + (bytesRead & 1u));
  writeAppFreeLong(GEMDRIVE_READ_BYTES_OFFSET, (uint32_t)bytesRead);
}

// Returns the length of NAME when the pattern was "NAME.*" and is now "NAME*",
// for nameBeyondStem(); 0 otherwise.
static size_t __not_in_flash_func(splitDirAndPattern)(const char *atariSpec, char *outDir,
                               size_t outDirSize, char *outPattern,
                               size_t outPatSize) {
  // A drive letter alone ("C:*.PRG") means that drive's current folder:
  // without this the "C:" stayed in the pattern and nothing matched.
  if (atariSpec[0] != '\0' && atariSpec[1] == ':') {
    atariSpec += 2;
  }
  // Find the last separator. Atari uses '\\'; tolerate '/' too.
  const char *sep = NULL;
  for (const char *p = atariSpec; *p; p++) {
    if (*p == '\\' || *p == '/') sep = p;
  }
  if (sep == NULL) {
    // No separator → pattern only; directory is the cwd.
    outDir[0] = '\0';
    snprintf(outPattern, outPatSize, "%s", atariSpec);
  } else {
    size_t dirLen = (size_t)(sep - atariSpec) + 1;  // include the slash
    if (dirLen >= outDirSize) dirLen = outDirSize - 1;
    memcpy(outDir, atariSpec, dirLen);
    outDir[dirLen] = '\0';
    snprintf(outPattern, outPatSize, "%s", sep + 1);
  }
  if (outPattern[0] == '\0') {
    snprintf(outPattern, outPatSize, "*.*");
  }
  for (char *p = outPattern; *p; p++) {
    *p = (char)toupper((unsigned char)*p);
  }

  // Match md-drives-emulator/searchPath2ST: strip a trailing ".*" so
  // the FatFs glob matches folders / extension-less files. Without
  // this "*.*" rejects every entry that has no '.' in its name —
  // exactly why folders weren't showing up. Only when what is left ends
  // in '*' (FatFs's '*' matches the dot too): "NAME.*" cut to "NAME"
  // matched nothing but a file called NAME, so NAME.TXT was not found.
  size_t patLen = strlen(outPattern);
  if (patLen >= 3 && outPattern[patLen - 1] == '*' &&
      outPattern[patLen - 2] == '.' && outPattern[patLen - 3] == '*') {
    outPattern[patLen - 2] = '\0';
  }

  // GEMDOS matches "NAME.*" to a file called NAME as well as to NAME.TXT;
  // FatFs needs the dot. Search for "NAME*" and let nameBeyondStem() drop
  // NAMEX.TXT, which GEMDOS does not match.
  patLen = strlen(outPattern);
  if (patLen >= 3 && outPattern[patLen - 1] == '*' &&
      outPattern[patLen - 2] == '.' &&
      memchr(outPattern, '*', patLen - 2) == NULL) {
    outPattern[patLen - 2] = '*';
    outPattern[patLen - 1] = '\0';
    return patLen - 2;
  }
  return 0;
}

// Whether a match of a "NAME*" search has a name part other than NAME's
// length, so is not a match of the "NAME.*" GEMDOS was asked for.
static bool __not_in_flash_func(nameBeyondStem)(uint8_t stemLen,
                                                const FILINFO *fno) {
  if (stemLen == 0) return false;
  const char *name = fno->altname[0] ? fno->altname : fno->fname;
  return strcspn(name, ".") != stemLen;
}

// Skip noise that desktops shouldn't see and that md-drives-emulator
// also filters: dotfiles ("._foo" macOS metadata, "." / ".." entries).
static bool __not_in_flash_func(isHiddenEntry)(const FILINFO *info) {
  if (info->fname[0] == '.') return true;
  if (info->fname[0] == '\0') return true;
  return false;
}

// FAT→ST attribute mask — direct port of source's sdcard_attribsFAT2ST.
static uint8_t __not_in_flash_func(attribsFatToSt)(uint8_t fatAttribs) {
  return fatAttribs & (AM_RDO | AM_HID | AM_SYS | AM_DIR | AM_ARC);
}

// ST→FAT attribute mask — direct port of source's sdcard_attribsST2FAT.
// FS_ST_* bit positions match AM_* exactly for read-only/hidden/system/
// directory/archive, so masking on those bits gives the right FatFs
// attribute byte.
static uint8_t __not_in_flash_func(attribsStToFat)(uint8_t stAttribs) {
  return stAttribs & (AM_RDO | AM_HID | AM_SYS | AM_DIR | AM_ARC);
}

// Returns true when this entry should be visible per the caller's
// `attribs` mask. Source: `(attribs & sdcard_attribsFAT2ST(fattrib))`,
// with FS_ST_ARCH OR'd into attribs unless FS_ST_LABEL was already set.
// TOS's own rule, measured on TOS 1.04, 2.06, 4.04 and EmuTOS: a file always
// matches, whatever its read-only, hidden, system or archive bits and the
// mask; a folder only with FA_DIR ($10) in the mask; a mask of exactly
// FA_LABEL ($08) asks for the volume label alone, which this drive has none
// of. Matching on any common bit, with ARCH added, hid a file without the
// archive bit (as some PC tools write them) and showed hidden ones only by
// that bit.
static bool __not_in_flash_func(entryMatchesAttribs)(const FILINFO *info, uint8_t attribs) {
  if (attribs == 0x08 /* FA_LABEL */) return false;
  if (info->fattrib & AM_DIR) return (attribs & 0x10 /* FA_DIR */) != 0;
  return true;
}

// Skip dot-prefixed entries AND entries that don't match the caller's
// attribs mask. Mirrors the source's combined while-loop.
static FRESULT __not_in_flash_func(advancePastFiltered)(DIR *dir, FILINFO *info, uint8_t attribs,
                                                        uint8_t stemLen) {
  FRESULT res = FR_OK;
  while (res == FR_OK && info->fname[0] &&
         (isHiddenEntry(info) || !entryMatchesAttribs(info, attribs) ||
          nameBeyondStem(stemLen, info))) {
    res = f_findnext(dir, info);
  }
  return res;
}

// Direct port of source's sdcard_shortenFname: produces a TOS-friendly
// 8.3 short name from a (possibly long, mixed-case, dirty) FatFs name.
// Up to 8 chars before '.', up to 3 after; if base too long, suffix
// "~1" before truncating; uppercase; strip everything that isn't an
// alphanumeric or one of the DOS-friendly punctuation characters.
static int __not_in_flash_func(isDosNameChar)(int c) {
  static const char allowed[] = "_!@#$%^&()+=-~`;'<,>.|[]{}";
  if (c >= '0' && c <= '9') return 1;
  if (c >= 'A' && c <= 'Z') return 1;
  if (c >= 'a' && c <= 'z') return 1;
  for (size_t i = 0; allowed[i]; i++) {
    if ((char)c == allowed[i]) return 1;
  }
  return 0;
}

static void __not_in_flash_func(normalizeShort83)(const char *src, char out[14]) {
  // Filter + upper-case in one pass.
  char filtered[14] = {0};
  size_t fi = 0;
  for (size_t i = 0; src[i] && fi < 13; i++) {
    int c = (unsigned char)src[i];
    if (isDosNameChar(c)) {
      filtered[fi++] = (char)toupper(c);
    }
  }
  filtered[fi] = '\0';

  // Split on the LAST '.' (FAT 8.3 convention).
  char base[9] = {0};
  char ext[4] = {0};
  const char *dot = strrchr(filtered, '.');
  size_t baseLen = (dot && dot != filtered) ? (size_t)(dot - filtered)
                                            : strlen(filtered);
  if (baseLen > 8) {
    // Long base — truncate to 6 chars + "~1".
    memcpy(base, filtered, 6);
    base[6] = '~';
    base[7] = '1';
    base[8] = '\0';
  } else {
    memcpy(base, filtered, baseLen);
    base[baseLen] = '\0';
  }
  if (dot && dot != filtered) {
    size_t extLen = strlen(dot + 1);
    if (extLen > 3) extLen = 3;
    memcpy(ext, dot + 1, extLen);
    ext[extLen] = '\0';
  }

  if (ext[0]) {
    snprintf(out, 14, "%s.%s", base, ext);
  } else {
    snprintf(out, 14, "%s", base);
  }
}

static void __not_in_flash_func(handleFsfirstCall)(uint16_t *payload) {
  // Match md-drives-emulator's payload-walk: 1 PARAM32 + 2 NEXT32_PARAM32
  // + 1 NEXT32 advances `payload` to the start of the pattern buffer.
  uint32_t dtaAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);
  uint32_t attribs = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
  // d5 used to carry the ST address of the file specification, which only
  // ever reached a trace: the string itself comes in the buffer. It says
  // who is searching instead, so the search can be released when that
  // process ends.
  uint32_t searchOwner = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
  TPROTO_NEXT32_PAYLOAD_PTR(payload);

  char atariSpec[192] = {0};
  if (!readPayloadAtariPath(payload, atariSpec, sizeof(atariSpec))) {
    clearDtaFound((uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }
  DPRINTF("GEMDRIVE Fsfirst: dtaAddr=0x%08lX attribs=0x%lX spec='%s'\n",
          (unsigned long)dtaAddr, (unsigned long)attribs, atariSpec);

  char atariDir[192] = {0};
  char pattern[16] = {0};
  size_t stemLen = splitDirAndPattern(atariSpec, atariDir, sizeof(atariDir),
                                      pattern, sizeof(pattern));

  char sdDir[256] = {0};
  if (!getLocalFullPathname(atariDir[0] ? atariDir : "", sdDir, sizeof(sdDir))) {
    clearDtaFound((uint16_t)-34);  // EPTHNF: too long, not cut
    return;
  }

  size_t dirLen = strlen(sdDir);
  while (dirLen > 1 && (sdDir[dirLen - 1] == '/' || sdDir[dirLen - 1] == '\\')) {
    sdDir[--dirLen] = '\0';
  }

  GemDtaSlot *slot = allocDtaSlot(dtaAddr);
  if (slot == NULL) {
    DPRINTF("GEMDRIVE Fsfirst: DTA table full\n");
    clearDtaFound(0xFFFF);
    return;
  }
  strncpy(slot->pattern, pattern, sizeof(slot->pattern) - 1);
  slot->attribs = (uint8_t)attribs;
  slot->stemLen = (uint8_t)stemLen;
  slot->owner = searchOwner;
  strncpy(slot->sdDir, sdDir, sizeof(slot->sdDir) - 1);

  // f_findfirst stores the pattern as a POINTER in slot->dir.pat (it
  // does not copy). Subsequent f_findnext calls read that pointer, so
  // the pattern memory must outlive this handler. Pass slot->pattern
  // (lives in the static dtaTable) — passing the stack-local `pattern`
  // gives us only the first hit and garbage after that.
  FILINFO info;
  FRESULT res = f_findfirst(&slot->dir, &info, sdDir, slot->pattern);
  sdcard_noteResult(res);
  if (res == FR_OK) {
    slot->hasDir = true;
  }
  if (res == FR_OK && info.fname[0]) {
    res = advancePastFiltered(&slot->dir, &info, slot->attribs, slot->stemLen);
  }
  if (res != FR_OK || info.fname[0] == '\0') {
    DPRINTF("GEMDRIVE Fsfirst: '%s' '%s' -> no match (fr=%d)\n", sdDir,
            pattern, (int)res);
    releaseDtaSlot(dtaAddr);
    // Match md-drives-emulator: EPTHNF (-34) when path doesn't exist,
    // EFILNF (-33) when path exists but no entries match. A full lock table
    // or heap is neither -- it is out of handles or memory.
    uint16_t err = (uint16_t)gemdosResourceError(
        res, (res == FR_NO_PATH) ? -34 : -33);  // EPTHNF : EFILNF
    clearDtaFound(err);
    return;
  }
  DPRINTF("GEMDRIVE Fsfirst: '%s' '%s' -> %s\n", sdDir, pattern, info.fname);
  writeDtaFromFilinfo(&info);
}

static void __not_in_flash_func(handleFsnextCall)(uint16_t *payload) {
  uint32_t dtaAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);
  GemDtaSlot *slot = findDtaSlot(dtaAddr);
  if (slot == NULL) {
    DPRINTF("GEMDRIVE Fsnext: dtaAddr=0x%08lX not in table\n",
            (unsigned long)dtaAddr);
    clearDtaFound(0xFFCF);  // GEMDOS_ENMFIL (-49), as TOS ends a search
    return;
  }
  FILINFO info;
  FRESULT res = f_findnext(&slot->dir, &info);
  sdcard_noteResult(res);
  if (res == FR_OK && info.fname[0]) {
    res = advancePastFiltered(&slot->dir, &info, slot->attribs, slot->stemLen);
  }
  if (res != FR_OK || info.fname[0] == '\0') {
    DPRINTF("GEMDRIVE Fsnext: '%s' -> end (fr=%d)\n", slot->sdDir, (int)res);
    releaseDtaSlot(dtaAddr);
    // A FatFs failure is not the end of the listing: report the resource
    // error rather than cutting the listing short silently. The end itself
    // is GEMDOS_ENMFIL (-49), as TOS ends a search.
    clearDtaFound((uint16_t)gemdosResourceError(res, -49));
    return;
  }
  DPRINTF("GEMDRIVE Fsnext: '%s' -> %s\n", slot->sdDir, info.fname);
  writeDtaFromFilinfo(&info);
}

static void __not_in_flash_func(handleDtaReleaseCall)(uint16_t *payload) {
  uint32_t dtaAddr = TPROTO_GET_PAYLOAD_PARAM32(payload);
  releaseDtaSlot(dtaAddr);
}

// ---------------------------------------------------------------------------
// Dispatcher
// ---------------------------------------------------------------------------

void __not_in_flash_func(gemdrive_command_cb)(TransmissionProtocol *protocol,
                                              uint16_t *payload) {
  if ((protocol->command_id & 0xFF00u) == GEMDRIVE_APP) {
    health_setPhase(HEALTH_PHASE_GEMDRIVE);
  }
  switch (protocol->command_id) {
    case GEMDRIVE_CMD_SAVE_VECTORS:
      handleSaveVectors(payload);
      return;
    case GEMDRIVE_CMD_RESET_GEM:
      handleResetGem();
      return;
    case GEMDRIVE_CMD_REENTRY_LOCK:
      handleReentryLock();
      return;
    case GEMDRIVE_CMD_REENTRY_UNLOCK:
      handleReentryUnlock();
      return;
    case GEMDRIVE_CMD_DFREE_CALL:
      handleDfreeCall();
      return;
    case GEMDRIVE_CMD_DGETPATH_CALL:
      handleDgetpathCall();
      return;
    case GEMDRIVE_CMD_DSETPATH_CALL:
      handleDsetpathCall(payload);
      return;
    case GEMDRIVE_CMD_DCREATE_CALL:
      handleDcreateCall(payload);
      return;
    case GEMDRIVE_CMD_DDELETE_CALL:
      handleDdeleteCall(payload);
      return;
    case GEMDRIVE_CMD_FCREATE_CALL:
      handleFcreateCall(payload);
      return;
    case GEMDRIVE_CMD_FDELETE_CALL:
      handleFdeleteCall(payload);
      return;
    case GEMDRIVE_CMD_FATTRIB_CALL:
      handleFattribCall(payload);
      return;
    case GEMDRIVE_CMD_FRENAME_CALL:
      handleFrenameCall(payload);
      return;
    case GEMDRIVE_CMD_WRITE_BUFF_CALL:
      handleWriteBuffCall(payload);
      return;
    case GEMDRIVE_CMD_FDATETIME_CALL:
      handleFdatetimeCall(payload);
      return;
    case GEMDRIVE_CMD_FSETDTA_CALL:
      handleFsetdtaCall(payload);
      return;
    case GEMDRIVE_CMD_DTA_EXIST_CALL:
      handleDtaExistCall(payload);
      return;
    case GEMDRIVE_CMD_PEXEC_CALL:
      handlePexecCall(payload);
      return;
    case GEMDRIVE_CMD_SAVE_EXEC_HEADER:
      handleSaveExecHeader(payload);
      return;
    case GEMDRIVE_CMD_SAVE_BASEPAGE:
      handleSaveBasepage(payload);
      return;
    case GEMDRIVE_CMD_FOPEN_CALL:
      handleFopenCall(payload);
      return;
    case GEMDRIVE_CMD_FCLOSE_CALL:
      handleFcloseCall(payload);
      return;
    case GEMDRIVE_CMD_PTERM_CALL:
      handlePtermCall(payload);
      return;
    case GEMDRIVE_CMD_FFORCE_CALL:
      handleFforceCall(payload);
      return;
    case GEMDRIVE_CMD_FSEEK_CALL:
      handleFseekCall(payload);
      return;
    case GEMDRIVE_CMD_READ_BUFF_CALL:
      handleReadBuffCall(payload);
      return;
    case GEMDRIVE_CMD_FSFIRST_CALL:
      handleFsfirstCall(payload);
      return;
    case GEMDRIVE_CMD_FSNEXT_CALL:
      handleFsnextCall(payload);
      return;
    case GEMDRIVE_CMD_DTA_RELEASE_CALL:
      handleDtaReleaseCall(payload);
      return;
    case GEMDRIVE_CMD_VERIFY_MEMTOP: {
      uint32_t observed = TPROTO_GET_PAYLOAD_PARAM32(payload);
      DPRINTF(
          "GEMDRIVE VERIFY_MEMTOP: [G]EMDRIVE path read 0x%08lX from $436\n",
          (unsigned long)observed);
      return;
    }
    case GEMDRIVE_CMD_TOS: {
      uint32_t versionConf = TPROTO_GET_PAYLOAD_PARAM32(payload);
      gemdriveTosDate = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
      gemdriveTosVersion = (uint16_t)(versionConf >> 16);
      gemdriveTosConf = (uint16_t)versionConf;
      gemdriveTosKnown = true;
      DPRINTF("GEMDRIVE TOS: version %X.%02X, date %08lX, country %u, %s\n",
              (unsigned)(gemdriveTosVersion >> 8), (unsigned)(gemdriveTosVersion & 0xFF),
              (unsigned long)gemdriveTosDate, (unsigned)(gemdriveTosConf >> 1),
              (gemdriveTosConf & 1u) ? "PAL" : "NTSC");
      return;
    }
    case GEMDRIVE_CMD_HELLO:
      break;
    default:
      return;
  }

  // ---- HELLO ----
  // Payload (12 bytes, m68k publishes via gemdrive_handshake):
  //   [0..3]  screen_base   — XBIOS Logbase
  //   [4..7]  phystop       — TOS-reported _phystop ($42E)
  //   [8..11] total_ram_kb  — decoded from MMU bank-config nibble at
  //                           $FFFF8001; 0 = unrecognised silicon
  //   [12..15] _MCH         — the machine cookie; 0 without a cookie jar
  uint32_t screenBase   = TPROTO_GET_PAYLOAD_PARAM32(payload);
  uint32_t phystop      = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
  uint32_t totalRamKb   = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);
  uint32_t machine      = TPROTO_GET_NEXT32_PAYLOAD_PARAM32(payload);

  // GEMDRIVE, the Runner's hook and DEVOPS.ACC switch a Mega STE's cache
  // off while they talk to the cartridge, and must not touch the register
  // on any other machine.
  SET_SHARED_VAR(CHANDLER_HARDWARE_TYPE, machine, sharedBaseAddress(),
                 CHANDLER_SHARED_VARIABLES_OFFSET);

  // HELLO comes once per ST boot. Nothing the previous session opened can
  // still be in use, and a program that crashed never closed its files:
  // left alone, the 8-slot table filled across resets until GEM could not
  // even open the accessories.
  handleResetGem();

  // Cache phystop + screenmem + mismatch flag for the menu render.
  // screenmem is just the screen_base value from XBIOS Logbase (same
  // as _v_bas_ad at $44E). The mismatch flag fires only when the
  // silicon reading is recognisable AND it disagrees with what TOS
  // reports.
  //
  // The MMU has one value for a second bank of 128 KB and for no second
  // bank, and the ST sends it as 128 KB. When TOS's RAM ends where the first
  // bank does, there is no second one: a 512 KB ST sends 640, a 2 MB one 2176.
  if ((totalRamKb == 512 + 128 || totalRamKb == 2048 + 128) &&
      phystop == ((totalRamKb - 128) << 10)) {
    totalRamKb -= 128;
  }
  // The register is the ST's. On a TT ($0002xxxx) and a Falcon ($0003xxxx) it
  // does not give the size (a Falcon with 14 MB read as unknown): the ST RAM is
  // what TOS says, with nothing to check it against.
  if ((machine >> 16) == 2 || (machine >> 16) == 3) totalRamKb = phystop >> 10;
  gemdrivePhystop = phystop;
  gemdriveScreenmem = screenBase;
  gemdriveMachine = machine;
  gemdriveTotalRamKb = totalRamKb;
  gemdriveTosKnown = false;
  gemdrivePhystopMismatch =
      (totalRamKb != 0) &&
      (phystop != ((uint32_t)totalRamKb << 10));
  gemdriveHelloLanded = true;

  bool enabled = aconfigBool(ACONFIG_PARAM_GEMDRIVE_ENABLED, true);
  if (!enabled) {
    DPRINTF("GEMDRIVE disabled via aconfig; HELLO ignored.\n");
    return;
  }

  DPRINTF(
      "GEMDRIVE HELLO: screen_base=0x%08lX phystop=0x%08lX "
      "total_ram=%lu KB (%s) _MCH=0x%08lX\n",
      (unsigned long)screenBase, (unsigned long)phystop,
      (unsigned long)totalRamKb,
      gemdrivePhystopMismatch ? "MISMATCH" :
        (totalRamKb == 0 ? "unrecognised" : "ok"),
      (unsigned long)machine);
  gemdrive_publishSettings();

  // GEMDRIVE HELLO is the unambiguous "ST cold-booted" signal — the
  // m68k only sends it from gemdrive_init at CA_INIT bit 27. Notify
  // emul.c so it can re-fire DISPLAY_COMMAND_START_RUNNER when the
  // user pressed the ST's physical reset button (which never goes
  // through handle_runner_reset and would otherwise leave the m68k
  // stuck in the print loop with no relaunch ticker scheduled).
  emul_onGemdriveHello();
}

void __not_in_flash_func(gemdrive_init)(void) {
  for (int i = 0; i < GEMDRIVE_MAX_OPEN_FILES; i++) fileTable[i].inUse = false;
  for (int i = 0; i < GEMDRIVE_MAX_DTAS; i++) dtaTable[i].inUse = false;
  // Outside the firmware image the window is not initialized.
  unforceHandles(0, 0);
  chandler_addCB(gemdrive_command_cb);
  DPRINTF("GEMDRIVE callback registered.\n");
}

void __not_in_flash_func(gemdrive_publishSettings)(void) {
  if (!gemdriveHelloLanded) return;
  if (!aconfigBool(ACONFIG_PARAM_GEMDRIVE_ENABLED, true)) return;

  uint32_t relocOverride = aconfigInt(ACONFIG_PARAM_GEMDRIVE_RELOC_ADDR);
  uint32_t memtopOverride = aconfigInt(ACONFIG_PARAM_DEVOPS_MEMTOP);
  uint32_t defaultReloc = gemdriveScreenmem - GEMDRIVE_DEFAULT_OFFSET_BYTES;
  // Below 1 MB a program has lowered _phystop, and there is no room for it.
  if (gemdrive_isFalcon() && gemdrivePhystop >= 0x100000u &&
      !aconfigBool(ACONFIG_PARAM_GEMDRIVE_UNDER_SCREEN, false)) {
    defaultReloc = gemdrivePhystop - GEMDRIVE_FALCON_SCREEN_BYTES -
                   GEMDRIVE_DEFAULT_OFFSET_BYTES;
  }
  uint32_t effectiveReloc = (relocOverride != 0) ? relocOverride : defaultReloc;
  uint32_t effectiveMemtop =
      (memtopOverride != 0) ? memtopOverride : effectiveReloc;
  effectiveReloc &= ~0x3u;
  effectiveMemtop &= ~0x3u;

  uintptr_t base = sharedBaseAddress();
  SET_SHARED_VAR(GEMDRIVE_SVAR_RELOC_ADDR, effectiveReloc, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);
  SET_SHARED_VAR(GEMDRIVE_SVAR_MEMTOP, effectiveMemtop, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);

  // Publish the Advanced Runner hook vector address resolved from
  // aconfig. m68k's runner_post_reloc reads this slot and writes
  // adv_hook_handler into the chosen vector. "vbl" ($70) is the
  // default; "etv_timer" ($400) is the opt-in alternative.
  // Anything else (corrupted setting) falls back to VBL.
  const char *advHookCfg =
      aconfigString(ACONFIG_PARAM_ADV_HOOK_VECTOR, "vbl");
  uint32_t advHookAddr =
      (strcmp(advHookCfg, "etv_timer") == 0) ? 0x400u : 0x70u;
  SET_SHARED_VAR(RUNNER_SVAR_ADV_HOOK_VECTOR, advHookAddr, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);

  char letter = resolveDriveLetter();
  uint8_t driveNumber = (uint8_t)(letter - 'A');
  gemdriveVectors.drive_letter = letter;
  gemdriveVectors.drive_number = driveNumber;
  publishDriveAndReentry(driveNumber, letter);

  DPRINTF(
      "GEMDRIVE settings: reloc=0x%08lX (%s), memtop=0x%08lX (%s), "
      "drive=%c (#%u)\n",
      (unsigned long)effectiveReloc,
      (relocOverride != 0) ? "override" : "auto",
      (unsigned long)effectiveMemtop,
      (memtopOverride != 0) ? "override" : "auto",
      letter, (unsigned)driveNumber);
}

bool __not_in_flash_func(gemdrive_getPhystop)(uint32_t *out_phystop, bool *out_mismatch) {
  if (!gemdriveHelloLanded) return false;
  if (out_phystop != NULL) *out_phystop = gemdrivePhystop;
  if (out_mismatch != NULL) *out_mismatch = gemdrivePhystopMismatch;
  return true;
}

bool gemdrive_getMachine(gemdrive_machine_t *out) {
  memset(out, 0, sizeof(*out));
  out->checkedIn = gemdriveHelloLanded;
  if (!gemdriveHelloLanded) return false;
  out->machine = gemdriveMachine;
  out->phystop = gemdrivePhystop;
  out->totalRamKb = gemdriveTotalRamKb;
  out->phystopMismatch = gemdrivePhystopMismatch;
  out->screenBase = gemdriveScreenmem;
  out->tosKnown = gemdriveTosKnown;
  if (gemdriveTosKnown) {
    out->tosVersion = gemdriveTosVersion;
    out->tosConf = gemdriveTosConf;
    out->tosDate = gemdriveTosDate;
  }
  return true;
}

bool gemdrive_isFalcon(void) {
  return gemdriveHelloLanded && (gemdriveMachine >> 16) == 3;
}

bool __not_in_flash_func(gemdrive_getScreenmem)(uint32_t *out_screenmem) {
  if (!gemdriveHelloLanded) return false;
  if (out_screenmem != NULL) *out_screenmem = gemdriveScreenmem;
  return true;
}
