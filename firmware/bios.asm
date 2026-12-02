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

;; FloppyUartDevice registers (see pico-emu-common's own
;; floppy_uart_device.h) - a real WD179x-style floppy controller wired to
;; UART1/GP4/GP5 instead of UART0/GP0/GP1, talking to disk_server.py on
;; the Raspberry Pi. Same register layout/semantics as the Java project's
;; own FloppyController.java (see its class comment) - that's what lets
;; DO_SELECT/DO_READ_SECTOR/DO_WRITE_SECTOR/DO_FORMAT_TRACK/DO_RESTORE
;; below be near-verbatim ports of the real BIOS.asm instead of a bespoke
;; protocol: this file never needs to know there's a serial link behind
;; these registers at all, same as real hardware wouldn't.
FD_STATUS = $9002		;; status (read) / command (write)
FD_TRACK  = $9003
FD_SECTOR = $9004
FD_DATA   = $9005
FD_DRIVE  = $9006

;; monitor.asm's own zero-page ADDRLO/ADDRHI (parsed destination address),
;; reused here exactly as BIOS_READ_SECTOR's calling convention documents.
ADDRLO = $01
ADDRHI = $02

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

;; ---- A = drive (0-7). FloppyUartDevice's own write8() handler does the
;;      real SELECT round trip with disk_server.py synchronously, inside
;;      this one register write - see that device's header for why. ----
DO_SELECT STA FD_DRIVE
	RTS

;; ---- A = track, X = sector, ADDRLO/ADDRHI = destination. The Read
;;      Sector command loads its whole 128-byte buffer synchronously (the
;;      real wire round trip happens entirely inside the FD_STATUS write
;;      below, in native C, not interpreted 6502 instructions - see
;;      floppy_uart_device.h), so this can just drain FD_DATA in a tight
;;      loop - no polling needed, same shape as the real BIOS.asm. ----
DO_READ_SECTOR STA FD_TRACK
	STX FD_SECTOR
	LDA #$80
	STA FD_STATUS
	LDY #0
DRS_LOOP LDA FD_DATA
	STA (ADDRLO),Y
	INY
	CPY #128
	BNE DRS_LOOP
	RTS

;; ---- A = track, X = sector, ADDRLO/ADDRHI = source. Mirrors
;;      DO_READ_SECTOR in reverse - feeding FD_DATA drives the real Write
;;      Sector transfer, which FloppyUartDevice flushes to the real disk
;;      server on the 128th byte. ----
DO_WRITE_SECTOR STA FD_TRACK
	STX FD_SECTOR
	LDA #$A0
	STA FD_STATUS
	LDY #0
DWS_LOOP LDA (ADDRLO),Y
	STA FD_DATA
	INY
	CPY #128
	BNE DWS_LOOP
	RTS

;; ---- A = track, X = fill byte. One track only - a caller wanting the
;;      whole disk formatted loops over tracks itself (see monitor.asm's
;;      F command). Runs to completion synchronously, so there's no real
;;      BUSY period to poll. ----
DO_FORMAT_TRACK STA FD_TRACK
	STX FD_DATA
	LDA #$F0
	STA FD_STATUS
	RTS

;; ---- home the selected drive's head to track 0. No parameters. ----
DO_RESTORE LDA #$00
	STA FD_STATUS
	RTS
