;; Stands in for the Java project's own compiled BDOS ROM (bdos.c, a real
;; CP/M-style directory/file-record reader, see modules/cpu/6502/src/main/
;; c) - just enough to make monitor.asm's B (boot) command fail the same
;; graceful way it already does for a genuinely missing file, since there's
;; no real disk on this port yet. A separate file/assembly from bios.asm
;; (own tiny HEX output, own cpu6502_load() call in main.c) because $A006
;; is ~20KB away from bios.asm's own $F000 - folding them together would
;; make hex_to_c.py's simple "zero-fill the gap" approach produce a huge
;; generated array for no reason.
;;
;; monitor.asm's DI_BOOT: `JSR BDOS_FIND_FILE \ CMP #0 \ BEQ DB_NOTFOUND`
;; - A=0 takes that existing not-found path (prints "?", returns to the
;; prompt) unchanged. BDOS_READ_RECORD is never actually reached, since
;; FIND_FILE always fails first, but is defined anyway for ABI completeness.
CPU 6502
OUTPUT HEX

	* = $A006
	LDA #0
	RTS			;; BDOS_FIND_FILE - always "not found"
	* = $A009
	LDA #0
	RTS			;; BDOS_READ_RECORD - unreachable; present for ABI completeness
