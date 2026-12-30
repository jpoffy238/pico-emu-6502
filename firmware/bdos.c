/* BDOS: the filesystem logic (directory scan, find file by name, read a
 * file's content record by record) - moved here out of ccp.c, ported
 * originally from CpmFileSystem.java (modules/Disk), which remains the
 * validated reference for this on-disk format.
 *
 * Lives in its own ROM, not loaded as part of a boot image the way CCP.COM
 * is - a boot image is capped at whatever fits in a few dozen sectors on
 * track 0 (moot now that B finds CCP.COM by name instead of loading a raw
 * image, but it's exactly the cap that motivated this move in the first
 * place), while ROM has no such budget. Every program that needs this logic
 * (CCP.COM today, whatever else later) calls it through a fixed jump table
 * (see bdos_jumptable.s) instead of duplicating it.
 *
 * Called two ways, both external to this compiled binary - BDOS.bin/BDOS.ihx
 * is never linked together with a caller, since they're separate cl65/SDCC
 * builds:
 *   - MONITOR.asm (hand assembly, 6502 side only so far) JSRs straight to
 *     the fixed jump-table addresses.
 *   - Any cc65- or SDCC-compiled program (ccp.c, say) calls through
 *     bdos_glue.s/bdos_glue.asm's thin stubs, declared in bdos.h - from
 *     that program's own C code, it looks like an ordinary function call.
 *
 * ADDRLO/ADDRHI is the same pointer-staging pair bios_set_buffer() already
 * uses for BIOS_READ_SECTOR/WRITE_SECTOR - reused here for a different
 * purpose depending on the call (input filename for bdos_find_file(),
 * output destination for bdos_next_entry()/bdos_read_record()) rather than
 * adding a second pointer ABI. TRANSFER reads it back as an actual pointer
 * value: on either CPU (both little-endian), the low byte at ADDRLO and
 * high byte at ADDRLO+1 is exactly how a pointer is represented in memory,
 * so treating that address as an "unsigned char **" and dereferencing it
 * reconstructs whatever bios_set_buffer() staged there. The address itself
 * differs per CPU (6502's own zero page $01 vs a safe Z80 RAM scratch byte
 * well clear of SDCC's own reset-vector/RST-trampoline/crt0 regions -
 * $0000-$003F and $0100-$010F, see bios_glue.asm) - #ifdef'd below.
 *
 * Stateful, matching how real CP/M's BDOS worked: bdos_rewind_dir()/
 * bdos_next_entry() track a directory scan position across calls, and
 * bdos_find_file()/bdos_read_record() track a "currently open file" (its
 * block list and remaining record count) across calls - both state blocks
 * are plain C statics here, there being only ever one caller active at a
 * time (BDOS is called like a subroutine, not run concurrently with
 * anything).
 *
 * main() is never actually entered - nothing JSRs/CALLs to this ROM's
 * reset-style entry point, only to the jump table's individual slots - but
 * cc65's crt0 startup unconditionally expects a _main symbol to link
 * against, so an unused stub satisfies the linker rather than fighting the
 * toolchain's standard build assumptions. SDCC's own --no-std-crt0 (used
 * for the Z80 build, see bdos_jumptable.asm) has no such requirement, but
 * the same harmless stub costs nothing either way. */
#include "bios.h"

#define BOOT_TRACKS 1
#define SECTORS_PER_TRACK 26
#define SECTORS_PER_BLOCK 8
#define DIR_SECTORS 16
#define ENTRIES_PER_SECTOR 4
#define ENTRY_SIZE 32
#define STATUS_EMPTY 0xE5
#define DIRECTORY_BLOCKS 2
#define MAX_BLOCKS_PER_FILE 16
/* (76 - BOOT_TRACKS) tracks * 26 sectors / SECTORS_PER_BLOCK, floor -
 * matches CpmFileSystem.totalBlocks(). Blocks 0 and 1 (DIRECTORY_BLOCKS)
 * are always "used" by the directory itself; a block pointer of 0 in an
 * FCB means "unused", so 0 doubles as next_free_block()'s "none left"
 * sentinel - consistent with that convention. */
#define TOTAL_BLOCKS 243

#ifndef TRANSFER	/* a host test supplies its own */
#ifdef __SDCC
#define TRANSFER (*(unsigned char **) 0x0040)
#else
#define TRANSFER (*(unsigned char **) 0x0001)
#endif
#endif

static unsigned char sector_buf[128];

/* directory scan position (bdos_rewind_dir/bdos_next_entry) */
static unsigned char dir_sector_index;
static unsigned char dir_entry_index;

/* the "currently open file" (bdos_find_file/bdos_read_record) - one extent's
 * worth of state at a time, not every extent's up front, even for a
 * multi-extent file: open_extent/open_extent_full track which extent this
 * is and whether it was full (128 records), so bdos_read_record() knows
 * whether to go looking for open_extent+1 once open_records_left hits 0, or
 * whether that's genuinely the end of the file. */
/* All of it is one structure so that bdos_save_file()/bdos_load_file() can
 * copy it out to a program and back, which is how several files are open at
 * once (blockio.c). The name comes first: blockio.c relies on that.
 *
 * dir_sector/dir_offset locate this extent's directory entry, extent_records
 * is how many records it holds, and positioned says there is a usable
 * position at all (not after a failed bdos_find_file() or bdos_seek()). The
 * position within the extent is extent_records - records_left. */
static struct {
	unsigned char name[11];
	unsigned char blocks[16];
	unsigned int records_left;
	unsigned char block_index;
	unsigned char sector_in_block;
	unsigned char extent;
	unsigned char extent_full;
	unsigned char dir_sector;
	unsigned char dir_offset;
	unsigned char extent_records;
	unsigned char positioned;
} current;

#define fcb_name             current.name
#define open_blocks          current.blocks
#define open_records_left    current.records_left
#define open_block_index     current.block_index
#define open_sector_in_block current.sector_in_block
#define open_extent          current.extent
#define open_extent_full     current.extent_full
#define open_dir_sector      current.dir_sector
#define open_dir_offset      current.dir_offset
#define open_extent_records  current.extent_records
#define open_positioned      current.positioned

/* the "currently being written" file (bdos_create_file/bdos_write_record) -
 * kept entirely separate from the read-side state above, even though CCP
 * never has both open at once in practice, so that a future program doing
 * a real read-and-write-at-once operation (unlike COPY, which fully reads
 * before it starts writing) wouldn't have the two interfere. write_entry
 * mirrors the on-disk 32-byte FCB format directly, so writing it out is a
 * straight copy rather than a field-by-field reassembly. */
static unsigned char write_entry[ENTRY_SIZE];
static unsigned char write_dir_sector;
static unsigned char write_dir_offset;
static unsigned char write_block_count;
static unsigned char write_active;
static unsigned char write_extent;
/* The name this write/delete/rename-old-name operation is looking for in
 * the directory - kept separate from fcb_name (below) for the same reason
 * write_entry etc. are kept separate from open_blocks etc.: a caller can
 * have a read in progress (bdos_find_file()/bdos_read_record(), using
 * fcb_name) and, without closing it, create/delete/rename a DIFFERENT file
 * partway through (edit.c's swap_page_out()/swap_page_in() does exactly
 * this, flushing its own swap file mid-load). Before this existed,
 * bdos_create_file()/bdos_delete_file()/bdos_rename_file() all reused
 * fcb_name directly, so that nested call silently overwrote the name the
 * in-progress read's own find_extent() was still using - harmless until the
 * read next needed to cross an extent boundary, at which point it searched
 * for the wrong file, found nothing, and the read quietly (and wrongly)
 * looked like end-of-file. Found 2026-11-20: editing c-shared/edit.c itself
 * (big enough to need 3 extents and enough page-swaps to clobber fcb_name
 * at least once before hitting the first boundary) truncated at exactly the
 * first extent/extent boundary, every time. */
static unsigned char write_fcb_name[11];

/* 1 bit per block, covering blocks 0-255 (TOTAL_BLOCKS is 243) - built
 * fresh by bdos_create_file() from a full directory scan, then kept in
 * sync as bdos_write_record() allocates more blocks for the same file. */
static unsigned char block_bitmap[32];

/* File-scope rather than locals deliberately (this goes for current.name
 * above and new_fcb_name below): B's boot sequence calls bdos_find_file()
 * before any program's crt0 has run, so cc65's software stack pointer is not
 * yet initialized by anything, and a local array would be allocated on it. */
/* bdos_rename_file()'s destination name - a second static for the same
 * uninitialized-sp-at-boot reason as fcb_name, even though rename is
 * never actually called at boot time; keeping both as statics (rather
 * than fcb_name plus a local for the other) is simpler than reasoning
 * about which of the two names is "the boot-sensitive one." The source
 * (old) name rename_extent() compares against is write_fcb_name, not
 * fcb_name - rename mutates the directory same as create/delete, so it
 * gets the same treatment. */
static unsigned char new_fcb_name[11];

/* Port of CpmFileSystem.readDataSector() - divides/mods by
 * SECTORS_PER_TRACK, which the 6502 has no native instruction for. */
static void read_data_sector(unsigned int index) {
	bios_set_buffer(sector_buf);
	bios_set_x(1 + index % SECTORS_PER_TRACK);
	bios_read_sector(BOOT_TRACKS + index / SECTORS_PER_TRACK);
}

/* Mirror of read_data_sector() for the write direction - writes sector_buf's
 * current content out, same (track, sector) mapping. */
static void write_data_sector(unsigned int index) {
	bios_set_buffer(sector_buf);
	bios_set_x(1 + index % SECTORS_PER_TRACK);
	bios_write_sector(BOOT_TRACKS + index / SECTORS_PER_TRACK);
}

static void mark_block_used(unsigned char block) {
	block_bitmap[block >> 3] |= (1 << (block & 7));
}

static unsigned char block_is_used(unsigned char block) {
	return block_bitmap[block >> 3] & (1 << (block & 7));
}

/* Rebuilds block_bitmap from a full directory scan - every block any
 * non-empty entry (of any extent) points to, plus the two directory blocks
 * themselves. Used by bdos_free_blocks() below. Deliberately NOT shared
 * with bdos_create_file(), even though its own scan builds the exact same
 * bitmap as a side effect - that scan also checks for an existing name and
 * finds a free directory entry in the same single pass, and calling this
 * separately from there would mean scanning the directory twice per file
 * creation instead of once. */
static void scan_used_blocks(void) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;

	for (i = 0; i < 32; i++) {
		block_bitmap[i] = 0;
	}
	mark_block_used(0);
	mark_block_used(1);

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY) {
				continue;
			}
			for (i = 0; i < 16; i++) {
				if (entry[16 + i] != 0) {
					mark_block_used(entry[16 + i]);
				}
			}
		}
	}
}

/* First block at or past DIRECTORY_BLOCKS not yet marked used, or 0 (never
 * a valid data block - see TOTAL_BLOCKS's comment) if the disk is full. */
static unsigned char next_free_block(void) {
	unsigned char block;
	for (block = DIRECTORY_BLOCKS; block < TOTAL_BLOCKS; block++) {
		if (!block_is_used(block)) {
			return block;
		}
	}
	return 0;
}

/* Read-modify-write: reloads the sector (to preserve its other 3 entries),
 * overwrites just this one's 32 bytes with write_entry, writes it back. */
static void write_directory_entry(unsigned char sector_index, unsigned char offset_in_sector) {
	unsigned char i;
	read_data_sector(sector_index);
	for (i = 0; i < ENTRY_SIZE; i++) {
		sector_buf[offset_in_sector * ENTRY_SIZE + i] = write_entry[i];
	}
	write_data_sector(sector_index);
}

/* Port of CpmFileSystem.encodeFileName() - "NAME" or "NAME.EXT" into the
 * 11-byte, space-padded, uppercase FCB name format. Silently truncates a
 * too-long name/extension rather than rejecting it, but rejects (returns 0,
 * leaving out_name untouched) a ':' anywhere in filename - that's the
 * drive-letter separator (try_drive_switch()/parse_drive_prefix() in
 * ccp.c), never a legal FCB character. Without this, a caller that hasn't
 * stripped a drive prefix - or was simply handed one, the way the pre-fix
 * cmd_copy() took "B:CCP.COM" as a literal destination name - would
 * silently get a working file named "B:CCP" instead of a clear error. */
static unsigned char encode_name(const char *filename, unsigned char *out_name) {
	unsigned char i;
	char c;
	const char *scan;

	for (scan = filename; *scan != '\0'; scan++) {
		if (*scan == ':') {
			return 0;
		}
	}

	for (i = 0; i < 11; i++) {
		out_name[i] = ' ';
	}
	i = 0;
	while (*filename != '\0' && *filename != '.' && i < 8) {
		c = *filename++;
		if (c >= 'a' && c <= 'z') {
			c -= ('a' - 'A');
		}
		out_name[i++] = c;
	}
	while (*filename != '\0' && *filename != '.') {
		filename++;
	}
	if (*filename == '.') {
		filename++;
		i = 0;
		while (*filename != '\0' && i < 3) {
			c = *filename++;
			if (c >= 'a' && c <= 'z') {
				c -= ('a' - 'A');
			}
			out_name[8 + i++] = c;
		}
	}
	return 1;
}

void bdos_rewind_dir(void) {
	dir_sector_index = 0;
	dir_entry_index = 0;
}

/* Advances to the next non-empty, first-extent (EX == 0) directory entry -
 * skipping STATUS_EMPTY ones and every extent past the first internally,
 * so a caller never needs to check for either - otherwise a multi-extent
 * file would show up once per extent instead of once. Copies the match
 * into the caller's ADDRLO/ADDRHI-staged 32-byte buffer. Returns 0 once
 * the whole directory has been scanned. */
unsigned char bdos_next_entry(void) {
	unsigned char *entry;
	/* Captured before any read_data_sector() call below, not after - that
	 * call stages its own sector_buf pointer via bios_set_buffer(), which
	 * overwrites the very same ADDRLO/ADDRHI the caller staged its
	 * destination buffer into. Reading TRANSFER too late would silently
	 * hand back BDOS's own sector buffer instead of the caller's. */
	unsigned char *dest = TRANSFER;
	unsigned char i;

	for (;;) {
		if (dir_sector_index >= DIR_SECTORS) {
			return 0;
		}
		if (dir_entry_index == 0) {
			read_data_sector(dir_sector_index);
		}
		entry = sector_buf + dir_entry_index * ENTRY_SIZE;
		dir_entry_index++;
		if (dir_entry_index >= ENTRIES_PER_SECTOR) {
			dir_entry_index = 0;
			dir_sector_index++;
		}
		if (entry[0] != STATUS_EMPTY && entry[12] == 0) {
			for (i = 0; i < ENTRY_SIZE; i++) {
				dest[i] = entry[i];
			}
			return 1;
		}
	}
}

/* Scans the whole directory for fcb_name (already encoded) at exactly the
 * given extent number. On a match, loads open_blocks/open_records_left/
 * open_extent_full from it (resetting the block/sector read position) and
 * returns 1; returns 0 if that file/extent combination doesn't exist. */
static unsigned char find_extent(unsigned char extent) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY || entry[12] != extent) {
				continue;
			}
			for (i = 0; i < 11 && entry[1 + i] == fcb_name[i]; i++) {
				/* comparing */
			}
			if (i == 11) {
				for (i = 0; i < 16; i++) {
					open_blocks[i] = entry[16 + i];
				}
				open_records_left = entry[15];
				open_extent_full = (entry[15] == 128);
				open_block_index = 0;
				open_sector_in_block = 0;
				open_extent = extent;
				open_extent_records = entry[15];
				open_dir_sector = sector_index;
				open_dir_offset = entry_index;
				open_positioned = 1;
				return 1;
			}
		}
	}
	return 0;
}

/* Finds the filename staged at ADDRLO/ADDRHI's first extent (EX == 0) -
 * a multi-extent file's 2nd+ extent is found later, by bdos_read_record()
 * itself once it runs out of this one's records. Remembers the entry's
 * block list and record count for bdos_read_record() and returns 1; returns
 * 0 if not found. Independent of bdos_next_entry()'s scan position - this
 * always does its own complete scan in one call, rather than sharing/
 * disturbing that other iterator. */
unsigned char bdos_find_file(void) {
	const char *filename = (const char *) TRANSFER;

	open_positioned = 0;
	if (!encode_name(filename, fcb_name)) {
		return 0;
	}
	return find_extent(0);
}

/* Sums the record count across every extent sharing the 11-byte FCB name
 * already present in the caller's ADDRLO/ADDRHI-staged 32-byte entry
 * buffer - the same buffer bdos_next_entry() just filled, so a DIR-style
 * caller doesn't need to separately encode/stage a filename string at
 * all. Reuses find_extent() to do the actual walking (same "was this
 * extent full" signal bdos_read_record() uses to know whether to look for
 * the next one) - this does leave bdos_find_file()/bdos_read_record()'s
 * "currently open for reading" state pointed at whatever extent this call
 * last examined, which is fine for DIR (it never also has a file open for
 * reading at the same time) but worth knowing if a future caller wants
 * both at once. Returns the total via the standard 16-bit A(low)/X(high)
 * return - a record count can exceed 255 for a big enough file, so this
 * can't fit in the usual single-byte A return the other primitives use. */
unsigned int bdos_entry_size(void) {
	unsigned char *entry_buf = TRANSFER;
	unsigned char i;
	unsigned int total = 0;
	unsigned char extent;

	for (i = 0; i < 11; i++) {
		fcb_name[i] = entry_buf[1 + i];
	}

	for (extent = 0; find_extent(extent); extent++) {
		total += open_records_left;
		if (!open_extent_full) {
			break;
		}
	}
	return total;
}

/* Reads the next 128-byte record of the file found by the last successful
 * bdos_find_file() call into the caller's ADDRLO/ADDRHI-staged buffer.
 * Transparently crosses from one extent into the next (open_extent + 1)
 * when the current one is exhausted but was full - real CP/M's own
 * signal that there's more file beyond this extent. Returns 0 once the
 * file's record count (or its block list) is exhausted for real. */
unsigned char bdos_read_record(void) {
	unsigned char block;
	unsigned int base_sector;
	/* Captured before read_data_sector() below - see bdos_next_entry()'s
	 * comment above; same ADDRLO/ADDRHI-clobbering hazard applies here
	 * (find_extent(), called below on an extent boundary, has the same
	 * hazard too - dest is captured before either). */
	unsigned char *dest = TRANSFER;
	unsigned char i;

	if (!open_positioned) {
		return 0;
	}
	if (open_records_left == 0) {
		if (!open_extent_full || !find_extent(open_extent + 1)) {
			return 0;
		}
	}
	block = open_blocks[open_block_index];
	if (block == 0) {
		open_records_left = 0;
		return 0;
	}

	base_sector = (unsigned int) block * SECTORS_PER_BLOCK;
	read_data_sector(base_sector + open_sector_in_block);

	for (i = 0; i < 128; i++) {
		dest[i] = sector_buf[i];
	}

	open_records_left--;
	open_sector_in_block++;
	if (open_sector_in_block >= SECTORS_PER_BLOCK) {
		open_sector_in_block = 0;
		open_block_index++;
	}
	return 1;
}

/* Scans the whole directory for write_fcb_name (already encoded) at exactly
 * the given extent number; on a match, marks it empty and writes that
 * sector back. Returns the entry's record count (0-128) if found, or 0xFF
 * (never a valid record count) if that file/extent combination doesn't
 * exist. */
static unsigned char delete_extent(unsigned char extent) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;
	unsigned char records;

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY || entry[12] != extent) {
				continue;
			}
			for (i = 0; i < 11 && entry[1 + i] == write_fcb_name[i]; i++) {
				/* comparing */
			}
			if (i == 11) {
				records = entry[15];
				entry[0] = STATUS_EMPTY;
				write_data_sector(sector_index);
				return records;
			}
		}
	}
	return 0xFF;
}

/* Deletes every extent of the filename staged at ADDRLO/ADDRHI - walks
 * extent 0, 1, 2... until one isn't full (the real end of the file) or
 * isn't found at all. Returns 1 if anything was deleted, 0 if not found.
 * Data blocks aren't touched - a block only counts as "used" by virtue of
 * being referenced from a non-empty entry (see next_free_block()/
 * bdos_create_file()'s directory scan), so clearing the entries frees
 * them implicitly. */
unsigned char bdos_delete_file(void) {
	const char *filename = (const char *) TRANSFER;
	unsigned char extent;
	unsigned char records;
	unsigned char found_any = 0;

	if (!encode_name(filename, write_fcb_name)) {
		return 0;
	}

	for (extent = 0; ; extent++) {
		records = delete_extent(extent);
		if (records == 0xFF) {
			break;
		}
		found_any = 1;
		if (records < 128) {
			break;
		}
	}
	return found_any;
}

/* Scans the whole directory for write_fcb_name (already encoded) at exactly
 * the given extent number; on a match, overwrites its name bytes with
 * new_fcb_name and writes that sector back. Returns the entry's record
 * count (0-128), or 0xFF if that file/extent combination doesn't exist -
 * same convention as delete_extent(). */
static unsigned char rename_extent(unsigned char extent) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;
	unsigned char records;

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY || entry[12] != extent) {
				continue;
			}
			for (i = 0; i < 11 && entry[1 + i] == write_fcb_name[i]; i++) {
				/* comparing */
			}
			if (i == 11) {
				records = entry[15];
				for (i = 0; i < 11; i++) {
					entry[1 + i] = new_fcb_name[i];
				}
				write_data_sector(sector_index);
				return records;
			}
		}
	}
	return 0xFF;
}

/* Renames every extent of a file. ADDRLO/ADDRHI points at two consecutive
 * null-terminated strings, "NEWNAME\0OLDNAME\0" - matching real CP/M's own
 * "REN new=old" argument order - since a rename genuinely needs two names
 * and ADDRLO/ADDRHI only carries one pointer; the caller builds this by
 * splitting its command line on '=' in place, the same trick ccp.c's
 * cmd_copy() already uses on a space for COPY's two names. Fails (0) if
 * the old name doesn't exist or the new name already does - never leaves
 * a half-renamed set of extents in that case, since the collision check
 * happens before any entry is touched. */
unsigned char bdos_rename_file(void) {
	const char *names = (const char *) TRANSFER;
	const char *old_filename;
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;
	unsigned char extent;
	unsigned char records;
	unsigned char found_any = 0;

	if (!encode_name(names, new_fcb_name)) {
		return 0;
	}
	old_filename = names;
	while (*old_filename != '\0') {
		old_filename++;
	}
	old_filename++;
	if (!encode_name(old_filename, write_fcb_name)) {
		return 0;
	}

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY) {
				continue;
			}
			for (i = 0; i < 11 && entry[1 + i] == new_fcb_name[i]; i++) {
				/* comparing */
			}
			if (i == 11) {
				return 0; /* new name already exists */
			}
		}
	}

	for (extent = 0; ; extent++) {
		records = rename_extent(extent);
		if (records == 0xFF) {
			break;
		}
		found_any = 1;
		if (records < 128) {
			break;
		}
	}
	return found_any;
}

/* BOOTADDR is where a loaded program's bytes get written and then jumped
 * into - a fixed, agreed address both toolchains' own "app" build process
 * links every loadable program against (simplecpu.cfg's ORIGIN on the
 * 6502 side; --code-loc on the Z80 side, see cpm_crt0.asm's own comment
 * for why Z80 needs a dedicated minimal crt0 of its own to make this
 * work at all, unlike SDCC's normal power-on-oriented default one). */
#ifdef __SDCC
#define BOOTADDR ((unsigned char *) 0x1000)
#else
#define BOOTADDR ((unsigned char *) 0x0300)
#endif
#define CCP_NAME "CCP.COM"

/* Loads name's content to BOOTADDR record by record and jumps into it.
 * Returns 0 if name isn't found (nothing was touched - the caller's own
 * code, if it's the thing currently running at BOOTADDR, is still
 * completely intact); never returns normally if the file WAS found and
 * run, since BOOTADDR (and so the caller's own code, if that's what lives
 * there) may no longer exist by the time the loaded program's own RTS
 * comes back here. */
static unsigned char load_and_run(const char *name) {
	unsigned char *dest = BOOTADDR;

	bios_set_buffer((void *) name);
	if (!bdos_find_file()) {
		return 0;
	}
	for (;;) {
		bios_set_buffer(dest);
		if (!bdos_read_record()) {
			break;
		}
		dest += 128;
	}
	((void (*)(void)) BOOTADDR)();
	return 1;
}

/* Finds and runs the file named at ADDRLO/ADDRHI (same convention as
 * bdos_find_file()) - real CP/M's own "type a program's name at the CCP
 * prompt to run it" behavior, generalized from what DI_BOOT (MONITOR.asm)
 * already does for CCP.COM specifically at cold boot.
 *
 * This can only safely be called by a program currently running AT
 * BOOTADDR (CCP.COM, today) wanting to hand off to another program also
 * loaded there - load_and_run() overwrites BOOTADDR with the new program's
 * bytes while the CALLER's own code (also at BOOTADDR) is still the thing
 * executing the copy loop up above in BDOS's ROM, not at BOOTADDR itself,
 * so that part is safe regardless - but the instant the new program's RTS
 * comes back here, the caller's original code is gone. So rather than
 * attempt a normal return in that case, this does the real CP/M "warm boot"
 * thing: reload CCP.COM itself fresh and jump into THAT instead, getting
 * back to a working shell instead of jumping into whatever garbage is left
 * where the caller used to be. Only returns at all (0) if the ORIGINAL
 * requested file was never found - the caller's own code is guaranteed
 * intact in that case, since nothing was ever overwritten. */
unsigned char bdos_run_file(void) {
	const char *filename = (const char *) TRANSFER;

	if (!load_and_run(filename)) {
		return 0;
	}
	/* the loaded program returned - warm boot: BOOTADDR is in an unknown
	 * state (whatever the just-run program left behind), so there is
	 * nothing safe to do here except reload the shell fresh. If even
	 * that fails, there's no code left anywhere safe to return control
	 * to - loop on bios_getch() forever rather than run off into
	 * whatever garbage is sitting at BOOTADDR. */
	load_and_run(CCP_NAME);
	for (;;) {
		bios_getch();
	}
}

/* Creates a new, zero-length file named by ADDRLO/ADDRHI, immediately
 * visible to bdos_next_entry()/bdos_find_file() even before any
 * bdos_write_record() call - same as real CP/M's F_MAKE. Fails (0) if the
 * name already exists or the directory has no free entry. One directory
 * scan does triple duty: checks for an existing name, finds a free entry
 * to use, and builds the used-block bitmap bdos_write_record() will
 * allocate from - independent of bdos_find_file()'s "currently open for
 * reading" state, so nothing stops a program from having both open at
 * once (CCP's COPY never does, but BDOS doesn't assume that). */
unsigned char bdos_create_file(void) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;
	const char *filename = (const char *) TRANSFER;
	unsigned char found_free = 0;
	unsigned char free_sector = 0;
	unsigned char free_offset = 0;

	if (!encode_name(filename, write_fcb_name)) {
		return 0;
	}

	for (i = 0; i < 32; i++) {
		block_bitmap[i] = 0;
	}
	mark_block_used(0);
	mark_block_used(1);

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY) {
				if (!found_free) {
					found_free = 1;
					free_sector = sector_index;
					free_offset = entry_index;
				}
				continue;
			}
			for (i = 0; i < 11 && entry[1 + i] == write_fcb_name[i]; i++) {
				/* comparing */
			}
			if (i == 11) {
				return 0; /* already exists */
			}
			for (i = 0; i < 16; i++) {
				if (entry[16 + i] != 0) {
					mark_block_used(entry[16 + i]);
				}
			}
		}
	}

	if (!found_free) {
		return 0; /* directory full */
	}

	for (i = 0; i < ENTRY_SIZE; i++) {
		write_entry[i] = 0;
	}
	for (i = 0; i < 11; i++) {
		write_entry[1 + i] = write_fcb_name[i];
	}
	write_dir_sector = free_sector;
	write_dir_offset = free_offset;
	write_block_count = 0;
	write_extent = 0;
	write_active = 1;

	write_directory_entry(write_dir_sector, write_dir_offset);
	return 1;
}

/* Starts a new extent (EX = write_extent + 1) for the file currently being
 * written, once the current one (16 blocks, 128 records) is full - a fresh
 * directory scan finds a free entry (not assumed from bdos_create_file()'s
 * original scan, which may be stale by now), write_entry's block-pointer
 * region is cleared and its record count reset to 0, and the new entry is
 * written to disk immediately, same as bdos_create_file()'s first extent.
 * Returns 1 if a free entry was found, 0 if the directory is full. */
static unsigned char start_new_extent(void) {
	unsigned char sector_index, entry_index, i;
	unsigned char *entry;

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			entry = sector_buf + entry_index * ENTRY_SIZE;
			if (entry[0] != STATUS_EMPTY) {
				continue;
			}
			write_dir_sector = sector_index;
			write_dir_offset = entry_index;
			write_extent++;
			write_entry[12] = write_extent;
			write_entry[15] = 0;
			for (i = 0; i < 16; i++) {
				write_entry[16 + i] = 0;
			}
			write_block_count = 0;
			write_directory_entry(write_dir_sector, write_dir_offset);
			return 1;
		}
	}
	return 0;
}

/* Writes the next 128-byte record (staged at ADDRLO/ADDRHI) to the file
 * created by the last successful bdos_create_file(), allocating a new
 * block from block_bitmap whenever the record count crosses an 8-record
 * (1KB) boundary, and a whole new extent (via start_new_extent()) once the
 * current one's 16 blocks (128 records) are full - transparent to the
 * caller, same as bdos_read_record() crossing an extent boundary the other
 * direction. Rewrites the directory entry after every record rather than
 * needing a separate "close" call - simpler, and crash-resilient (a
 * mid-write abort leaves a file a few records short, never a corrupt
 * entry pointing at garbage blocks). Fails (0) once the directory or the
 * disk itself is full. */
unsigned char bdos_write_record(void) {
	/* Captured before write_directory_entry()'s internal read_data_sector()
	 * call - same ADDRLO/ADDRHI-clobbering hazard as bdos_read_record()
	 * (start_new_extent(), called below on an extent boundary, has the
	 * same hazard too - src is captured before either). */
	unsigned char *src = TRANSFER;
	unsigned char block;
	unsigned char block_index, sector_in_block;
	unsigned int base_sector;
	unsigned char i;

	if (!write_active) {
		return 0;
	}

	if (write_entry[15] >= 128) {
		/* current extent is full - start a new one before writing anything,
		 * so block_index/sector_in_block below are computed fresh against
		 * write_entry[15] == 0 rather than patched after the fact */
		if (!start_new_extent()) {
			return 0; /* directory full */
		}
	}

	block_index = write_entry[15] / SECTORS_PER_BLOCK;
	sector_in_block = write_entry[15] % SECTORS_PER_BLOCK;

	if (sector_in_block == 0) {
		block = next_free_block();
		if (block == 0) {
			return 0; /* disk full */
		}
		mark_block_used(block);
		write_entry[16 + write_block_count] = block;
		write_block_count++;
	}

	block = write_entry[16 + block_index];
	base_sector = (unsigned int) block * SECTORS_PER_BLOCK;

	for (i = 0; i < 128; i++) {
		sector_buf[i] = src[i];
	}
	write_data_sector(base_sector + sector_in_block);

	write_entry[15]++;
	write_directory_entry(write_dir_sector, write_dir_offset);
	return 1;
}

/* ---- Random access to the file opened by bdos_find_file(). Records are
 * numbered from 0; a file has no gaps, so a position is either an existing
 * record or the one just past the last. There is no close: every write goes
 * to disk at once. ---- */

/* Moves to the given position in the current extent. */
static void set_position(unsigned char pos) {
	open_block_index = pos / SECTORS_PER_BLOCK;
	open_sector_in_block = pos % SECTORS_PER_BLOCK;
	open_records_left = open_extent_records - pos;
	open_positioned = 1;
}

/* Positions the open file at record, for bdos_read_record() or
 * bdos_update_record(). Returns 0 if that is past the end of the file (the
 * record just after the last one is allowed); there is then no position
 * until the next successful seek. Costs no disk access within the current
 * 16KB extent. */
unsigned char bdos_seek(unsigned int record) {
	unsigned char extent = record / 128;
	unsigned char pos = record % 128;

	if (record >= 32768u) {	/* would wrap the one-byte extent number */
		open_positioned = 0;
		return 0;
	}
	if (!open_positioned && !find_extent(0)) {
		return 0;
	}
	if (extent != open_extent && !find_extent(extent)) {
		/* The one valid place with no extent of its own: the end of a
		 * file that exactly fills its last extent. */
		if (pos != 0 || extent == 0 || !find_extent(extent - 1) || open_extent_records != 128) {
			open_positioned = 0;
			return 0;
		}
		pos = 128;
	}
	if (pos > open_extent_records) {
		open_positioned = 0;
		return 0;
	}
	set_position(pos);
	return 1;
}

/* Finds an unused directory entry for open_dir_sector/offset. */
static unsigned char find_free_entry(void) {
	unsigned char sector_index, entry_index;

	for (sector_index = 0; sector_index < DIR_SECTORS; sector_index++) {
		read_data_sector(sector_index);
		for (entry_index = 0; entry_index < ENTRIES_PER_SECTOR; entry_index++) {
			if (sector_buf[entry_index * ENTRY_SIZE] == STATUS_EMPTY) {
				open_dir_sector = sector_index;
				open_dir_offset = entry_index;
				return 1;
			}
		}
	}
	return 0;
}

/* Writes the 128-byte record at ADDRLO/ADDRHI at the current position -
 * replacing an existing record, or extending the file by one at its end -
 * and moves on to the next. Returns 0 if there is no position, or the disk or
 * directory is full (the file is then unchanged). Data goes to disk before
 * the directory entry that refers to it. */
unsigned char bdos_update_record(void) {
	unsigned char *src = TRANSFER;	/* before any disk access - see bdos_next_entry() */
	unsigned char *entry;
	unsigned char pos, block, i;
	unsigned char append, new_extent;

	if (!open_positioned) {
		return 0;
	}
	new_extent = 0;
	pos = open_extent_records - open_records_left;
	if (pos == 128) {
		if (find_extent(open_extent + 1)) {
			pos = 0;
		} else {
			new_extent = 1;
			pos = 0;
		}
	}
	append = new_extent || pos == open_extent_records;

	if (append && pos % SECTORS_PER_BLOCK == 0) {
		/* Rebuilt from the directory, so it includes what any file being
		 * written by bdos_write_record() has taken; marking ours then
		 * keeps that writer from handing it out again. */
		scan_used_blocks();
		block = next_free_block();
		if (block == 0) {
			return 0;
		}
		mark_block_used(block);
	} else {
		block = open_blocks[pos / SECTORS_PER_BLOCK];
	}
	if (new_extent) {
		if (!find_free_entry()) {
			return 0;
		}
		open_extent++;
		open_extent_records = 0;
		for (i = 0; i < 16; i++) {
			open_blocks[i] = 0;
		}
	}

	for (i = 0; i < 128; i++) {
		sector_buf[i] = src[i];
	}
	write_data_sector((unsigned int) block * SECTORS_PER_BLOCK + pos % SECTORS_PER_BLOCK);

	if (append) {
		open_blocks[pos / SECTORS_PER_BLOCK] = block;
		open_extent_records = pos + 1;
		open_extent_full = (open_extent_records == 128);
		read_data_sector(open_dir_sector);
		entry = sector_buf + open_dir_offset * ENTRY_SIZE;
		entry[0] = 0;
		for (i = 0; i < 11; i++) {
			entry[1 + i] = fcb_name[i];
		}
		entry[12] = open_extent;
		entry[13] = 0;
		entry[14] = 0;
		entry[15] = open_extent_records;
		for (i = 0; i < 16; i++) {
			entry[16 + i] = open_blocks[i];
		}
		write_data_sector(open_dir_sector);
	}
	set_position(pos + 1);
	return 1;
}

/* How many of TOTAL_BLOCKS are NOT currently referenced by any directory
 * entry - a STAT-style report's "space left" figure. Each block is exactly
 * 1KB for this geometry (SECTORS_PER_BLOCK 128-byte sectors), so this
 * figure is already in K, same unit real CP/M's own STAT reports in - see
 * CpmFileSystem.freeBlockCount(), the validated host-side reference this
 * mirrors. No parameters; unsigned int (not unsigned char) to match
 * bdos_entry_size()'s existing precedent for a count that - on some future,
 * bigger disk geometry - could exceed 255, even though it never will on
 * TOTAL_BLOCKS's current value of 243. */
unsigned int bdos_free_blocks(void) {
	unsigned char block;
	unsigned int free_count;

	/* free_count is deliberately assigned AFTER scan_used_blocks() returns,
	 * not initialized in its declaration above (`= 0`) the way every other
	 * local in this file is - cc65 1.10 (-O) was found, empirically, to
	 * silently lose a local's initial value (cl65 V2.19) if it's assigned before a call
	 * to another user function and then read/updated after that call
	 * returns (confirmed by bisection: swapping just these two lines turned
	 * a wrong, always-zero result into the correct one; isolating
	 * scan_used_blocks() to a no-op, or hardcoding this function's return
	 * value, both worked fine on their own - only the combination broke).
	 * No bug report filed upstream yet; if cc65 is ever upgraded, this
	 * comment (and the empirical test it protects, see
	 * Test_CCP#bdosFreeBlocksPrimitiveReturnsTheRightCountDirectly) can be
	 * revisited. */
	scan_used_blocks();
	free_count = 0;
	for (block = DIRECTORY_BLOCKS; block < TOTAL_BLOCKS; block++) {
		if (!block_is_used(block)) {
			free_count++;
		}
	}
	return free_count;
}

int main(void) {
	return 0; /* unreachable - see the file comment above */
}

/* Copies the open file's whole state to the BDOS_STATE_SIZE-byte buffer at
 * ADDRLO/ADDRHI, and bdos_load_file() makes such a copy the open file again.
 * Neither touches the disk. A saved state goes stale if the file is deleted,
 * renamed, or changed through any other state. */
void bdos_save_file(void) {
	unsigned char *to = TRANSFER;
	const unsigned char *from = (const unsigned char *) &current;
	unsigned char i;

	for (i = 0; i < sizeof current; i++) {
		to[i] = from[i];
	}
}

void bdos_load_file(void) {
	const unsigned char *from = TRANSFER;
	unsigned char *to = (unsigned char *) &current;
	unsigned char i;

	for (i = 0; i < sizeof current; i++) {
		to[i] = from[i];
	}
}
