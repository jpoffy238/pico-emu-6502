;; Primitives ROM for the real Pico, standing in for the Java project's own
;; BIOS.asm (modules/cpu/6502/src/main/asm/BIOS.asm) - same frozen jump-
;; table ABI (addresses and calling convention copied exactly from that
;; file's own header comment), so monitor.asm (copied verbatim from there)
;; needs zero changes. PUTCH/GETCH/SELECT/RESTORE/READ_SECTOR/
;; WRITE_SECTOR/FORMAT_TRACK are all real now; VIDEO_INIT/GOTOXY stay
;; stubbed - no video hardware exists on this port, and GOTOXY is never
;; even called by monitor.asm.
CPU 6502
OUTPUT HEX

;; Real ConsoleUart register addresses (see pico-emu-6502/firmware/main.c's
;; own Bus wiring) - free MMIO space nothing else in monitor.asm touches.
CONSOLE_STATUS = $9000
CONSOLE_DATA   = $9001
STATUS_RX_READY = $01

;; A second ConsoleUart instance (same register contract, see
;; main.c) wired to UART1/GP4/GP5 instead of UART0/GP0/GP1 - the real
;; disk link, talking to disk_server.py on the Raspberry Pi. See that
;; script's own header for the 5-command protocol this implements.
DISK_STATUS = $9002
DISK_DATA   = $9003

CMD_SELECT  = $01
CMD_RESTORE = $02
CMD_READ    = $03
CMD_WRITE   = $04
CMD_FORMAT  = $05

;; monitor.asm's own zero-page ADDRLO/ADDRHI (parsed destination address),
;; reused here exactly as BIOS_READ_SECTOR's calling convention documents.
ADDRLO = $01
ADDRHI = $02

;; Disk-protocol scratch, zero page - free past monitor.asm's own highest
;; byte (EXEC_RTS, $08). DISK_PARAM holds whichever of sector/fill byte
;; the current command needs (the two are never live at the same time).
DISK_TRACK = $09
DISK_PARAM = $0A

	* = $F000
	JMP DO_PUTCH
	* = $F003
	JMP DO_GETCH
	* = $F006
	JMP DO_SELECT
	* = $F009
	JMP DO_READ_SECTOR
	* = $F00C
	JMP DO_WRITE_SECTOR
	* = $F00F
	JMP DO_FORMAT_TRACK
	* = $F012
	JMP DO_RESTORE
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

;; ---- send one byte (A) to the disk UART ----
DISK_PUT STA DISK_DATA
	RTS

;; ---- block until a byte is ready on the disk UART, return it in A.
;;      Same shape as DO_GETCH's console-link polling loop. See board.h's
;;      own DISK_UART_BAUD_RATE comment for why this link runs at 9600,
;;      not 115200 - this loop (interpreted, not real hardware) can't
;;      reliably keep up with the UART's 32-byte hardware RX FIFO at the
;;      faster rate. ----
DISK_GET LDA DISK_STATUS
	AND #STATUS_RX_READY
	BEQ DISK_GET
	LDA DISK_DATA
	RTS

;; ---- A = drive (0-7). Every response is a single status byte - see
;;      disk_server.py's own protocol comment - read and discarded here,
;;      same as the real calling convention (no return value). ----
DO_SELECT PHA			;; A holds the drive number on entry
	LDA #CMD_SELECT
	JSR DISK_PUT
	PLA
	JSR DISK_PUT
	JSR DISK_GET		;; status, ignored
	RTS

;; ---- no parameters. ----
DO_RESTORE LDA #CMD_RESTORE
	JSR DISK_PUT
	JSR DISK_GET		;; status, ignored
	RTS

;; ---- A = track, X = sector, ADDRLO/ADDRHI = destination. The response
;;      is always status + 128 data bytes, even on error (disk_server.py
;;      sends 128 filler bytes then), so this never needs to branch on
;;      response length. ----
DO_READ_SECTOR STA DISK_TRACK
	STX DISK_PARAM
	LDA #CMD_READ
	JSR DISK_PUT
	LDA DISK_TRACK
	JSR DISK_PUT
	LDA DISK_PARAM
	JSR DISK_PUT
	JSR DISK_GET		;; status, ignored
	LDY #0
DRS_LOOP JSR DISK_GET
	STA (ADDRLO),Y
	INY
	CPY #128
	BNE DRS_LOOP
	RTS

;; ---- A = track, X = sector, ADDRLO/ADDRHI = source. ----
DO_WRITE_SECTOR STA DISK_TRACK
	STX DISK_PARAM
	LDA #CMD_WRITE
	JSR DISK_PUT
	LDA DISK_TRACK
	JSR DISK_PUT
	LDA DISK_PARAM
	JSR DISK_PUT
	LDY #0
DWS_LOOP LDA (ADDRLO),Y
	JSR DISK_PUT
	INY
	CPY #128
	BNE DWS_LOOP
	JSR DISK_GET		;; status, ignored
	RTS

;; ---- A = track, X = fill byte. ----
DO_FORMAT_TRACK STA DISK_TRACK
	STX DISK_PARAM
	LDA #CMD_FORMAT
	JSR DISK_PUT
	LDA DISK_TRACK
	JSR DISK_PUT
	LDA DISK_PARAM
	JSR DISK_PUT
	JSR DISK_GET		;; status, ignored
	RTS
