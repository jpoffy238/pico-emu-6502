; ca65 glue bridging C to this port's bios.asm fixed-address jump table -
; a trimmed port of the real project's own bios_glue.s (modules/cpu/6502/
; src/main/c/bios_glue.s). Deliberately NOT a verbatim copy: this port's
; bios.asm has no BIOS_GRAPHICS_MODE/BIOS_SET_PIXEL/BIOS_GET_TIME slots at
; all (no video/pixel/RTC hardware exists here - its own jump table stops
; at BIOS_GOTOXY, $F018), so the real file's glue for those would JMP into
; whatever zero-filled gap or unrelated code happens to sit past $F018
; instead of a real implementation. Every primitive bdos.c itself calls
; (bios_set_buffer/bios_set_x/bios_read_sector/bios_write_sector) is here,
; plus the rest of what this port's bios.asm DOES implement, so this one
; file stays reusable for a future C program (CCP.COM) the same way the
; real project's own bios_glue.s is shared across every app - see
; bios_glue.s/.c's own role in that project's Makefile.
;
; cc65 prefixes C-level identifiers with "_" when emitting/linking against
; assembly - bios_putch (C) <-> _bios_putch (here).

BIOS_PUTCH        = $F000
BIOS_GETCH        = $F003
BIOS_SELECT       = $F006
BIOS_READ_SECTOR  = $F009
BIOS_WRITE_SECTOR = $F00C
BIOS_FORMAT_TRACK = $F00F
BIOS_RESTORE      = $F012
BIOS_GOTOXY       = $F018

; zero page: shared ABI with bios.asm/monitor.asm - the sector-buffer
; address parameter for BIOS_READ_SECTOR/BIOS_WRITE_SECTOR.
ADDRLO = $01
ADDRHI = $02

.export _bios_putch, _bios_getch, _bios_select
.export _bios_set_buffer, _bios_set_x
.export _bios_read_sector, _bios_write_sector, _bios_format_track
.export _bios_restore
.export _bios_gotoxy

; Glue-owned staging byte for the second hardware parameter - not part of
; the bios.asm/monitor.asm ABI, just this glue layer's own scratch. Lives
; wherever bdos.cfg places the ZEROPAGE segment.
.segment "ZEROPAGE"
staged_x: .res 1

.segment "CODE"

; void __fastcall__ bios_putch(char c) - c arrives in A
_bios_putch:
	jsr BIOS_PUTCH
	rts

; char bios_getch(void) - return value goes out in A
_bios_getch:
	jmp BIOS_GETCH		; tail call - its own RTS returns to our caller

; void __fastcall__ bios_select(unsigned char drive) - drive in A
_bios_select:
	jsr BIOS_SELECT
	rts

; void __fastcall__ bios_set_buffer(void *ptr) - pointer in A (low) / X (high)
_bios_set_buffer:
	sta ADDRLO
	stx ADDRHI
	rts

; void __fastcall__ bios_set_x(unsigned char value) - value in A
_bios_set_x:
	sta staged_x
	rts

; void __fastcall__ bios_read_sector(unsigned char track) - track in A
_bios_read_sector:
	ldx staged_x
	jsr BIOS_READ_SECTOR
	rts

; void __fastcall__ bios_write_sector(unsigned char track) - track in A
_bios_write_sector:
	ldx staged_x
	jsr BIOS_WRITE_SECTOR
	rts

; void __fastcall__ bios_format_track(unsigned char track) - track in A
_bios_format_track:
	ldx staged_x
	jsr BIOS_FORMAT_TRACK
	rts

; void bios_restore(void) - no parameters
_bios_restore:
	jmp BIOS_RESTORE	; tail call

; void __fastcall__ bios_gotoxy(unsigned char row) - row in A, col staged via
; bios_set_x() first (same "A = track, X = sector"-style pairing as
; bios_read_sector() above). This port's own BIOS_GOTOXY is just an RTS
; stub (no video hardware), so calling this is harmless but does nothing.
_bios_gotoxy:
	ldx staged_x
	jsr BIOS_GOTOXY
	rts
