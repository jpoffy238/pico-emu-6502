;; Primitives ROM for the real Pico, standing in for the Java project's own
;; BIOS.asm (modules/cpu/6502/src/main/asm/BIOS.asm) - same frozen jump-
;; table ABI (addresses and calling convention copied exactly from that
;; file's own header comment), so monitor.asm (copied verbatim from there)
;; needs zero changes. PUTCH/GETCH/SELECT/RESTORE/READ_SECTOR/
;; WRITE_SECTOR/FORMAT_TRACK are all real now. VIDEO_INIT/GOTOXY are real
;; too, but not by emulating the real VideoController hardware (no video
;; RAM/CRTC exists on this port) - instead they write standard VT100/ANSI
;; escape sequences straight out the same console UART PUTCH already uses,
;; since whatever real terminal program is on the other end (minicom/
;; screen/PuTTY/etc.) already understands them. Needed by real full-screen
;; C programs like EDIT.COM (modules/cpu/c-shared/edit.c's own gotoxy()-
;; style calls) - monitor.asm itself still never calls either.
CPU 6502
OUTPUT HEX

;; Real ConsoleUart register addresses (see pico-emu-6502/firmware/main.c's
;; own Bus wiring) - free MMIO space nothing else in monitor.asm touches.
CONSOLE_STATUS = $9000
CONSOLE_DATA   = $9001
STATUS_RX_READY = $01

;; edit.c's own arrow/page-key codes (bios.h) - only ever produced by the
;; Java project's Swing KeyListener there, which has no equivalent here.
;; DO_GETCH below translates real VT100 escape sequences into these so
;; edit.c needs no changes at all, same as GOTOXY.
KEY_UP        = $80
KEY_DOWN      = $81
KEY_LEFT      = $82
KEY_RIGHT     = $83
KEY_PAGE_UP   = $84
KEY_PAGE_DOWN = $85

;; GETCH_TRY's bounded-poll iteration count (see its own comment) - tuned
;; generously past a real escape sequence's own byte-arrival time at this
;; console's baud rate, nowhere near how long a human pause between
;; keystrokes takes. Tune on real hardware if arrow keys ever get missed
;; (too short) or a lone Escape press feels sluggish (too long).
ESC_TIMEOUT = 10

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

;; DO_PUTCH's own scratch: tracks whether the last byte sent completed a
;; line break from a bare CR (1) or a bare LF (2), so a genuine CRLF/LFCR
;; pair arriving one byte later doesn't get double-counted into two line
;; breaks - see DO_PUTCH's own header comment. ($0B is GX_COL's, below; $00-$08 are monitor.asm's.)
PC_NL_STATE = $0C

;; DO_GOTOXY's own scratch: stages the column parameter (arrives in X)
;; while the row is printed first - free zero-page byte, clear of
;; ADDRLO/ADDRHI above and of bdos.cfg's cc65 ZEROPAGE segment (starts at
;; $11, used by the separately cl65-compiled bdos.c/bios_glue.s).
GX_COL = $0B

;; DO_GETCH's own scratch: saves the caller's X/Y across the escape-sequence
;; path, which uses both as GETCH_TRY's timeout counters. $09/$0A - clear of
;; monitor.asm's $00-$08 and of bdos.cfg's cc65 ZEROPAGE (starts at $11).
GC_SAVE_X = $09
GC_SAVE_Y = $0A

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
	JMP DO_VIDEO_INIT	;; BIOS_VIDEO_INIT - VT100 clear-screen + home cursor
	* = $F018
	JMP DO_GOTOXY		;; BIOS_GOTOXY - VT100 CSI cursor-position

	* = $F020

;; monitor.asm's own NEWLINE sends bare $0A (LF) - fine for the Java
;; version's Swing text console, which doesn't care about carriage
;; position, but a real dumb serial terminal (screen/minicom) needs an
;; explicit $0D (CR) too, or the cursor just drops a row without
;; returning to column 0 - confirmed on real hardware: every line of H's
;; output staircased one column further right than the last.
;;
;; Also handles the mirror case: edit.c's own save_file() writes bare CR
;; only between lines ("matching real CP/M text files" - see that file's
;; own comment), which needs the missing LF injected AFTER it instead.
;; Confirmed on real hardware via CCP's TYPE command: every line of a
;; bare-CR file overwrote the one before it, cursor returning to column 0
;; but never advancing - the same family of bug as the LF case above,
;; just the opposite byte missing.
;;
;; Naively injecting a partner byte for EVERY bare CR and EVERY bare LF
;; would double up on a file that already has real CRLF (or LFCR) pairs -
;; each such pair would turn into a CR, an injected LF, THEN the file's
;; own real LF, producing two line breaks for one. PC_NL_STATE avoids
;; this: after completing a line break from a bare CR, it remembers to
;; swallow (not re-complete) an LF arriving immediately next, and
;; symmetrically for a bare LF swallowing a following CR - exactly the
;; same CRLF/LFCR pairing edit.c's own line-reading code already performs
;; when parsing a file back in, just done here one byte at a time on the
;; way out instead. Any ordinary (non-CR/LF) byte resets the state, since
;; only an *immediately adjacent* partner byte counts as a pair.
;; Preserves X and Y (only A is clobbered): monitor.asm's D command keeps its
;; line counter in X and READLINE keeps its buffer index in Y across BIOS_PUTCH
;; calls, so using X as scratch here - as an earlier version did - made D run
;; far past its 16 lines.
DO_PUTCH CMP #$0D		;; CR?
	BEQ DP_CR
	CMP #$0A		;; LF?
	BEQ DP_LF
	PHA			;; ordinary byte: reset pairing state, then send it
	LDA #0
	STA PC_NL_STATE
	PLA
	STA CONSOLE_DATA
	RTS
DP_CR	LDA PC_NL_STATE
	CMP #2			;; second half of an LFCR pair already completed?
	BEQ DP_SWALLOW
	LDA #1			;; completed via CR - swallow a following LF
	JMP DP_EMIT_PAIR
DP_LF	LDA PC_NL_STATE
	CMP #1			;; second half of a CRLF pair already completed?
	BEQ DP_SWALLOW
	LDA #2			;; completed via LF - swallow a following CR
DP_EMIT_PAIR STA PC_NL_STATE
	LDA #$0D
	STA CONSOLE_DATA
	LDA #$0A
	STA CONSOLE_DATA
	RTS
DP_SWALLOW LDA #0
	STA PC_NL_STATE
	RTS

;; ---- A real VT100 terminal sends arrow/page keys as multi-byte escape
;;      sequences (ESC [ A/B/C/D for up/down/right/left, ESC [ 5 ~ / ESC
;;      [ 6 ~ for PgUp/PgDn) - translates exactly those 6 into edit.c's
;;      own KEY_* codes above. Anything else starting with ESC (including
;;      a lone Escape press, or an unrecognized sequence) just falls back
;;      to returning its own last byte - this is a minimal translator for
;;      what edit.c actually uses, not a full VT100 input parser. ----
;;      Preserves X and Y (only A is clobbered): monitor.asm's READLINE keeps its
;;      buffer index in Y across BIOS_GETCH, and the escape path below runs
;;      GETCH_TRY, which uses X/Y as timeout counters - so those are saved/restored
;;      around it.
DO_GETCH LDA CONSOLE_STATUS
	AND #STATUS_RX_READY
	BEQ DO_GETCH		;; blocks until a byte is ready, same as the real convention
	LDA CONSOLE_DATA
	CMP #$1B		;; ESC?
	BNE GC_RET
	STX GC_SAVE_X
	STY GC_SAVE_Y
	JSR GC_SEQ		;; translate the escape sequence; result in A
	LDX GC_SAVE_X
	LDY GC_SAVE_Y
GC_RET	RTS

GC_SEQ	JSR GETCH_TRY		;; peek for '[' - bounded, won't hang on a lone Escape
	BCS GC_ESC		;; timed out: nothing followed, it was just Escape
	CMP #'['
	BNE GC_DONE		;; not a CSI sequence - return this byte as-is
	JSR GETCH_TRY		;; peek for the final letter/digit
	BCS GC_BRACKET		;; timed out after '[' - return '[' itself
	CMP #'A'
	BEQ GC_UP
	CMP #'B'
	BEQ GC_DOWN
	CMP #'C'
	BEQ GC_RIGHT
	CMP #'D'
	BEQ GC_LEFT
	CMP #'5'
	BEQ GC_PGUP
	CMP #'6'
	BEQ GC_PGDN
	JMP GC_DONE		;; unrecognized CSI final byte - return it as-is
GC_UP	LDA #KEY_UP
	JMP GC_DONE
GC_DOWN	LDA #KEY_DOWN
	JMP GC_DONE
GC_RIGHT LDA #KEY_RIGHT
	JMP GC_DONE
GC_LEFT	LDA #KEY_LEFT
	JMP GC_DONE
GC_PGUP	JSR GETCH_TRY		;; consume the trailing '~' if it shows up in time
	LDA #KEY_PAGE_UP
	JMP GC_DONE
GC_PGDN	JSR GETCH_TRY		;; consume the trailing '~' if it shows up in time
	LDA #KEY_PAGE_DOWN
	JMP GC_DONE
GC_ESC	LDA #$1B
	JMP GC_DONE
GC_BRACKET LDA #'['
GC_DONE	RTS

;; ---- Tries to read one byte from the console UART without blocking
;;      forever - see DO_GETCH's own comment for why. Returns: carry
;;      clear + byte in A if one arrived within ESC_TIMEOUT*256 polls;
;;      carry set (A undefined) on timeout. Clobbers X/Y - DO_GETCH saves and
;;      restores them around its escape path. ----
GETCH_TRY LDY #0
GT_OUTER LDX #0
GT_INNER LDA CONSOLE_STATUS
	AND #STATUS_RX_READY
	BNE GT_GOT
	INX
	BNE GT_INNER
	INY
	CPY #ESC_TIMEOUT
	BNE GT_OUTER
	SEC
	RTS
GT_GOT	LDA CONSOLE_DATA
	CLC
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

;; ---- one-time setup: clears the real terminal screen and homes the
;;      cursor (VT100 "ESC [ 2 J" then "ESC [ H"), standing in for what
;;      the real VideoController hardware's reset would do. ----
DO_VIDEO_INIT LDA #$1B		;; ESC
	JSR DO_PUTCH
	LDA #'['
	JSR DO_PUTCH
	LDA #'2'
	JSR DO_PUTCH
	LDA #'J'
	JSR DO_PUTCH
	LDA #$1B		;; ESC
	JSR DO_PUTCH
	LDA #'['
	JSR DO_PUTCH
	LDA #'H'
	JMP DO_PUTCH		;; tail call

;; ---- A = row (0-based), X = col (0-based) - moves the real terminal's
;;      cursor via a standard VT100 CSI sequence: "ESC [ row+1 ; col+1 H"
;;      (VT100 rows/cols are 1-based). Stages X into GX_COL since the row
;;      is printed first and PR_DEC2 below clobbers X as its own scratch. ----
DO_GOTOXY STX GX_COL
	CLC
	ADC #1
	PHA
	LDA #$1B		;; ESC
	JSR DO_PUTCH
	LDA #'['
	JSR DO_PUTCH
	PLA
	JSR PR_DEC2
	LDA #';'
	JSR DO_PUTCH
	LDA GX_COL
	CLC
	ADC #1
	JSR PR_DEC2
	LDA #'H'
	JMP DO_PUTCH		;; tail call

;; ---- prints A as decimal, no leading zeros - assumes A is 0..99 (true
;;      for every row+1/col+1 DO_GOTOXY above ever passes it). Clobbers X. ----
PR_DEC2	LDX #0
PRD_TENS CMP #10
	BCC PRD_UNITS
	SEC
	SBC #10
	INX
	JMP PRD_TENS
PRD_UNITS CPX #0
	BEQ PRD_SKIP_TENS
	PHA
	TXA
	CLC
	ADC #'0'
	JSR DO_PUTCH
	PLA
PRD_SKIP_TENS CLC
	ADC #'0'
	JMP DO_PUTCH		;; tail call
