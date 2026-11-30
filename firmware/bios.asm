;; Primitives ROM for the real Pico, standing in for the Java project's own
;; BIOS.asm (modules/cpu/6502/src/main/asm/BIOS.asm) - same frozen jump-
;; table ABI (addresses and calling convention copied exactly from that
;; file's own header comment), so monitor.asm (copied verbatim from there)
;; needs zero changes. Only PUTCH/GETCH are real; everything disk/video-
;; related is a safe stub, since neither exists on this port yet - see
;; that file's own header comment on which stub shapes are actually safe
;; (none of SELECT/RESTORE/FORMAT_TRACK/WRITE_SECTOR ever check a return
;; value; VIDEO_INIT/GOTOXY are called at most once and GOTOXY never at
;; all).
CPU 6502
OUTPUT HEX

;; Real ConsoleUart register addresses (see pico-emu-6502/firmware/main.c's
;; own Bus wiring) - free MMIO space nothing else in monitor.asm touches.
CONSOLE_STATUS = $9000
CONSOLE_DATA   = $9001
STATUS_RX_READY = $01

;; monitor.asm's own zero-page ADDRLO/ADDRHI (parsed destination address),
;; reused here exactly as BIOS_READ_SECTOR's calling convention documents.
ADDRLO = $01
ADDRHI = $02

	* = $F000
	JMP DO_PUTCH
	* = $F003
	JMP DO_GETCH
	* = $F006
	RTS			;; BIOS_SELECT - no real drive to select yet
	* = $F009
	JMP DO_READ_SECTOR
	* = $F00C
	RTS			;; BIOS_WRITE_SECTOR - no real disk to write to yet
	* = $F00F
	RTS			;; BIOS_FORMAT_TRACK - no real disk to format yet
	* = $F012
	RTS			;; BIOS_RESTORE - no real drive to home yet
	* = $F015
	RTS			;; BIOS_VIDEO_INIT - no video hardware yet
	* = $F018
	RTS			;; BIOS_GOTOXY - never actually called by monitor.asm

	* = $F020

;; monitor.asm's own NEWLINE sends bare $0A (LF) - fine for the Java
;; version's Swing text console, which doesn't care about carriage
;; position, but a real dumb serial terminal (screen/minicom) needs an
;; explicit $0D (CR) too, or the cursor just drops a row without
;; returning to column 0 - confirmed on real hardware: every line of H's
;; output staircased one column further right than the last. Translated
;; here, at the hardware layer, rather than touching monitor.asm (kept
;; verbatim) or relying on a particular terminal's own CR-on-LF setting.
DO_PUTCH CMP #$0A
	BNE DP_SEND
	PHA
	LDA #$0D
	STA CONSOLE_DATA
	PLA
DP_SEND	STA CONSOLE_DATA
	RTS

DO_GETCH LDA CONSOLE_STATUS
	AND #STATUS_RX_READY
	BEQ DO_GETCH		;; blocks until a byte is ready, same as the real convention
	LDA CONSOLE_DATA
	RTS

;; Fills the 128-byte destination with a fixed placeholder byte (CP/M's
;; own "empty" convention elsewhere in this codebase, see monitor.asm's
;; DI_FORMAT) instead of leaving whatever was already in memory - so a D
;; dump after an L visibly shows placeholder content, not silently stale
;; bytes. Track/sector (A/X) are ignored - every "sector" reads the same.
DO_READ_SECTOR LDY #0
DRS_LOOP LDA #$E5
	STA (ADDRLO),Y
	INY
	CPY #128
	BNE DRS_LOOP
	RTS
