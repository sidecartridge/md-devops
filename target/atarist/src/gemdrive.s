; SidecarTridge Multi-device GEMDRIVE — Atari ST module
; (C) 2026 by Diego Parrilla
; License: GPL v3
;
; Cartridge image places this module at offset $0800 (GEMDRIVE_BLOB =
; $FA0800) via target/atarist/src/devops.ld; main.s reaches it through
; `rom_function: jmp GEMDRIVE_BLOB+4` for the diagnostic entry, and via
; `jsr (relocated_addr)` from gemdrive_install for the install entry.
;
; This blob is copied byte-for-byte to a runtime-chosen RAM address by
; main.s's gemdrive_install. Therefore: use only PC-relative addressing
; for any reference inside this file (lea label(pc), bra, bsr, etc.).
;
; The shared protocol functions (send_sync_command_to_sidecart and
; send_sync_write_command_to_sidecart) are pulled in via
; `include "inc/sidecart_functions.s"` AT THE END of this file. That
; gives gemdrive.o its own private copy of the functions, located inside
; the relocated blob — they execute from RAM rather than cartridge ROM
; once the copy lands. The same pattern is used by every per-module .s
; file in md-drives-emulator (gemdrive.s / floppy.s / rtc.s / acsi.s).
; vasm doesn't export plain labels, so vlink doesn't see a duplicate
; with main.o's copy.

	section text

; --- Constants required by inc/sidecart_functions.s when it lands at
; the end of this file. Same values as main.s; defined here so the
; include can compile cleanly inside this assembly unit. Shared-block
; addresses are derived from CARTRIDGE_CODE_SIZE so a cap bump only
; touches one constant. ---
_dskbufp		equ $4C6
ROM4_ADDR		equ $FA0000
CARTRIDGE_CODE_SIZE	equ $2800
SHARED_BLOCK_ADDR	equ (ROM4_ADDR + CARTRIDGE_CODE_SIZE)	; $FA2800
RANDOM_TOKEN_ADDR	equ (SHARED_BLOCK_ADDR + 4)		; $FA2804
RANDOM_TOKEN_SEED_ADDR	equ (SHARED_BLOCK_ADDR + 8)		; $FA2808
RANDOM_TOKEN_POST_WAIT	equ $1
ROMCMD_START_ADDR	equ $FB0000
CMD_MAGIC_NUMBER	equ $ABCD
CMD_RETRIES_COUNT	equ 5
; The RP answers a command after it has done the work, and an SD write that
; allocates a cluster and updates the FAT can block for tens of milliseconds
; (70 ms measured on a 29 GB FAT32 card). $FFFF gave up far too early and the
; ST then retried the chunk, which the RP had already written. These are the
; values md-drives-emulator ships for the same protocol: about 800 ms.
COMMAND_TIMEOUT		equ $0006FFFF
COMMAND_WRITE_TIMEOUT	equ COMMAND_TIMEOUT

; --- Macros + GEMDOS sysvar / function constants. ---
	include	"inc/sidecart_macros.s"
	include	"inc/tos.s"

; --- TOS / XBIOS aliases used directly by this file ---
GEMDOS_Cconws		equ 9
GEMDOS_Dgetdrv		equ $19
VEC_GEMDOS		equ $21			; trap #1 vector slot in exception table
XBIOS_Setexc		equ 5
_drvbits		equ $4C2
GD_ZONE_SIZE		equ $4000		; the zone the blobs live in: RELOC_DANGER_ZONE_SIZE in main.s
GD_CACHE		equ 52			; on GEMDRIVE's stack, above d1-d7/a0-a5
GD_CALLER_SP		equ 54			; and above that, the caller's stack pointer
_bootdev		equ $446
_nflops			equ $4A6
_longframe		equ $59E
membot			equ $432
MCH_FALCON		equ 3			; the high word of a Falcon's _MCH cookie
; A page TOS calls at each reset, before it starts the hard disks: on a 512-byte
; boundary, the magic, its own address, the code, and a sum of all its words.
RESIDENT_MAGIC		equ $12123456
RESIDENT_SUM		equ $5678
RESIDENT_SIZE		equ 512
GD_BLOB_SIZE		equ $1400		; GEMDRIVE_BLOB_SIZE in main.s; $400 free after it

; --- GEMDRIVE wire format (kept identical to md-drives-emulator) ---
APP_GEMDRVEMUL		equ $0400
CMD_RESET_GEM		equ ($0 + APP_GEMDRVEMUL)
CMD_SAVE_VECTORS	equ ($1 + APP_GEMDRVEMUL)
CMD_REENTRY_LOCK	equ ($3 + APP_GEMDRVEMUL)
CMD_REENTRY_UNLOCK	equ ($4 + APP_GEMDRVEMUL)
CMD_FSETDTA_CALL	equ ($1A + APP_GEMDRVEMUL)
CMD_DFREE_CALL		equ ($36 + APP_GEMDRVEMUL)
CMD_DCREATE_CALL	equ ($39 + APP_GEMDRVEMUL)
CMD_DDELETE_CALL	equ ($3A + APP_GEMDRVEMUL)
CMD_DSETPATH_CALL	equ ($3B + APP_GEMDRVEMUL)
CMD_FCREATE_CALL	equ ($3C + APP_GEMDRVEMUL)
CMD_FOPEN_CALL		equ ($3D + APP_GEMDRVEMUL)
CMD_FCLOSE_CALL		equ ($3E + APP_GEMDRVEMUL)
CMD_FDELETE_CALL	equ ($41 + APP_GEMDRVEMUL)
CMD_FSEEK_CALL		equ ($42 + APP_GEMDRVEMUL)
CMD_FATTRIB_CALL	equ ($43 + APP_GEMDRVEMUL)
CMD_DGETPATH_CALL	equ ($47 + APP_GEMDRVEMUL)
CMD_FFORCE_CALL		equ ($46 + APP_GEMDRVEMUL)
CMD_PEXEC_CALL		equ ($4B + APP_GEMDRVEMUL)
CMD_PTERM_CALL		equ ($4C + APP_GEMDRVEMUL)
CMD_FSFIRST_CALL	equ ($4E + APP_GEMDRVEMUL)
CMD_FSNEXT_CALL		equ ($4F + APP_GEMDRVEMUL)
CMD_GEMDRIVE_VERIFY_MEMTOP	equ ($52 + APP_GEMDRVEMUL)
CMD_FRENAME_CALL	equ ($56 + APP_GEMDRVEMUL)
CMD_FDATETIME_CALL	equ ($57 + APP_GEMDRVEMUL)
CMD_READ_BUFF_CALL	equ ($81 + APP_GEMDRVEMUL)
CMD_SAVE_BASEPAGE	equ ($83 + APP_GEMDRVEMUL)
CMD_SAVE_EXEC_HEADER	equ ($84 + APP_GEMDRVEMUL)
CMD_WRITE_BUFF_CALL	equ ($88 + APP_GEMDRVEMUL)
CMD_DTA_EXIST_CALL	equ ($8A + APP_GEMDRVEMUL)
CMD_DTA_RELEASE_CALL	equ ($8B + APP_GEMDRVEMUL)

; --- GEMDOS function codes used internally ---
GEMDOS_Dsetdrv		equ $E
GEMDOS_Fgetdta		equ $2F
GEMDOS_Pexec		equ $4B
GEMDOS_Mfree		equ $49
GEMDOS_Sversion		equ $30

; --- Pexec mode codes ---
PE_LOAD_GO		equ 0
PE_LOAD			equ 3
PE_GO			equ 4
PE_CREATE_BASEPAGE	equ 5
PE_CREATE_WITH_FLAGS	equ 7	; the same, given the program's flags
PE_GO_AND_FREE		equ 6

PRG_STRUCT_SIZE		equ 28
PRG_MAGIC_NUMBER	equ $601A

; --- GEMDOS error codes ---
GEMDOS_EPLFMT		equ -66	; Invalid program load format
GEMDOS_ENSMEM		equ -39	; Insufficient memory
PRG_FLAGS		equ 22	; in the header: fastload, TT RAM for the program and its Mallocs
PRG_ABSFLAG		equ 26	; in the header: non-zero, the program is not relocated
BASEPAGE_ENV		equ $2C	; p_env, the environment Pexec mode 5 copied
GEMDOS_EIO_READ		equ -93
GEMDOS_EIO_WRITE	equ -92

; --- DTA layout ---
DTA_SIZE		equ 44
; Written by the RP into every DTA GEMDRIVE fills, at an offset TOS uses for the
; search pattern: it says the search is ours. The drive number TOS keeps at
; offset 12 cannot say it, a TOS search on a drive with our number at position 0
; leaves the same value there.
DTA_MAGIC		equ $AA555344
DTA_MAGIC_OFFSET	equ 2
BUFFER_READ_SIZE	equ 4096

; --- Shared region addresses (must match rp/src/include/gemdrive.h).
; ROM4_ADDR / SHARED_BLOCK_ADDR were defined at the top of this file
; for the inc/sidecart_functions.s include; reuse them here.
SHARED_VARIABLES		equ (SHARED_BLOCK_ADDR + $10)	; $FA2810
APP_FREE_ADDR			equ (SHARED_BLOCK_ADDR + $300)	; $FA2B00

SHARED_VAR_RELOC_ADDR		equ 10
SHARED_VAR_DRIVE_NUMBER		equ 12
SHARED_VAR_DRIVE_LETTER		equ 13
SHARED_VAR_REENTRY_TRAP		equ 14
SHARED_VAR_FIRST_FILE_DESCRIPTOR equ 15

GEMDRIVE_DEFAULT_PATH		equ APP_FREE_ADDR
GEMDRIVE_DEFAULT_PATH_LEN	equ 128
GEMDRIVE_DFREE_STATUS		equ (GEMDRIVE_DEFAULT_PATH + GEMDRIVE_DEFAULT_PATH_LEN)
GEMDRIVE_DFREE_STRUCT		equ (GEMDRIVE_DFREE_STATUS + 4)

; --- Phase 2 state region (offsets must match rp/src/include/gemdrive.h) ---
GEMDRIVE_SET_DPATH_STATUS	equ (APP_FREE_ADDR + $090)
GEMDRIVE_FOPEN_HANDLE		equ (APP_FREE_ADDR + $094)
GEMDRIVE_FCLOSE_STATUS		equ (APP_FREE_ADDR + $098)
GEMDRIVE_FSEEK_STATUS		equ (APP_FREE_ADDR + $09C)
GEMDRIVE_READ_BYTES		equ (APP_FREE_ADDR + $0A0)
GEMDRIVE_READ_BUFFER		equ (APP_FREE_ADDR + $0A4)
GEMDRIVE_DTA_F_FOUND		equ (APP_FREE_ADDR + $10A4)
GEMDRIVE_DTA_TRANSFER		equ (APP_FREE_ADDR + $10A8)
; --- Write-side state ---
GEMDRIVE_DCREATE_STATUS		equ (APP_FREE_ADDR + $10D8)
GEMDRIVE_DDELETE_STATUS		equ (APP_FREE_ADDR + $10DC)
GEMDRIVE_FCREATE_HANDLE		equ (APP_FREE_ADDR + $10E0)
GEMDRIVE_FDELETE_STATUS		equ (APP_FREE_ADDR + $10E4)
GEMDRIVE_FATTRIB_STATUS		equ (APP_FREE_ADDR + $10E8)
GEMDRIVE_FRENAME_STATUS		equ (APP_FREE_ADDR + $10EC)
GEMDRIVE_FDATETIME_DATE		equ (APP_FREE_ADDR + $1620)
GEMDRIVE_FDATETIME_TIME		equ (APP_FREE_ADDR + $1624)
GEMDRIVE_FDATETIME_STATUS	equ (APP_FREE_ADDR + $1628)
GEMDRIVE_WRITE_BYTES		equ (APP_FREE_ADDR + $10F0)
BUFFER_WRITE_SIZE		equ 1024

; --- S5 Pexec / DTA state ---
GEMDRIVE_PEXEC_MODE		equ (APP_FREE_ADDR + $14F4)
GEMDRIVE_PEXEC_STACK_ADDR	equ (APP_FREE_ADDR + $14F8)
GEMDRIVE_PEXEC_FNAME		equ (APP_FREE_ADDR + $14FC)
GEMDRIVE_PEXEC_CMDLINE		equ (APP_FREE_ADDR + $1500)
GEMDRIVE_PEXEC_ENVSTR		equ (APP_FREE_ADDR + $1504)
; EXEC_HEADER (28 B) is placed BEFORE EXEC_PD (256 B basepage) so the
; basepage's memcpy never overlaps the header — see RP-side comment.
GEMDRIVE_EXEC_HEADER		equ (APP_FREE_ADDR + $150C)
GEMDRIVE_EXEC_PD		equ (APP_FREE_ADDR + $1534)
GEMDRIVE_FFORCE_STATUS		equ (APP_FREE_ADDR + $1634)	; after the 256-byte basepage
GEMDRIVE_FORCED			equ (APP_FREE_ADDR + $1638)	; per standard handle: GEMDRIVE handle.l (0 = none), forcing basepage.l
GEMDRIVE_STD_HANDLES		equ 6				; standard handles 0-5

; ====================================================================
; MACROS
; ====================================================================

; Give the caller back its Mega STE cache setting, its registers and its
; stack, from GEMDRIVE's own (see gemdrive_trap).
restore_regs	macro
		move.w	GD_CACHE(sp), d1
		bmi.s	.\@cache_kept
		move.b	d1, MEGASTE_SPEED_CACHE_REG.w
.\@cache_kept:
		movem.l	(sp)+, d1-d7/a0-a5
		move.l	2(sp), sp			; past GD_CACHE: the caller's stack, at its a6
		move.l	(sp)+, a6
		endm

; send_sync / send_write_sync come from inc/sidecart_macros.s included
; near the top. Their bsr resolves PC-relatively to gemdrive.o's local
; copy of send_sync*_command_to_sidecart (pulled in via the
; sidecart_functions.s include at the bottom of this file), so the
; entire request path runs from the relocated blob in RAM — never from
; cartridge-ROM space.

; Restore registers and rte through the original trap exception frame.
return_rte	macro
		bra.w	.gd_rte
		endm

; Return a word/long status from the shared region as a sign-extended
; longword in d0, then return_rte.
return_interrupt_w	macro
		move.w	\1, d0
		ext.l	d0
		return_rte
		endm

return_interrupt_l	macro
		move.l	\1, d0
		return_rte
		endm

; Lock GEMDOS reentry — the RP sets the SHARED_VAR_REENTRY_TRAP slot,
; which gemdrive_trap polls to short-circuit nested trap #1 calls
; (e.g., a handler internally calling Dgetdrv) straight to old_handler.
reentry_gem_lock	macro
		send_sync CMD_REENTRY_LOCK, 0
		endm

reentry_gem_unlock	macro
		send_sync CMD_REENTRY_UNLOCK, 0
		endm

; If the current GEMDOS drive is not the emulated one, branch to
; .exec_old_handler. The check itself is current_drive_is_emulated, a
; subroutine rather than inline: expanded at every call taking a name, it
; filled the GEMDRIVE section. Clobbers d0 and a0-a3.
detect_emulated_drive	macro
		bsr	current_drive_is_emulated
		bne	.exec_old_handler
		endm

; If a4 points to a path that starts with "X:" check that 'X' matches
; the emulated drive letter; otherwise fall through to the current-drive
; check via detect_emulated_drive. Branches to .exec_old_handler when
; the path is not on the emulated drive.
detect_emulated_drive_letter	macro
		cmp.b	#':', 1(a4)
		bne.s	.\@check_current
		move.b	(a4), d0
		and.b	#$DF, d0		; "c:" is C: too, as for TOS
		cmp.b	(SHARED_VARIABLES+3+(SHARED_VAR_DRIVE_LETTER*4)), d0
		bne	.exec_old_handler
		bra.s	.\@done
.\@check_current:
		detect_emulated_drive
.\@done:
		endm

; If d3 holds a file handle that's NOT in our emulated range
; (handle < FIRST_FILE_DESCRIPTOR), branch to .exec_old_handler. The
; FIRST_FILE_DESCRIPTOR slot stores the lower bound; the m68k reads it
; as a word (it never exceeds 0x7FFF).
detect_emulated_file_handler	macro
		cmp.w	(SHARED_VARIABLES+2+(SHARED_VAR_FIRST_FILE_DESCRIPTOR*4)), d3
		blt	.exec_old_handler
		endm

; ====================================================================
; ENTRY TABLE — first 8 bytes of the relocated blob.
; offset 0: install_entry  (called from main.s gemdrive_install after copy)
; offset 4: diagnostic_entry (called from rom_function on [G]EMDRIVE)
; ====================================================================
gd_blob:
	bra.w	install_entry			; offset 0
	bra.w	diagnostic_entry		; offset 4

; ====================================================================
; install_entry — installs gemdrive_trap as trap #1, advertises drive
; ====================================================================
install_entry:
	movem.l	d0-d7/a0-a6, -(sp)

	; GEMDOS's version, for .Pexec: below $1500 (TOS 1.00 and 1.02) there
	; is no PE_GO_AND_FREE. Asked once here, where it costs nothing.
	move.w	#GEMDOS_Sversion, -(sp)
	trap	#1
	addq.l	#2, sp
	lea	gemdos_version(pc), a0
	move.w	d0, (a0)

	; XBIOS Setexc(VEC_GEMDOS, &gemdrive_trap). PC-relative lea gives
	; the runtime address; that's the value we want in the vector.
	lea	gemdrive_trap(pc), a0
	move.l	a0, -(sp)
	move.w	#VEC_GEMDOS, -(sp)
	move.w	#XBIOS_Setexc, -(sp)
	trap	#13
	addq.l	#8, sp
	; d0.l = previous GEMDOS vector

	; Stash the old vector in our local cell.
	lea	old_handler(pc), a1
	move.l	d0, (a1)

	; Notify RP — d3 = old vec, d4 = address of our cell.
	move.l	d0, d3
	move.l	a1, d4
	send_sync CMD_SAVE_VECTORS, 8

	; Advertise the emulated drive in TOS sysvars. The RP-side gemdrive
	; HELLO callback already published the drive number into shared
	; var slot 12; we OR its bit into _drvbits and (if drive C) set
	; _bootdev. If there are no real floppies, simulate floppy A so
	; TOS keeps booting through its disk-boot logic.
	tst.w	_nflops.w
	bne.s	.has_floppy
	move.l	#1, _drvbits.w
	move.w	#1, _nflops.w
.has_floppy:
	move.l	(SHARED_VARIABLES+(SHARED_VAR_DRIVE_NUMBER*4)), d0
	moveq.l	#1, d1
	lsl.l	d0, d1
	or.l	d1, _drvbits.w
	cmp.w	#2, d0
	bne.s	.skip_bootdev
	move.w	d0, _bootdev.w

	; Make C: current as well. _bootdev alone was not enough: TOS
	; looked for \AUTO on the current drive, still A: here, and never
	; asked GEMDRIVE for it, so nothing in C:\AUTO ran. Its path is
	; already \: the RP reset it on this boot's HELLO.
	move.w	d0, -(sp)
	move.w	#GEMDOS_Dsetdrv, -(sp)
	trap	#1
	addq.l	#4, sp
.skip_bootdev:

	movem.l	(sp)+, d0-d7/a0-a6
	rts

; ====================================================================
; diagnostic_entry — reachable via [G]EMDRIVE terminal command
; ====================================================================
diagnostic_entry:
	movem.l	d0-d7/a0-a3, -(sp)

	lea	hello_msg(pc), a0
	move.l	a0, -(sp)
	move.w	#GEMDOS_Cconws, -(sp)
	trap	#1
	addq.l	#6, sp

	; Verify-memtop probe — fires AFTER any TOS-side handling has had
	; a chance to disturb the patch.
	move.l	memtop.w, d3
	send_sync CMD_GEMDRIVE_VERIFY_MEMTOP, 4

	; TOS 4 may test the memory next, within the boot delay after a cold
	; reset. It writes from _membot, rounded up to 128 KB, to the 128 KB
	; block the screen starts in, and erased the zone when that is further
	; down (TOS 2 and 3 stop at _memtop). With _membot above the zone it
	; starts there. When the test is over, ended by a key or left out, and
	; before the hard disks, TOS calls every "reset-resident" page it finds:
	; one in the gap above this blob puts _membot back.
	cmp.w	#MCH_FALCON, SHARED_VARIABLES+(SHARED_VARIABLE_HARDWARE_TYPE*4)
	bne.s	.boot_on
	move.l	SHARED_VARIABLES+(SHARED_VAR_RELOC_ADDR*4), d0
	move.l	d0, a3
	lea	GD_ZONE_SIZE(a3), a3		; the raised _membot
	add.l	#GD_BLOB_SIZE+RESIDENT_SIZE-1, d0
	and.w	#-RESIDENT_SIZE, d0
	move.l	d0, a0
	move.l	a0, a1
	move.l	#RESIDENT_MAGIC, (a1)+
	move.l	a0, (a1)+
	lea	after_test(pc), a2
	moveq	#(after_test_end-after_test)/2-1, d1
.copy:
	move.w	(a2)+, (a1)+
	dbf	d1, .copy
	move.l	membot.w, (a1)+
	move.l	a3, (a1)+
	clr.w	(a1)
	move.l	a0, a2
	move.w	#RESIDENT_SUM, d0
	move.w	#RESIDENT_SIZE/2-1, d1
.sum:
	sub.w	(a2)+, d0
	dbf	d1, .sum
	move.w	d0, (a1)			; the page's words add up to RESIDENT_SUM
	move.l	a3, membot.w
.boot_on:
	movem.l	(sp)+, d0-d7/a0-a3
	rts

hello_msg:
	dc.b	27,"E"
	dc.b	"Starting DevOps Microfirmware...",13,10
	dc.b	0
	even

; ====================================================================
; write_seq — chunk sequence number for .Fwrite.
;
; Bumped once per chunk, never per retry, and never reset: every retry
; of a chunk carries the number the first attempt carried, and no two
; distinct chunks ever share one. That is what lets the RP tell "you
; did not hear my answer, here is the same data again" from "here is
; the next chunk", which it could not do from the data alone -- a
; retried chunk and a new one look identical on the wire.
	cnop	0,4
write_seq:
	dc.l	0

; gemdos_version — Sversion, read by install_entry.
gemdos_version:
	dc.w	0

; after_test — copied into the reset-resident page (diagnostic_entry), which
; TOS calls with its address in a0. The two longs after the copy are _membot
; as it was and as it was raised.
after_test:
	clr.l	(a0)				; once: TOS looks again at the next reset
	move.l	after_test_end+4(pc), d0
	cmp.l	membot.w, d0
	bne.s	.moved				; someone else's value by now
	move.l	after_test_end(pc), membot.w
.moved:
	rts
after_test_end:


; ====================================================================
; gemdrive_trap — the trap #1 hook
;
; TOS's GEMDOS gives a caller in supervisor mode every register but d0
; back as it got it, and one in user mode all but a0. So a call is
; looked up with d0 alone, and a0 for a user-mode caller, and a call
; that is not GEMDRIVE's goes on to TOS as it came, with nothing pushed.
;
; A call GEMDRIVE takes costs the caller's stack 4 bytes and runs on
; GEMDRIVE's own stack, at the top of the zone the blobs live in. A
; program the boot-time Runner starts calls GEMDOS on TOS's boot stack,
; which has little room before TOS's own variables, and GEMDRIVE's work
; there corrupted them. From the top of GEMDRIVE's stack down:
;   the caller's stack pointer, at the a6 pushed on that stack
;   GD_CACHE: the Mega STE cache setting, -1 on other machines
;   d1-d7/a0-a5
; .exec_old_handler and .gd_rte give all of it back. A handler finds
; the call's arguments through a0, its opcode at 6(a0).
;
; The XBRA header sits right in front of the entry point, where tools
; that walk the trap #1 chain look for it; install_entry fills in
; old_handler.
; ====================================================================
	cnop	0,4
	dc.l	'XBRA'
	dc.l	'SDGD'
old_handler:
	dc.l	0
gemdrive_trap:
	; Reentry shortcut: GEMDOS calls invoked from inside our own
	; handlers (which may need Dgetdrv, Fgetdta, etc.) bypass the
	; full dispatch and chain straight to the original handler.
	tst.l	(SHARED_VARIABLES+(SHARED_VAR_REENTRY_TRAP*4))
	bne.s	.gd_pass
	btst	#5, (sp)			; S-bit of saved SR
	bne.s	.gd_super
	; User mode: the call is on the user stack as the caller left it. A 68010
	; or later puts its longer frame on the supervisor stack only.
	move.l	usp, a0
	move.w	(a0), d0			; the opcode
	bra.s	.gd_lookup
.gd_super:
	move.w	6(sp), d0			; the opcode, after SR and PC
	tst.w	_longframe.w
	beq.s	.gd_lookup
	move.w	8(sp), d0			; after the format word too
.gd_lookup:
	cmp.w	#$57, d0
	bhi.s	.gd_pass
	add.w	d0, d0
	move.w	.gemdos_dispatch_table(pc, d0.w), d0	; must reach it in 127 bytes
	bne.w	.gd_take			; the handler, from the table
.gd_pass:
	move.l	old_handler(pc), -(sp)
	rts

	even
; Each entry is its handler's offset from the table, 0 for a call that
; goes on to TOS.
.gemdos_dispatch_table:
	dc.w	.Pterm-.gemdos_dispatch_table	; 0x00 Pterm0
	dc.w	0				; 0x01
	dc.w	0				; 0x02
	dc.w	0				; 0x03
	dc.w	0				; 0x04
	dc.w	0				; 0x05
	dc.w	0				; 0x06
	dc.w	0				; 0x07
	dc.w	0				; 0x08
	dc.w	0				; 0x09
	dc.w	0				; 0x0A
	dc.w	0				; 0x0B
	dc.w	0				; 0x0C
	dc.w	0				; 0x0D
	dc.w	0				; 0x0E
	dc.w	0				; 0x0F
	dc.w	0				; 0x10
	dc.w	0				; 0x11
	dc.w	0				; 0x12
	dc.w	0				; 0x13
	dc.w	0				; 0x14
	dc.w	0				; 0x15
	dc.w	0				; 0x16
	dc.w	0				; 0x17
	dc.w	0				; 0x18
	dc.w	0				; 0x19 Dgetdrv (no intercept)
	dc.w	.Fsetdta-.gemdos_dispatch_table	; 0x1A Fsetdta
	dc.w	0				; 0x1B
	dc.w	0				; 0x1C
	dc.w	0				; 0x1D
	dc.w	0				; 0x1E
	dc.w	0				; 0x1F
	dc.w	0				; 0x20
	dc.w	0				; 0x21
	dc.w	0				; 0x22
	dc.w	0				; 0x23
	dc.w	0				; 0x24
	dc.w	0				; 0x25
	dc.w	0				; 0x26
	dc.w	0				; 0x27
	dc.w	0				; 0x28
	dc.w	0				; 0x29
	dc.w	0				; 0x2A
	dc.w	0				; 0x2B
	dc.w	0				; 0x2C
	dc.w	0				; 0x2D
	dc.w	0				; 0x2E
	dc.w	0				; 0x2F
	dc.w	0				; 0x30
	dc.w	.Pterm-.gemdos_dispatch_table	; 0x31 Ptermres
	dc.w	0				; 0x32
	dc.w	0				; 0x33
	dc.w	0				; 0x34
	dc.w	0				; 0x35
	dc.w	.Dfree-.gemdos_dispatch_table	; 0x36 Dfree
	dc.w	0				; 0x37
	dc.w	0				; 0x38
	dc.w	.Dcreate-.gemdos_dispatch_table	; 0x39 Dcreate
	dc.w	.Ddelete-.gemdos_dispatch_table	; 0x3A Ddelete
	dc.w	.Dsetpath-.gemdos_dispatch_table	; 0x3B Dsetpath
	dc.w	.Fcreate-.gemdos_dispatch_table	; 0x3C Fcreate
	dc.w	.Fopen-.gemdos_dispatch_table	; 0x3D Fopen
	dc.w	.Fclose-.gemdos_dispatch_table	; 0x3E Fclose
	dc.w	.Fread-.gemdos_dispatch_table	; 0x3F Fread
	dc.w	.Fwrite-.gemdos_dispatch_table	; 0x40 Fwrite
	dc.w	.Fdelete-.gemdos_dispatch_table	; 0x41 Fdelete
	dc.w	.Fseek-.gemdos_dispatch_table	; 0x42 Fseek
	dc.w	.Fattrib-.gemdos_dispatch_table	; 0x43 Fattrib
	dc.w	0				; 0x44
	dc.w	0				; 0x45
	dc.w	.Fforce-.gemdos_dispatch_table	; 0x46 Fforce
	dc.w	.Dgetpath-.gemdos_dispatch_table	; 0x47 Dgetpath
	dc.w	0				; 0x48
	dc.w	0				; 0x49
	dc.w	0				; 0x4A
	dc.w	.Pexec-.gemdos_dispatch_table	; 0x4B Pexec
	dc.w	.Pterm-.gemdos_dispatch_table	; 0x4C Pterm
	dc.w	0				; 0x4D
	dc.w	.Fsfirst-.gemdos_dispatch_table	; 0x4E Fsfirst
	dc.w	.Fsnext-.gemdos_dispatch_table	; 0x4F Fsnext
	dc.w	0				; 0x50
	dc.w	0				; 0x51
	dc.w	0				; 0x52
	dc.w	0				; 0x53
	dc.w	0				; 0x54
	dc.w	0				; 0x55
	dc.w	.Frename-.gemdos_dispatch_table	; 0x56 Frename
	dc.w	.Fdatime-.gemdos_dispatch_table	; 0x57 Fdatime

.gd_take:
	; Ours: onto GEMDRIVE's own stack, with the caller's registers.
	move.l	a6, -(sp)
	lea	gd_blob+GD_ZONE_SIZE(pc), a6	; the top of GEMDRIVE's stack
	move.l	sp, -(a6)			; the caller's stack pointer, on ours
	move.l	a6, sp
	subq.l	#2, sp				; GD_CACHE
	movem.l	d1-d7/a0-a5, -(sp)
	lea	.gemdos_dispatch_table(pc), a1
	add.w	d0, a1				; the handler

	; A Mega STE's cache answers the cartridge's reads from copies it
	; made before, and the command channel breaks with it on; a program
	; that wants speed turns it on. Turn it off, which empties it, for
	; the call, and keep the caller's setting for restore_regs.
	moveq	#-1, d1
	cmp.l	#COOKIE_JAR_MEGASTE, SHARED_VARIABLES+(SHARED_VARIABLE_HARDWARE_TYPE*4)
	bne.s	.cache_kept
	moveq	#0, d1
	move.b	MEGASTE_SPEED_CACHE_REG.w, d1
	bclr	#0, MEGASTE_SPEED_CACHE_REG.w
.cache_kept:
	move.w	d1, GD_CACHE(sp)

	; The call's arguments: on the caller's stack, after its exception
	; frame's SR and PC (and format word), or on its user stack.
	move.l	GD_CALLER_SP(sp), a0		; the caller's stack, at its a6
	addq.l	#4, a0				; its exception frame
	btst	#5, (a0)
	bne.s	.gd_args
	move.l	usp, a0				; user mode: the call on its own stack,
	subq.l	#6, a0				; where the handlers expect it; no frame
	bra.s	.gd_go				; word there, whatever the CPU
.gd_args:
	tst.w	_longframe.w
	beq.s	.gd_go
	addq.w	#2, a0
.gd_go:
	jmp	(a1)

.exec_old_handler:
	restore_regs
	move.l	old_handler(pc), -(sp)
	rts

; Every handler that answers the call itself leaves through here.
.gd_rte:
	restore_regs
	rte

; ====================================================================
; .Dfree — get free space on a drive
;
; Args: 8(a0) = pointer to DISKINFO struct (4 × u32), 12(a0) = drive
; (0 = current, 1 = A, 2 = B, ...).
; If the drive isn't ours, fall through to the original handler.
; Otherwise ask the RP, copy the four 32-bit fields into the caller's
; buffer, and return.
; ====================================================================
.Dfree:
	clr.l	d3
	move.l	8(a0), d4			; DISKINFO struct address
	move.w	12(a0), d3			; drive number arg (0 = current)
	tst.w	d3
	bne.s	.Dfree_real_drive
	; "0" means current drive — call Dgetdrv with reentry locked.
	reentry_gem_lock
	move.w	#GEMDOS_Dgetdrv, -(sp)
	trap	#1
	addq.l	#2, sp
	move.l	d0, -(sp)
	reentry_gem_unlock
	move.l	(sp)+, d3
	addq.l	#1, d3				; pretend caller passed (drive+1)
.Dfree_real_drive:
	subq.l	#1, d3				; back to 0-based for comparison
	cmp.l	(SHARED_VARIABLES+(SHARED_VAR_DRIVE_NUMBER*4)), d3
	bne	.exec_old_handler
	send_sync CMD_DFREE_CALL, 2
	move.l	GEMDRIVE_DFREE_STATUS, d0
	tst.l	d0
	bne.s	.Dfree_exit
	; Status OK — copy DISKINFO from the shared struct.
	lea	GEMDRIVE_DFREE_STRUCT, a5
	move.l	d4, a4
	move.l	(a5)+, (a4)+			; total free clusters
	move.l	(a5)+, (a4)+			; clusters per drive
	move.l	(a5)+, (a4)+			; bytes per sector
	move.l	(a5)+, (a4)+			; sectors per cluster
.Dfree_exit:
	return_rte

; ====================================================================
; .Dgetpath — read current directory of a drive into the caller buffer
;
; Args: 8(a0) = pointer to caller buffer (assumed >= 128 bytes),
;       12(a0) = drive number (0 = current, 1 = A, 2 = B, ...).
; The RP keeps the live default-path string in shared memory at
; GEMDRIVE_DEFAULT_PATH; we ask it to refresh that string for our
; drive, then memcpy it into the caller's buffer.
; ====================================================================
.Dgetpath:
	clr.l	d3
	move.l	8(a0), a4			; caller buffer
	move.w	12(a0), d3			; drive number
	tst.w	d3
	bne.s	.Dgetpath_drive_given
	detect_emulated_drive			; drive 0: ours only when the current drive is
	bra.s	.Dgetpath_emulated		; the emulated one
.Dgetpath_drive_given:
	subq.l	#1, d3
	cmp.l	(SHARED_VARIABLES+(SHARED_VAR_DRIVE_NUMBER*4)), d3
	bne	.exec_old_handler
.Dgetpath_emulated:
	send_sync CMD_DGETPATH_CALL, 2
	move.w	#GEMDRIVE_DEFAULT_PATH_LEN-1, d0
	lea	GEMDRIVE_DEFAULT_PATH, a5
.Dgetpath_copy:
	tst.b	(a5)
	beq.s	.Dgetpath_done
	move.b	(a5)+, (a4)+
	dbf	d0, .Dgetpath_copy
.Dgetpath_done:
	move.b	#0, (a4)
	moveq.l	#0, d0
	return_rte

; ====================================================================
; .Dcreate — create a directory. Direct port of md-drives-emulator.
; ====================================================================
.Dcreate:
	move.l	8(a0), a4
	detect_emulated_drive_letter
	send_write_sync CMD_DCREATE_CALL, 256
	return_interrupt_w GEMDRIVE_DCREATE_STATUS

; ====================================================================
; .Ddelete — delete a directory. Direct port.
; ====================================================================
.Ddelete:
	move.l	8(a0), a4
	detect_emulated_drive_letter
	send_write_sync CMD_DDELETE_CALL, 256
	return_interrupt_w GEMDRIVE_DDELETE_STATUS

; ====================================================================
; .Fcreate — create a new file with attribs. Returns handle in d0.
; ====================================================================
.Fcreate:
	move.l	8(a0), a4
	move.w	12(a0), d3
	detect_emulated_drive_letter
	bsr	.run_basepage			; d4 = the new handle's owner
	send_write_sync CMD_FCREATE_CALL, 256
	return_interrupt_w GEMDRIVE_FCREATE_HANDLE

; ====================================================================
; .Fdelete — delete a file. Direct port.
; ====================================================================
.Fdelete:
	move.l	8(a0), a4
	detect_emulated_drive_letter
	send_write_sync CMD_FDELETE_CALL, 256
	return_interrupt_w GEMDRIVE_FDELETE_STATUS

; ====================================================================
; .Fattrib — get/set attribute byte. Direct port.
; Args: 8(a0)=path, 12(a0)=mode (0=read,1=write), 14(a0)=attribs
; ====================================================================
.Fattrib:
	move.l	8(a0), a4
	move.w	12(a0), d3
	move.w	14(a0), d4
	detect_emulated_drive_letter
	send_write_sync CMD_FATTRIB_CALL, 128
	return_interrupt_l GEMDRIVE_FATTRIB_STATUS

; ====================================================================
; .Fdatime — get/set a file's date/time.
; Args: 8(a0)=DOSTIME ptr, 12(a0)=handle, 14(a0)=flag (0=get, 1=set).
; Decided by the handle, as Fseek is. Like TOS, only a get that
; succeeds writes the caller's DOSTIME (time word, then date word).
; ====================================================================
.Fdatime:
	move.w	12(a0), d3
	detect_emulated_file_handler
	move.w	d3, d4				; handle
	move.w	14(a0), d3			; flag
	move.l	8(a0), a4
	move.l	(a4), d5			; the time and date, for a set
	send_sync CMD_FDATETIME_CALL, 12
	move.l	GEMDRIVE_FDATETIME_STATUS, d0
	bne.s	.fdatime_done
	tst.w	d3
	bne.s	.fdatime_done
	move.w	GEMDRIVE_FDATETIME_TIME+2, (a4)+
	move.w	GEMDRIVE_FDATETIME_DATE+2, (a4)
.fdatime_done:
	return_rte

; ====================================================================
; .Frename — rename a file/dir. Args: 10(a0)=src, 14(a0)=dst.
; Direct port — packs both names back-to-back into a 256-byte buffer.
; ====================================================================
.Frename:
	move.l	10(a0), a5
	move.l	14(a0), a6
	move.l	a5, a4				; the source name decides the drive, not the caller's a4

	detect_emulated_drive_letter

	lea	-256(sp), sp
	move.l	sp, a4

	move.w	#127, d3
.frename_copy_src:
	move.b	(a5)+, (a4)+
	dbf	d3, .frename_copy_src

	move.w	#127, d3
.frename_copy_dst:
	move.b	(a6)+, (a4)+
	dbf	d3, .frename_copy_dst

	move.l	sp, a4
	send_write_sync CMD_FRENAME_CALL, 256
	lea	256(sp), sp

	return_interrupt_l GEMDRIVE_FRENAME_STATUS

; ====================================================================
; .Fwrite — write to a GEMDRIVE-owned file. Direct port.
; Args: 8(a0)=handle.w, 10(a0)=count.l, 14(a0)=buffer ptr
;
; Streams BUFFER_WRITE_SIZE chunks via CMD_WRITE_BUFF_CALL. Each chunk:
; m68k pushes BUFFER_WRITE_SIZE bytes from the caller buffer; RP writes
; to the open file and reports actual bytes-written via
; GEMDRIVE_WRITE_BYTES; m68k advances and loops.
; ====================================================================
.Fwrite:
	move.w	8(a0), d3			; handle
	move.l	10(a0), d4			; bytes to write
	move.l	14(a0), a4			; src buffer
	bsr	.resolve_forced_handle		; a standard handle forced onto a GEMDRIVE file

	detect_emulated_file_handler

	tst.l	d4
	bne.s	.fwrite_loop_init
	moveq.l	#0, d0				; nothing to write → return 0
	return_rte

.fwrite_loop_init:
	clr.l	d6				; bytes-written counter
.fwrite_loop:
	move.l	d4, d5
	cmp.l	#BUFFER_WRITE_SIZE, d5
	ble.s	.fwrite_chunk_size_ok
	move.l	#BUFFER_WRITE_SIZE, d5
.fwrite_chunk_size_ok:
	; One new sequence number per chunk. a1/d1 are scratch under the
	; GEMDOS calling convention, and d1 is inside the movem below, so
	; it survives every retry of this chunk.
	lea	write_seq(pc), a1
	addq.l	#1, (a1)
	move.l	(a1), d1
	move.w	#CMD_RETRIES_COUNT, d7
.fwrite_retry:
	movem.l	d1-d7/a4, -(sp)
	move.w	#CMD_WRITE_BUFF_CALL, d0
	move.l	d5, d6				; payload size = chunk size
	move.l	d1, d5				; d5 = sequence (RP reads it here)
	bsr	send_sync_write_command_to_sidecart
	movem.l	(sp)+, d1-d7/a4
	tst.w	d0
	beq.s	.fwrite_chunk_ok
	dbf	d7, .fwrite_retry
.fwrite_failed:
	moveq.l	#GEMDOS_EIO_WRITE, d0
	return_rte

.fwrite_chunk_ok:
	move.l	GEMDRIVE_WRITE_BYTES, d2	; bytes RP actually wrote
	; The RP answers with the bytes it wrote, fewer than asked (0 included)
	; when the card is full, or a negative GEMDOS code when the write failed.
	; Only a positive count is progress: subtracting a negative code would
	; grow the remaining count, and a zero would repeat the chunk, and both
	; kept the ST in this loop for ever.
	tst.l	d2
	ble.s	.fwrite_no_progress
	add.l	d2, a4
	add.l	d2, d6
	sub.l	d2, d4
	beq.s	.fwrite_done
	bpl	.fwrite_loop

.fwrite_done:
	move.l	d6, d0
	return_rte

.fwrite_no_progress:
	; As TOS does: once something was written, report the short count and
	; let the caller see that it is short; with nothing written, return the
	; RP's error code (or 0 for a full card).
	tst.l	d6
	bne.s	.fwrite_done
	move.l	d2, d0
	return_rte

; ====================================================================
; .Dsetpath — set the current working directory on the emulated drive.
; Args: 8(a0) = pointer to the new path string.
; Direct port from md-drives-emulator/target/atarist/src/gemdrive.s.
; ====================================================================
.Dsetpath:
	move.l	8(a0), a4

	detect_emulated_drive_letter		; a path naming a drive sets that drive's path: by its
						; letter, else the current drive's

	send_write_sync CMD_DSETPATH_CALL, 256

	return_interrupt_w GEMDRIVE_SET_DPATH_STATUS

; ====================================================================
; .Fopen — open file on the emulated drive
;
; Args: 8(a0) = pointer to filename string, 12(a0) = mode word.
; If the path is not on our drive, fall through. Otherwise ship the
; path (256 bytes from the caller buffer) plus the mode in d3 to the
; RP, which performs f_open and writes the resulting handle (or
; negative GEMDOS error) to GEMDRIVE_FOPEN_HANDLE.
; ====================================================================
.Fopen:
	move.l	8(a0), a4			; filename ptr
	move.w	12(a0), d3			; mode

	detect_emulated_drive_letter

	bsr	.run_basepage			; d4 = the new handle's owner
	send_write_sync CMD_FOPEN_CALL, 256

	return_interrupt_l GEMDRIVE_FOPEN_HANDLE

; ====================================================================
; .Fclose — close a file owned by GEMDRIVE
; Args: 8(a0) = handle word.
; ====================================================================
.Fclose:
	move.w	8(a0), d3
	and.l	#$FFFF, d3
	move.w	d3, d6				; .resolve_forced_handle uses d0-d2
	bsr	.resolve_forced_handle
	cmp.w	d3, d6
	beq.s	.Fclose_not_forced
	move.w	d6, d3				; closing a forced standard handle only drops the alias;
	clr.l	d4				; TOS then closes its own entry
	send_sync CMD_FFORCE_CALL, 12
	bra	.exec_old_handler
.Fclose_not_forced:

	detect_emulated_file_handler

	send_sync CMD_FCLOSE_CALL, 2

	return_interrupt_w GEMDRIVE_FCLOSE_STATUS

; ====================================================================
; .Fseek — seek in a GEMDRIVE-owned file
; Args: 8(a0) = offset.l, 12(a0) = handle.w, 14(a0) = mode.w
; ====================================================================
.Fseek:
	move.l	8(a0), d4			; offset
	move.w	12(a0), d3			; handle
	move.w	14(a0), d5			; mode
	bsr	.resolve_forced_handle		; a standard handle forced onto a GEMDRIVE file

	detect_emulated_file_handler

	send_sync CMD_FSEEK_CALL, 12

	return_interrupt_l GEMDRIVE_FSEEK_STATUS

; ====================================================================
; .Fread — read bytes from a GEMDRIVE-owned file
; Args: 8(a0) = handle.w, 10(a0) = count.l, 14(a0) = buffer ptr
;
; Streams BUFFER_READ_SIZE-byte chunks from the RP via
; CMD_READ_BUFF_CALL. Each iteration: send (handle, count_remaining,
; pending), the RP fills GEMDRIVE_READ_BUFFER and writes signed
; bytes-read into GEMDRIVE_READ_BYTES, and we copy that many bytes
; into the caller's buffer. Loop until done or EOF.
; ====================================================================
.Fread:
	move.w	8(a0), d3			; handle
	move.l	10(a0), d4			; bytes requested
	move.l	14(a0), a4			; caller dest buffer
	bsr	.resolve_forced_handle		; a standard handle forced onto a GEMDRIVE file

	detect_emulated_file_handler

	; A negative count reads nothing and is answered back, as by TOS 1.04 to
	; 2.06: taken as a size, it copied up to 4 KB into the caller's buffer.
	move.l	d4, d0
	bmi.s	.Fread_done
	bsr	.Fread_core
.Fread_done:
	return_rte

; ====================================================================
; .Fread_core — callable subroutine reused by .Fread and .Pexec.
; In:  d3.w = handle, d4.l = bytes wanted, a4 = dest buffer
; Out: d0.l = bytes read or negative GEMDOS error
; Trashes: d0-d7, a4-a5
; ====================================================================
.Fread_core:
	move.l	d4, d5				; d5 = total bytes wanted
	moveq.l	#0, d6				; d6 = bytes accumulated
.Fread_core_loop:
	send_sync CMD_READ_BUFF_CALL, 12

	tst.w	d0
	beq.s	.Fread_core_cmd_ok
	moveq.l	#GEMDOS_EIO_READ, d0
	bra.s	.Fread_core_done

.Fread_core_cmd_ok:
	move.l	GEMDRIVE_READ_BYTES, d0
	bmi.s	.Fread_core_done		; negative => error
	tst.l	d0
	beq.s	.Fread_core_eof			; zero => EOF

	movem.l	d0/d6-d7, -(sp)
	move.l	d0, d7
	subq.l	#1, d7
	lea	GEMDRIVE_READ_BUFFER, a5
.Fread_core_copy:
	move.b	(a5)+, (a4)+
	dbf	d7, .Fread_core_copy
	movem.l	(sp)+, d0/d6-d7

	add.l	d0, d6
	cmp.l	#BUFFER_READ_SIZE, d0
	bne.s	.Fread_core_eof
	sub.l	d0, d5
	bgt.s	.Fread_core_loop

.Fread_core_eof:
	move.l	d6, d0
.Fread_core_done:
	bsr	clear_caches		; what was read may be code: a program's load too
	rts

; ====================================================================
; .fill_zero — zero d5.l bytes starting at a5. Trashes a5/d5.
; ====================================================================
.fill_zero:
	tst.l	d5
	beq.s	.fill_zero_exit
.fill_zero_loop:
	clr.b	(a5)+
	subq.l	#1, d5
	bne.s	.fill_zero_loop
.fill_zero_exit:
	rts

; ====================================================================
; .Fforce — Fforce(std, handle). TOS refuses handles it did not
; allocate, so GEMDRIVE keeps the alias of a standard handle onto one
; of its files (the RP stores it, see .resolve_forced_handle). Forcing
; a standard handle back to a TOS handle drops the alias and lets TOS
; do the rest.
; Args: 8(a0) = standard handle.w, 10(a0) = handle to force onto it.w
; ====================================================================
.Fforce:
	move.w	8(a0), d3			; standard handle
	cmp.w	#GEMDRIVE_STD_HANDLES, d3
	bhs	.exec_old_handler
	and.l	#$FFFF, d3
	bsr	.run_basepage			; d4 = the forcing process
	move.l	d4, d5
	moveq	#0, d4
	move.w	10(a0), d4			; handle to force onto it
	cmp.w	(SHARED_VARIABLES+2+(SHARED_VAR_FIRST_FILE_DESCRIPTOR*4)), d4
	blt.s	.Fforce_tos
	send_sync CMD_FFORCE_CALL, 12
	return_interrupt_l GEMDRIVE_FFORCE_STATUS
.Fforce_tos:
	moveq	#0, d4				; drop our alias, if any
	send_sync CMD_FFORCE_CALL, 12
	bra	.exec_old_handler

; ====================================================================
; .Pterm — Pterm0, Ptermres and Pterm. TOS closes every file a process
; opened when it ends, and a crash ends through Pterm too. Have the RP
; close the GEMDRIVE files the ending process owns, then let TOS end it.
; ====================================================================
.Pterm:
	bsr	.run_basepage
	move.l	d4, d3
	send_sync CMD_PTERM_CALL, 4
	bra	.exec_old_handler

; ====================================================================
; .run_basepage — d4 = the running process's basepage (TOS's _run), the
; process a file it opens belongs to. TOS 1.02 on says where _run is in
; the OS header (p_run); TOS 1.00 keeps it at a fixed address, another
; one on the Spanish ROM. Trashes a5.
; ====================================================================
.run_basepage:
	move.l	$4F2.w, a5			; _sysbase: the OS header
	cmp.w	#$0102, 2(a5)			; os_version
	bcc.s	.rb_p_run
	move.w	$1C(a5), d4			; os_conf
	lea	$602C.w, a5			; _run, TOS 1.00
	lsr.w	#1, d4
	subq.w	#4, d4				; Spain?
	bne.s	.rb_read
	lea	$873C-$602C(a5), a5		; _run, Spanish TOS 1.00
	bra.s	.rb_read
.rb_p_run:
	move.l	$28(a5), a5			; p_run: &_run
.rb_read:
	move.l	(a5), d4
	rts

; ====================================================================
; .resolve_forced_handle — if d3.w is a standard handle that the running
; process, or one of its ancestors, forced onto a GEMDRIVE file with
; Fforce, replace it with that file's handle. Uses d0-d2/a5.
; ====================================================================
.resolve_forced_handle:
	cmp.w	#GEMDRIVE_STD_HANDLES, d3
	bhs.s	.rf_done
	moveq	#0, d0
	move.w	d3, d0
	lsl.w	#3, d0
	lea	GEMDRIVE_FORCED, a5
	move.l	0(a5,d0.w), d1			; the GEMDRIVE handle, 0 = not forced
	beq.s	.rf_done
	move.l	4(a5,d0.w), d2			; the process that forced it
	move.l	d4, -(sp)
	bsr	.run_basepage
	moveq	#11, d0				; the running process or up to 11 ancestors
.rf_parent:
	cmp.l	d4, d2
	beq.s	.rf_match
	tst.l	d4
	beq.s	.rf_no_match
	move.l	d4, a5
	move.l	$24(a5), d4			; p_parent
	dbf	d0, .rf_parent
.rf_no_match:
	move.l	(sp)+, d4
.rf_done:
	rts
.rf_match:
	move.l	(sp)+, d4
	move.w	d1, d3
	rts

; ====================================================================
; .Fsetdta — record the caller's DTA address with the RP so Fsfirst /
; Fsnext can look it up by address. The original handler still runs so
; TOS keeps its own _dta variable too (.exec_old_handler).
; ====================================================================
.Fsetdta:
	move.l	8(a0), d3
	; Match source: only register the DTA when the current drive is the
	; emulated one. Otherwise we'd burn DTA-table slots on every A:/B:
	; Fsetdta the desktop issues.
	detect_emulated_drive
	send_sync CMD_FSETDTA_CALL, 4
	bra	.exec_old_handler

; ====================================================================
; .Pexec — load and execute a PRG file. Direct port of
; md-drives-emulator/target/atarist/src/gemdrive.s, the TOS 1.00 and
; 1.02 PE_GO trampoline included (.pexec_mshrink_exit).
;
; Args (on the args frame at a0):
;   8(a0)   mode.w   (0=LOAD_GO, 3=LOAD only, 4=GO, 5=BASEPAGE, 6=GOFREE)
;   10(a0)  fname ptr
;   14(a0)  cmdline ptr
;   18(a0)  envstr ptr
; ====================================================================
.Pexec:
	; Route by the program being started, not by the current drive: a program on
	; another drive started while ours is current is TOS's, and one of ours
	; started from another drive is ours. Only the modes that take a file name
	; are ours; the rest (go, create basepage) belong to TOS.
	move.w	8(a0), d0			; Pexec mode
	cmp.w	#PE_LOAD_GO, d0
	beq.s	.pexec_by_name
	cmp.w	#PE_LOAD, d0
	bne	.exec_old_handler
.pexec_by_name:
	move.l	a0, d3				; Address of the buffer with the parameters. Taken now:
						; the detect below may send commands, and send_sync
						; leaves a0-a3 pointing into the ROM3 command window
	move.l	10(a0), a4			; the program's file name

	detect_emulated_drive_letter

	move.l	d3, a4				; Address of the buffer with the parameters

	send_write_sync CMD_PEXEC_CALL, 32

	cmp.w	#PE_LOAD_GO, GEMDRIVE_PEXEC_MODE
	beq.s	.pexec_load_go
	cmp.w	#PE_LOAD, GEMDRIVE_PEXEC_MODE
	bne	.exec_old_handler

.pexec_load_go:
	; Open the program file via Fopen (read).
	move.l	GEMDRIVE_PEXEC_FNAME, a4
	clr.w	d3
	bsr	.run_basepage			; d4 = the new handle's owner
	send_write_sync CMD_FOPEN_CALL, 256
	move.l	GEMDRIVE_FOPEN_HANDLE, d0
	bmi	.pexec_exit

	; Read the 28-byte PRG header into a transient stack buffer.
	move.w	d0, d3				; handle
	move.l	#PRG_STRUCT_SIZE, d4
	lea	-32(sp), sp
	move.l	sp, a4
	bsr	.Fread_core
	move.l	sp, a4
	cmp.l	#PRG_STRUCT_SIZE, d0
	bne	.pexec_close_exit_fix_hdr_buf
	cmp.w	#PRG_MAGIC_NUMBER, 0(a4)
	bne	.pexec_close_exit_fix_hdr_buf

	; Ship the header to the RP for stash.
	send_write_sync CMD_SAVE_EXEC_HEADER, $1c
	lea	32(sp), sp

	; Re-enter GEMDOS in PE_CREATE_BASEPAGE mode to ask TOS for a
	; basepage backed by enough TPA for text/data/bss.
	; With its flags where TOS takes them (from GEMDOS 0.25, TOS 2.06 and 3.01):
	; one that asks for TT RAM gets it, and may be too big for the ST RAM.
	move.w	#PE_CREATE_WITH_FLAGS, a4	; send_sync keeps a4
	move.w	gemdos_version(pc), d0
	cmp.w	#$1900, d0
	bcc.s	.pexec_create
.pexec_create_plain:
	move.w	#PE_CREATE_BASEPAGE, a4
.pexec_create:
	reentry_gem_lock
	move.l	GEMDRIVE_PEXEC_ENVSTR, -(sp)
	move.l	GEMDRIVE_PEXEC_CMDLINE, -(sp)
	clr.l	-(sp)
	cmp.w	#PE_CREATE_WITH_FLAGS, a4
	bne.s	.pexec_no_flags
	move.l	GEMDRIVE_EXEC_HEADER+PRG_FLAGS, (sp)
.pexec_no_flags:
	move.w	a4, -(sp)
	move.w	#GEMDOS_Pexec, -(sp)
	trap	#1
	lea	16(sp), sp
	move.l	d0, a4				; a4 = basepage addr
	reentry_gem_unlock
	; No basepage (ENSMEM when memory is short): TOS's answer goes back to the
	; caller, the file closed. Used as an address, it was a bus error.
	move.l	a4, d0
	bmi	.pexec_hdr_error

	; Patch the basepage's text/data/bss segment pointers from the header.
	lea	GEMDRIVE_EXEC_HEADER, a5
	move.l	2(a5), d3			; text size
	move.l	6(a5), d4			; data size
	move.l	10(a5), d5			; bss size
	move.l	14(a5), d6			; symbol size

	move.l	a4, d7
	add.l	#$100, d7			; basepage + 256 = text base
	move.l	d7, 8(a4)
	move.l	d3, 12(a4)
	add.l	d3, d7
	move.l	d7, 16(a4)
	move.l	d4, 20(a4)
	add.l	d4, d7
	move.l	d7, 24(a4)
	move.l	d5, 28(a4)

	; Text, data and BSS have to fit below p_hitpa, the top of the memory TOS
	; gave the program. TOS refuses one that does not with ENSMEM; loaded
	; anyway, its BSS was cleared over whatever lies above.
	move.l	d7, d0
	add.l	d5, d0				; the end of the BSS
	bcs.s	.pexec_no_room
	cmp.l	4(a4), d0
	bls.s	.pexec_fits
.pexec_no_room:
	; TOS was not told the size: a program that asks for TT RAM got what there is
	; of it, and may still fit in the ST RAM, where TOS then loads it. p_flags is
	; 0 the second time.
	btst	#1, 40+3(a4)			; "load me in TT RAM"
	beq.s	.pexec_no_memory
	bsr	.pexec_free_child
	bra	.pexec_create_plain
.pexec_no_memory:
	moveq	#GEMDOS_ENSMEM, d0
	bra	.pexec_free_exit
.pexec_fits:

	; Pexec mode 5 hands back a basepage built without ever reading the program, so
	; the flags in its header are ours to copy - where TOS's own loader copies them:
	; from GEMDOS $1700 (TOS 1.62) on. TOS 1.00 to 1.06 leave p_flags 0, measured
	; with a program on a floppy, which TOS loads itself, under Hatari and on
	; hardware; the Compendium has 1.04 copying them, and it does not.
	move.w	gemdos_version(pc), d0
	cmp.w	#$1700, d0
	bcs.s	.pexec_flags_done		; older: p_flags stays as TOS left it
	move.l	22(a5), 40(a4)			; PRGFLAGS of the program -> p_flags
.pexec_flags_done:

	; Ship the basepage to the RP for relocation reference.
	send_write_sync CMD_SAVE_BASEPAGE, 256

	; Read the rest of the PRG file straight into the text segment: text, data,
	; symbols and the fixup table, whose length only the file knows. No
	; further than p_hitpa: the read ran on over the memory above the TPA.
	lea	GEMDRIVE_EXEC_HEADER, a5
	move.l	GEMDRIVE_EXEC_PD+8, a4		; the text base
	move.l	2(a5), d4
	add.l	6(a5), d4
	add.l	14(a5), d4
	move.l	d4, d6				; the least a whole file holds: text,
	tst.w	PRG_ABSFLAG(a5)			; data, symbols, and the fixup table's
	bne.s	.pexec_need_set			; first long when it is relocated
	addq.l	#4, d6
.pexec_need_set:
	add.l	#$FFFF, d4
	move.l	GEMDRIVE_EXEC_PD+4, d0		; p_hitpa
	sub.l	a4, d0				; the room from the text base up
	cmp.l	d0, d4
	bls.s	.pexec_read_all
	move.l	d0, d4
.pexec_read_all:
	movem.l	d4/d6, -(sp)
	move.l	GEMDRIVE_FOPEN_HANDLE, d3
	bsr	.Fread_core
	movem.l	(sp)+, d4/d6
	; Its result counts: a failed or short read was relocated and run.
	tst.l	d0
	bmi.s	.pexec_read_failed		; the read's own error
	cmp.l	d6, d0
	bcc.s	.pexec_read_whole
	moveq	#GEMDOS_EPLFMT, d0		; shorter than its header says
.pexec_read_failed:
	move.l	GEMDRIVE_EXEC_PD, a4		; the basepage (p_lowtpa)
	bra	.pexec_free_exit
.pexec_read_whole:
	move.l	d0, d3				; the bytes read
	move.l	d4, d6
	sub.l	d0, d6				; 0: as many as asked for, the file may go on

	; An absolute program (ph_absflag) is loaded where it is and not relocated,
	; as by TOS: relocating it changed its code.
	tst.w	GEMDRIVE_EXEC_HEADER+PRG_ABSFLAG
	bne	.pexec_zero_bss_no_reloc

	; Walk the relocation table and apply fixups (standard PRG format). The
	; table is read no further than the file was (d3), and a fixup lands
	; inside the program's own memory (from its text to p_hitpa, d4): a
	; table with no end mark was followed into whatever lay after it in
	; memory, and the longs it pointed at, anywhere, were changed. No
	; tighter than that: where in its memory a program has its fixups is
	; its own business.
	lea	GEMDRIVE_EXEC_PD, a5
	move.l	8(a5), a5			; text base
	move.l	a5, d1
	move.l	a5, a6
	add.l	d1, d3				; the end of what was read

	lea	GEMDRIVE_EXEC_HEADER, a4
	add.l	2(a4), a5
	add.l	6(a4), a5
	move.l	GEMDRIVE_EXEC_PD+4, d4		; p_hitpa
	subq.l	#4, d4				; the last place a fixup can be
	add.l	14(a4), a5
	; The fixup table follows the symbols, and a symbol table can have
	; an odd size, so its first offset is read a byte at a time: a long
	; read at an odd address is an address error on the 68000.
	moveq	#3, d2
.pexec_fixup_first:
	lsl.l	#8, d0
	move.b	(a5)+, d0
	dbf	d2, .pexec_fixup_first
	tst.l	d0
	beq	.pexec_zero_bss_no_reloc
	add.l	d0, a6
	; The offsets after this one only add, a byte at a time; this one is a
	; long, and a large one comes round to below the program.
	cmp.l	d1, a6
	bcs	.pexec_fixup_bad
	moveq	#0, d0
.pexec_fixup_apply:
	cmp.l	d4, a6
	bhi.s	.pexec_fixup_bad
	add.l	d1, (a6)
.pexec_fixup_next:
	cmp.l	d3, a5
	bhs.s	.pexec_fixup_more
	move.b	(a5)+, d0
	beq	.pexec_zero_bss
	cmp.b	#1, d0
	bne.s	.pexec_fixup_skip_bump
	add.w	#$fe, a6
	bra.s	.pexec_fixup_next
.pexec_fixup_skip_bump:
	add.w	d0, a6
	bra.s	.pexec_fixup_apply

; The table goes on past what was read. The first read takes 64 KB after the
; symbols, which holds nearly every table and little of the data a program
; may keep after it; a longer table is read on from here, 64 KB at a time,
; where it stopped (d3). It ends badly when the file ended with no end mark
; (EPLFMT), or the program's memory did (ENSMEM).
.pexec_fixup_more:
	tst.l	d6
	bne.s	.pexec_fixup_bad		; the last read was short: the file ended
	move.l	GEMDRIVE_EXEC_PD+4, d6		; p_hitpa
	sub.l	d3, d6				; the room left
	bls.s	.pexec_fixup_no_room
	cmp.l	#$10000, d6
	bls.s	.pexec_fixup_read
	move.l	#$10000, d6
.pexec_fixup_read:
	movem.l	d1/d3-d4/d6/a5-a6, -(sp)
	move.l	d3, a4
	move.l	d6, d4
	move.l	GEMDRIVE_FOPEN_HANDLE, d3
	bsr	.Fread_core
	movem.l	(sp)+, d1/d3-d4/d6/a5-a6
	tst.l	d0
	bmi.s	.pexec_fixup_fail		; the read's own error
	beq.s	.pexec_fixup_bad		; nothing more: no end mark
	add.l	d0, d3
	sub.l	d0, d6				; 0 again: the file may go on
	moveq	#0, d0
	bra.s	.pexec_fixup_next

.pexec_fixup_no_room:
	moveq	#GEMDOS_ENSMEM, d0
	bra.s	.pexec_fixup_fail
.pexec_fixup_bad:
	moveq	#GEMDOS_EPLFMT, d0
.pexec_fixup_fail:
	move.l	GEMDRIVE_EXEC_PD, a4
	bra	.pexec_free_exit

.pexec_zero_bss_no_reloc:
; Clearing the memory the program is about to be given
;
; Bit 0 of the program's flags is fastload: set, and only the declared BSS is
; cleared; clear, and everything up to the top of the TPA is, which is the heap
; the program then finds zeroed. TOS 1.00 and 1.02 ignore the flags and always
; clear the whole heap, so below GEMDOS $1500 so do we: the point is to hand a
; program the memory its TOS would have handed it.
.pexec_zero_bss:
	; Close the file: the program is in memory, whole.
	move.l	GEMDRIVE_FOPEN_HANDLE, d3
	send_sync CMD_FCLOSE_CALL, 2
	move.l	GEMDRIVE_EXEC_PD, a4
	move.w	GEMDRIVE_FCLOSE_STATUS, d0
	ext.l	d0
	bmi	.pexec_free_closed

	move.l	24(a4), a5
	move.l	28(a4), d5

	move.w	gemdos_version(pc), d0
	cmp.w	#$1500, d0			; TOS 1.04 is where the flags start counting
	bcs.s	.pexec_zero_whole_heap		; older: the whole heap, as that TOS does
	btst	#0, (GEMDRIVE_EXEC_HEADER+25)	; fastload, the low bit of PRGFLAGS
	bne.s	.pexec_zero_do			; asked for: the BSS and no more
.pexec_zero_whole_heap:
	move.l	4(a4), d5			; p_hitpa, the top of the TPA
	sub.l	a5, d5				; everything from the BSS up to it
.pexec_zero_do:
	bsr	.fill_zero

	; PE_LOAD: just return the basepage.
	cmp.w	#PE_LOAD, GEMDRIVE_PEXEC_MODE
	beq	.pexec_exit_load

	; PE_LOAD_GO: rewrite the caller's args frame to PE_GO_AND_FREE
	; semantics and fall back to old_handler so TOS does the actual jump.
	; Before continuing, we need to figure out if PE_GO_AND_FREE is
	; implemented or not; if so, do not trap the exit of the PE_GO call.
	move.l	GEMDRIVE_PEXEC_STACK_ADDR, a0
	move.w	#PE_GO_AND_FREE, 8(a0)
	move.w	gemdos_version(pc), d0
	cmp.w	#$1500, d0			; TOS 1.04 or later: PE_GO_AND_FREE exists
	bhs.s	.pexec_go_and_free_exists

	; Hack for TOS 1.00 and 1.02: trap the exit of the classic PE_GO by
	; making the Pexec trap's RTE return to .pexec_mshrink_exit, which
	; goes on to where the caller would have.
	; Where the caller returns to is kept in Pexec's name argument, which
	; PE_GO ignores: one place per launch, on the caller's own stack. Kept
	; in a single slot, a program started by one started here overwrote
	; it, and the outer one returned into freed memory as it ended.
	move.l	GD_CALLER_SP(sp), a1		; the caller's stack, at its a6
	move.l	6(a1), 10(a0)			; the PC of its frame, after a6 and SR
	lea	.pexec_mshrink_exit(pc), a2
	move.l	a2, 6(a1)
	move.w	#PE_GO, 8(a0)			; overwrite the mode with PE_GO
	bra.s	.pexec_go_args

.pexec_go_and_free_exists:
	; The GO_AND_FREE also releases the memory of the new process; the
	; GO does not, and it must be released by hand.
	clr.l	10(a0)
.pexec_go_args:
	move.l	GEMDRIVE_EXEC_PD, 14(a0)
	clr.l	18(a0)
	bra	.exec_old_handler

; The code here is executed when the PE_GO is finished. PE_GO leaves the
; child's memory to whoever called Pexec, so release it here.
;
; This code gets control from the RTE of the Pexec trap, so it runs in the mode
; the caller was in: supervisor when the desktop or the AES starts a program,
; user mode when an ordinary program does. Nothing here may touch the first
; 2 KB of memory, which is a bus error in user mode, and nothing here talks to
; the device: in md-drives-emulator, whose sender reads _dskbufp at $4C6, a
; reentry lock around the Mfree bombed every user-mode program that started
; another one on TOS 1.00 and 1.02. Nor is one needed, since Mfree is not a
; call this driver takes.
;
; The RTE left the caller's Pexec arguments on its stack, as it pushed them:
; the opcode at 0(sp), the name slot (the return PC) at 4, the basepage at 8.
; They are this launch's own; GEMDRIVE_EXEC_PD is whichever program was
; loaded last, a nested one included. Its environment, which Pexec mode 5
; copied for it, is freed too: each launch lost it.
.pexec_mshrink_exit:
	movem.l	d0-d7/a0-a6, -(sp)		; d0 is the child's exit code: keep it
	move.l	60+8(sp), a0			; the child's basepage
	move.l	BASEPAGE_ENV(a0), -(sp)
	move.w	#GEMDOS_Mfree, -(sp)
	trap	#1				; release its environment
	addq.l	#6, sp
	move.l	60+8(sp), -(sp)
	move.w	#GEMDOS_Mfree, -(sp)
	trap	#1				; release the child's memory
	addq.l	#6, sp
	movem.l	(sp)+, d0-d7/a0-a6		; Restore registers, Pexec's answer included
	move.l	4(sp), -(sp)			; on to where the caller's Pexec returns
	rts

.pexec_exit_load:
	move.l	GEMDRIVE_EXEC_PD, d0
.pexec_exit:
	return_rte

; The program cannot be loaded once TOS has made its basepage: free that, and
; the environment Pexec mode 5 copied for it, as TOS's own loader does, then
; close the file if it is still open. d0 the answer, a4 the basepage. Left
; behind, each failed start lost the TPA, which is nearly all free memory.
.pexec_free_closed:
	bsr.s	.pexec_free_child
	bra	.pexec_exit
.pexec_free_exit:
	bsr.s	.pexec_free_child
	bra.s	.pexec_hdr_error

.pexec_free_child:
	move.l	d0, -(sp)
	reentry_gem_lock
	move.l	BASEPAGE_ENV(a4), -(sp)
	move.w	#GEMDOS_Mfree, -(sp)
	trap	#1
	addq.l	#6, sp
	move.l	a4, -(sp)
	move.w	#GEMDOS_Mfree, -(sp)
	trap	#1
	addq.l	#6, sp
	reentry_gem_unlock
	move.l	(sp)+, d0
	rts

.pexec_close_exit_fix_hdr_buf:
	lea	32(sp), sp
	; The header could not be read (d0 negative: pass the error on) or is not
	; a program: short, empty, or without the $601A magic. Returning the
	; Fclose status here told the caller the program had run.
	tst.l	d0
	bmi.s	.pexec_hdr_error
	moveq	#GEMDOS_EPLFMT, d0
.pexec_hdr_error:
	move.l	d0, -(sp)			; Keep the error across the close
	move.l	GEMDRIVE_FOPEN_HANDLE, d3
	send_sync CMD_FCLOSE_CALL, 2
	move.l	(sp)+, d0
	bra	.pexec_exit

; ====================================================================
; .Fsfirst — start a directory iteration
; Args: 8(a0) = pattern ptr, 12(a0) = attribs.w
;
; Calls Fgetdta (with reentry locked) to learn the caller's DTA
; address, ships the pattern + DTA pointer + attribs to the RP, and
; copies the populated DTA back into the caller's DTA buffer.
; ====================================================================
.Fsfirst:
	move.l	8(a0), a4			; pattern
	move.w	12(a0), d4			; attribs

	; Drive-letter check (manual: source's macro doesn't fully fit).
	cmp.b	#':', 1(a4)
	bne.s	.Fsfirst_check_current
	move.b	(a4), d0
	and.b	#$DF, d0			; "c:" is C: too, as for TOS
	cmp.b	(SHARED_VARIABLES+3+(SHARED_VAR_DRIVE_LETTER*4)), d0
	bne	.exec_old_handler
	bra.s	.Fsfirst_get_dta
.Fsfirst_check_current:
	detect_emulated_drive

.Fsfirst_get_dta:
	reentry_gem_lock
	move.w	#GEMDOS_Fgetdta, -(sp)
	trap	#1
	addq.l	#2, sp
	move.l	d0, -(sp)
	reentry_gem_unlock

	move.l	(sp), d3			; d3 = caller DTA addr
	; d5 carried the address of the file specification, which the RP only ever
	; traced: the string itself goes in the buffer. Say who is searching
	; instead, so a search this process abandons ends when the process does.
	; .run_basepage answers in d4, where the attributes are, hence the exg.
	move.l	d4, d5
	bsr	.run_basepage
	exg	d4, d5				; d4 attributes again, d5 the basepage
	send_write_sync CMD_FSFIRST_CALL, 192

	bra	.populate_fsdta

; ====================================================================
; .Fsnext — continue a directory iteration
; Args: implicit, the current DTA from Fgetdta. We re-fetch it and ship
; it as d3 so the RP can look up the iteration state by DTA address.
; ====================================================================
.Fsnext:
	reentry_gem_lock
	move.w	#GEMDOS_Fgetdta, -(sp)
	trap	#1
	addq.l	#2, sp
	move.l	d0, -(sp)
	reentry_gem_unlock

	; If the DTA isn't one of our searches, bail. The RP marks every DTA
	; it fills.
	move.l	(sp), a0
	cmp.l	#DTA_MAGIC, DTA_MAGIC_OFFSET(a0)	; Is this one of our searches?
	bne.s	.Fsnext_bypass

	move.l	(sp), d3
	send_sync CMD_FSNEXT_CALL, 4

	bra.s	.populate_fsdta

.Fsnext_bypass:
	move.l	(sp)+, d0
	bra	.exec_old_handler

; ====================================================================
; .populate_fsdta — shared tail for Fsfirst/Fsnext
;
; The caller pushed the DTA address; we copy DTA_SIZE bytes from the
; shared region into it (or only mark it on a miss), and rte with the
; appropriate status. The current drive is left as it was.
; ====================================================================
.populate_fsdta:
	move.l	(sp)+, a5			; caller DTA addr
	move.w	GEMDRIVE_DTA_F_FOUND, d0
	tst.w	d0
	bne.s	.populate_fsdta_empty

	lea	GEMDRIVE_DTA_TRANSFER, a4
	moveq.l	#DTA_SIZE-1, d2
.populate_fsdta_copy:
	move.b	(a4)+, (a5)+
	dbf	d2, .populate_fsdta_copy

	moveq.l	#0, d0
	return_rte

.populate_fsdta_empty:
	move.l	d0, -(sp)
	move.l	a5, d3
	; The search is over. Leave the caller's DTA alone and only mark it as ours,
	; so a repeated Fsnext is answered here with "no more files": zeroing it took
	; the DND pointer TOS 1.00 and 1.02 keep at offset 16 with it.
	move.l	#DTA_MAGIC, DTA_MAGIC_OFFSET(a5)

	send_sync CMD_DTA_RELEASE_CALL, 4

	move.l	(sp)+, d0
	ext.l	d0
	return_rte

; Z set when the current GEMDOS drive is the emulated one (detect_emulated_drive).
; Calls Dgetdrv with reentry locked. Clobbers d0 and a0-a3: it sends commands,
; and send_sync saves d1-d7 only.
current_drive_is_emulated:
	reentry_gem_lock
	move.w	#GEMDOS_Dgetdrv, -(sp)
	trap	#1
	addq.l	#2, sp
	move.l	d0, -(sp)
	reentry_gem_unlock
	move.l	(sp)+, d0
	and.l	#$FFFF, d0
	cmp.l	(SHARED_VARIABLES+(SHARED_VAR_DRIVE_NUMBER*4)), d0
	rts

; Pull in the shared protocol functions LOCAL to gemdrive.o so the
; entire request path lives inside the relocated blob and runs from
; RAM. Same approach as md-drives-emulator's per-module .s files.
	include	"inc/sidecart_functions.s"

; End-of-file sentinel.
gemdrive_end:
	even
	dc.l $DEADFFFF
	dc.l 0
