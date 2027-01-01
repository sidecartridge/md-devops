/**
 * File: gemdrive.h
 * Description: GEMDRIVE — relocation handshake + GEMDOS hooks.
 */

#ifndef GEMDRIVE_H
#define GEMDRIVE_H

#include "chandler.h"
#include "tprotocol.h"

// Wire-format identifiers, kept identical to md-drives-emulator so the
// m68k↔RP protocol matches once full GEMDOS hooks land.
#define GEMDRIVE_APP 0x0400  // APP_GEMDRVEMUL — MSB of the 16-bit cmd id

// CMD_GEMDRIVE_HELLO is new in this app. $50 is unused in the
// source's allocation table.
#define GEMDRIVE_CMD_HELLO (0x50 + GEMDRIVE_APP)
// Right after HELLO: d3 = os_version << 16 | os_conf, d4 = os_date, from the
// OS header of the TOS that booted.
#define GEMDRIVE_CMD_TOS (0x51 + GEMDRIVE_APP)

// Diagnostic: m68k sends what it observes at $436 immediately after
// patching _memtop. The RP logs it so we can confirm the write landed
// (e.g. that we're not silently writing to the wrong address).
#define GEMDRIVE_CMD_VERIFY_MEMTOP (0x52 + GEMDRIVE_APP)

// Wire-format identical to md-drives-emulator. RESET_GEM clears any
// per-session state held by the RP. SAVE_VECTORS records the previous
// GEMDOS handler address and the blob's old_handler cell address; the
// RP uses both to verify the install ran and to chain back to the
// original handler when the RP itself simulates a GEMDOS call.
#define GEMDRIVE_CMD_RESET_GEM (0x00 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_SAVE_VECTORS (0x01 + GEMDRIVE_APP)

// Wire format kept identical to md-drives-emulator.
#define GEMDRIVE_CMD_REENTRY_LOCK (0x03 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_REENTRY_UNLOCK (0x04 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DFREE_CALL (0x36 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DCREATE_CALL (0x39 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DDELETE_CALL (0x3A + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DSETPATH_CALL (0x3B + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FCREATE_CALL (0x3C + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FOPEN_CALL (0x3D + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FCLOSE_CALL (0x3E + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FDELETE_CALL (0x41 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FSEEK_CALL (0x42 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FATTRIB_CALL (0x43 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DGETPATH_CALL (0x47 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FFORCE_CALL (0x46 + GEMDRIVE_APP)  // Fforce of a standard handle
#define GEMDRIVE_CMD_PEXEC_CALL (0x4B + GEMDRIVE_APP)
#define GEMDRIVE_CMD_PTERM_CALL (0x4C + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FSETDTA_CALL (0x1A + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FSFIRST_CALL (0x4E + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FSNEXT_CALL (0x4F + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FRENAME_CALL (0x56 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_FDATETIME_CALL (0x57 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_READ_BUFF_CALL (0x81 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_SAVE_BASEPAGE (0x83 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_SAVE_EXEC_HEADER (0x84 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_WRITE_BUFF_CALL (0x88 + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DTA_EXIST_CALL (0x8A + GEMDRIVE_APP)
#define GEMDRIVE_CMD_DTA_RELEASE_CALL (0x8B + GEMDRIVE_APP)

// Indexed shared variable slots written by gemdrive_command_cb. Slots
// 0..2 are framework (chandler.h: HARDWARE_TYPE / SVERSION / BUFFER_TYPE),
// 3..9 reserved.
#define GEMDRIVE_SVAR_RELOC_ADDR 10
#define GEMDRIVE_SVAR_MEMTOP 11
#define GEMDRIVE_SVAR_DRIVE_NUMBER 12  // 0=A, 1=B, 2=C, ...
#define GEMDRIVE_SVAR_DRIVE_LETTER 13  // letter in low byte; m68k reads at slot+3
#define GEMDRIVE_SVAR_REENTRY_TRAP 14  // 0=unlocked, non-zero=locked
#define GEMDRIVE_SVAR_FIRST_FILE_DESCRIPTOR 15  // base file handle (Phase 2)

// Per-handler scratch state lives in the cartridge APP_FREE region
// (currently $FA2B00+; CHANDLER_APP_FREE_OFFSET in chandler.h is the
// authoritative offset within the shared region) so the m68k can read
// it via absolute addressing without burning shared-variable slots.
// Offsets below are relative to the APP_FREE base.
#define GEMDRIVE_DEFAULT_PATH_OFFSET 0x000
#define GEMDRIVE_DEFAULT_PATH_LEN 128
#define GEMDRIVE_DFREE_STATUS_OFFSET 0x080
#define GEMDRIVE_DFREE_STRUCT_OFFSET 0x084  // 16 bytes (4 × u32)

// Phase 2 state extending APP_FREE.
#define GEMDRIVE_SET_DPATH_STATUS_OFFSET 0x090  // 4 bytes
#define GEMDRIVE_FOPEN_HANDLE_OFFSET 0x094     // 4 bytes (signed: handle / err)
#define GEMDRIVE_FCLOSE_STATUS_OFFSET 0x098    // 4 bytes
#define GEMDRIVE_FSEEK_STATUS_OFFSET 0x09C     // 4 bytes (new abs pos / err)
#define GEMDRIVE_READ_BYTES_OFFSET 0x0A0       // 4 bytes (signed: count / err)
#define GEMDRIVE_READ_BUFFER_OFFSET 0x0A4      // 4096 bytes
#define GEMDRIVE_READ_BUFFER_SIZE 4096
#define GEMDRIVE_DTA_F_FOUND_OFFSET 0x10A4     // 4 bytes (0 = found)
#define GEMDRIVE_DTA_TRANSFER_OFFSET 0x10A8    // 44 bytes (DTA_SIZE)
#define GEMDRIVE_DTA_TRANSFER_SIZE 44
// Written into the DTA GEMDRIVE fills, at offset 2 (inside the area TOS uses
// for the search pattern, where no file name can produce these bytes). It is
// what tells an Fsnext apart from a TOS search: TOS keeps "directory position |
// drive" at offset 12, which a TOS search on a drive with our number, at
// position 0, would leave looking exactly like the drive number GEMDRIVE used
// to write there.
#define GEMDRIVE_DTA_MAGIC 0xAA555344u
#define GEMDRIVE_DTA_MAGIC_OFFSET 2

// Write-side state. All status words are signed GEMDOS error codes
// (0 = ok, negative = error). FCREATE_HANDLE returns a new file handle
// in the GEMDRIVE range or a negative error.
#define GEMDRIVE_DCREATE_STATUS_OFFSET 0x10D8   // 4 bytes
#define GEMDRIVE_DDELETE_STATUS_OFFSET 0x10DC   // 4 bytes
#define GEMDRIVE_FCREATE_HANDLE_OFFSET 0x10E0   // 4 bytes (handle / err)
#define GEMDRIVE_FDELETE_STATUS_OFFSET 0x10E4   // 4 bytes
#define GEMDRIVE_FATTRIB_STATUS_OFFSET 0x10E8   // 4 bytes (new attrib / err)
#define GEMDRIVE_FRENAME_STATUS_OFFSET 0x10EC   // 4 bytes
#define GEMDRIVE_WRITE_BYTES_OFFSET 0x10F0      // 4 bytes (bytes written)
#define GEMDRIVE_WRITE_BUFFER_OFFSET 0x10F4     // 1024 bytes
#define GEMDRIVE_WRITE_BUFFER_SIZE 1024

#if defined(_DEBUG) && (_DEBUG != 0)
/**
 * @brief Debug-only: stall the answer to the next `chunks` write chunks.
 *
 * The data is committed first, so this reproduces a lost answer rather than a
 * lost write.
 */
void gemdrive_setWriteStall(uint16_t chunks, uint16_t deciseconds);
#endif
// Report a write that took longer than this (debug builds only): the ST waits
// about 300 ms for its answer before retrying the chunk.
#define GEMDRIVE_SLOW_WRITE_US 20000

// Pexec / DTA state.
#define GEMDRIVE_PEXEC_MODE_OFFSET 0x14F4       // 4 bytes (mode word at +2)
#define GEMDRIVE_PEXEC_STACK_ADDR_OFFSET 0x14F8 // 4 bytes
#define GEMDRIVE_PEXEC_FNAME_OFFSET 0x14FC      // 4 bytes
#define GEMDRIVE_PEXEC_CMDLINE_OFFSET 0x1500    // 4 bytes
#define GEMDRIVE_PEXEC_ENVSTR_OFFSET 0x1504     // 4 bytes
// EXEC_HEADER is 28 bytes; EXEC_PD is the FULL 256-byte basepage that
// m68k ships via CMD_SAVE_BASEPAGE. Order matters — putting EXEC_PD
// FIRST and only 4 bytes overlapped EXEC_HEADER and silently corrupted
// the saved tsize/dsize/ssize. Keep EXEC_PD last so basepage memcpys
// can't trample anything sitting after it.
#define GEMDRIVE_EXEC_HEADER_OFFSET 0x150C      // 32 bytes (PRG header)
#define GEMDRIVE_DTA_EXIST_OFFSET 0x152C        // 4 bytes
#define GEMDRIVE_DTA_RELEASE_OFFSET 0x1530      // 4 bytes
#define GEMDRIVE_EXEC_PD_OFFSET 0x1534          // 256 bytes (basepage)
// The three Fdatime fields lie inside EXEC_PD ($1620-$162B of $1534-$1633),
// on the basepage's command line ($EC-$F7). Harmless: the m68k reads only the
// basepage's first 32 bytes back from here (the TPA, text, data and BSS
// fields), which Fdatime never reaches. Moving them would change a layout
// gemdrive.s mirrors, for nothing.
#define GEMDRIVE_FDATETIME_DATE_OFFSET 0x1620   // 4 bytes (DOS date)
#define GEMDRIVE_FDATETIME_TIME_OFFSET 0x1624   // 4 bytes (DOS time)
#define GEMDRIVE_FDATETIME_STATUS_OFFSET 0x1628 // 4 bytes
#define GEMDRIVE_FFORCE_STATUS_OFFSET 0x1634    // 4 bytes, after EXEC_PD
// Standard handles (0-5) forced onto GEMDRIVE files with Fforce: per standard
// handle, the GEMDRIVE handle (0 = not forced) and the basepage of the process
// that forced it. The ST reads it to route Fread/Fwrite/Fseek on a standard
// handle without asking the RP.
#define GEMDRIVE_FORCED_OFFSET 0x1638           // 6 x 8 bytes
#define GEMDRIVE_FORCED_COUNT 6

// File-handle window. Anything ≥ FIRST_FD belongs to GEMDRIVE; below
// passes through to the original GEMDOS handler. Published in shared
// var slot 15 so the m68k's detect_emulated_file_handler macro can
// compare against it.
#define GEMDRIVE_FIRST_FD 64
#define GEMDRIVE_MAX_OPEN_FILES 8
// Source uses a malloc'd linked list (uncapped); we approximate with a
// fixed table + LRU eviction. 16 covers typical desktop sub-folder
// browsing, where the desktop holds 5–10 live DTAs while drilling.
#define GEMDRIVE_MAX_DTAS 16

// The default reloc / memtop = screen_base - GEMDRIVE_DEFAULT_OFFSET_BYTES.
// Sized so that BOTH relocated blobs fit inside the protected region
// [screen_base - 16 KB, screen_base): GEMDRIVE_BLOB ($1400 = 5 KB) is
// pinned at the bottom of this region, and RUNNER_BLOB ($C00 = 3 KB)
// is placed above it via runner.s' RUNNER_ABOVE_GEMDRIVE_OFFSET. With
// 16 KB total the layout is (on a Falcon, and with an address from [R], the same
// from another place: see GEMDRIVE_FALCON_SCREEN_BYTES):
//
//   screen_base − 16 KB ($4000)  GEMDRIVE_BLOB  (5 KB)
//   screen_base − 11 KB ($2C00)  end of GEMDRIVE_BLOB; $400 gap, whose last
//                                word is the Runner's hold byte (runner.s)
//   screen_base − 10 KB ($2800)  RUNNER_BLOB    (3 KB)
//   screen_base −  7 KB ($1C00)  end of RUNNER_BLOB; the [U] Runner's own
//                                stack, growing down from screen_base − 4 KB
//   screen_base −  4 KB ($1000) .. screen_base — GEMDRIVE's own stack,
//                                growing down from screen_base (gemdrive.s)
//
// User-facing label in the setup menu is "auto (screen-16KB)".
#define GEMDRIVE_DEFAULT_OFFSET_BYTES 0x4000

// A Falcon's TOS gives each mode a screen of its own size, at the top of the ST
// RAM, and needs the memory under the present one free for it: with the 16 KB
// there, it refuses every change. So there they go below the largest screen,
// 768 x 480 in true colour. TOS keeps 256 bytes above it; 4 KB are allowed.
#define GEMDRIVE_FALCON_SCREEN_BYTES (768 * 480 * 2 + 0x1000)

// Initialize GEMDRIVE module: register the command callback. Must be
// called after chandler_init() and before the m68k cartridge issues
// CMD_GEMDRIVE_HELLO.
void gemdrive_init(void);

// chandler callback. Public so emul.c can register it via chandler_addCB.
void gemdrive_command_cb(TransmissionProtocol *protocol, uint16_t *payload);

// Publish the settings the m68k reads when the user picks a mode: the
// reloc and memtop it installs GEMDRIVE at, the Advanced Runner hook
// vector and the drive. HELLO publishes them before the menu paints, so
// a menu command that changes one must call this too, or [G] and [U]
// use the value from boot. Does nothing until HELLO has landed, or
// while GEMDRIVE is disabled.
void gemdrive_publishSettings(void);

// Read the cached phystop value from the most recent GEMDRIVE_CMD_HELLO.
// Returns false if no HELLO has landed yet (handshake hasn't completed —
// happens for a sub-millisecond window at boot). When true, *out_phystop
// holds the TOS-reported _phystop ($42E) value and *out_mismatch is true
// iff TOS' phystop disagrees with the silicon's MMU bank-config reading
// (a sign that a reset-resistant program lowered phystop and survived
// warm reset; the user must power-cycle to recover).
//
// out_phystop / out_mismatch may be NULL if the caller is interested
// only in whether HELLO has landed.
bool gemdrive_getPhystop(uint32_t *out_phystop, bool *out_mismatch);

// Read the cached screenmem (logical screen base) value from the most
// recent CMD_GEMDRIVE_HELLO. Same as XBIOS Logbase / _v_bas_ad ($44E)
// at HELLO time. Returns false if no HELLO has landed yet.
bool gemdrive_getScreenmem(uint32_t *out_screenmem);

// What the ST told the cartridge about itself since the RP booted.
typedef struct {
  bool checkedIn;        // HELLO landed: everything below but the TOS fields
  uint32_t machine;      // the _MCH cookie; 0 also without a cookie jar
  uint32_t phystop;      // _phystop ($42E)
  uint32_t totalRamKb;   // from the MMU's bank configuration; 0 = unknown
  bool phystopMismatch;  // phystop disagrees with the MMU
  uint32_t screenBase;   // XBIOS Logbase
  bool tosKnown;         // GEMDRIVE_CMD_TOS landed after that HELLO
  uint16_t tosVersion;   // os_version, e.g. 0x0104
  uint16_t tosConf;      // os_conf: country * 2 + PAL (bit 0)
  uint32_t tosDate;      // os_date, BCD 0xMMDDYYYY
} gemdrive_machine_t;

// Fills *out (always) and returns out->checkedIn.
bool gemdrive_getMachine(gemdrive_machine_t *out);

// Whether the ST that checked in is a Falcon.
bool gemdrive_isFalcon(void);

#endif  // GEMDRIVE_H
