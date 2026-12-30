/* Host test of firmware/bdos.c's file operations: the real BDOS source over
 * an in-memory disk, checked against a model of what every file should hold. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *host_transfer;
#define TRANSFER host_transfer
#define main bdos_unused_main
#include "../firmware/bdos.c"
#undef main

static unsigned char disk[76][27][128];
static unsigned char host_sector;
void bios_set_buffer(void *ptr) { host_transfer = ptr; }
void bios_set_x(unsigned char value) { host_sector = value; }
void bios_read_sector(unsigned char track) { memcpy(host_transfer, disk[track][host_sector], 128); }
void bios_write_sector(unsigned char track) { memcpy(disk[track][host_sector], host_transfer, 128); }
char bios_getch(void) { exit(2); }

static int failures;
#define CHECK(cond, ...) \
	do { \
		if (!(cond)) { \
			if (failures++ < 10) { \
				printf("FAIL line %d: ", __LINE__); \
				printf(__VA_ARGS__); \
				printf("\n"); \
			} \
		} \
	} while (0)

#define FILES 4
#define MAX_RECORDS 700
static struct { int exists, records; unsigned char tag[MAX_RECORDS]; } model[FILES];
static const char *names[FILES] = {"ONE.DAT", "TWO.DAT", "THREE.DAT", "SEQ.DAT"};

static void fill(unsigned char *record, int file, int n, unsigned char tag) {
	for (int i = 0; i < 128; i++) {
		record[i] = (unsigned char) (file * 31 + n * 7 + tag + i);
	}
}
static unsigned char call(unsigned char (*fn)(void), const void *buffer) {
	host_transfer = (unsigned char *) buffer;
	return fn();
}
static void format(void) {
	memset(disk, 0xE5, sizeof disk);
	memset(model, 0, sizeof model);
}
static void create(int f) {
	CHECK(call(bdos_create_file, names[f]), "create %s", names[f]);
	model[f].exists = 1;
	model[f].records = 0;
}

/* Every file reads back sequentially as the model says, and no allocation
 * block belongs to two directory entries. */
static void verify(void) {
	unsigned char got[128], want[128], used[256] = {0};

	for (int f = 0; f < FILES; f++) {
		if (!model[f].exists) {
			continue;
		}
		CHECK(call(bdos_find_file, names[f]), "find %s", names[f]);
		int n = 0;
		while (call(bdos_read_record, got)) {
			if (n < model[f].records) {
				fill(want, f, n, model[f].tag[n]);
				CHECK(!memcmp(got, want, 128), "%s record %d differs", names[f], n);
			}
			n++;
		}
		CHECK(n == model[f].records, "%s has %d records, expected %d", names[f], n, model[f].records);
	}
	for (int s = 0; s < DIR_SECTORS; s++) {
		unsigned char *sector = disk[BOOT_TRACKS][1 + s];
		for (int e = 0; e < ENTRIES_PER_SECTOR; e++) {
			unsigned char *entry = sector + e * ENTRY_SIZE;
			if (entry[0] == STATUS_EMPTY) {
				continue;
			}
			for (int i = 16; i < 32; i++) {
				if (entry[i]) {
					CHECK(!used[entry[i]], "block %d used twice", entry[i]);
					used[entry[i]] = 1;
				}
			}
		}
	}
}

static void test_edges(void) {
	unsigned char rec[128], got[128];

	format();
	CHECK(!call(bdos_find_file, "NONE.DAT"), "missing file");
	CHECK(!bdos_seek(0), "no seek without a file");
	CHECK(!call(bdos_update_record, rec), "no update without a file");
	CHECK(!call(bdos_read_record, got), "no read without a file");

	create(0);
	CHECK(call(bdos_find_file, names[0]), "open empty file");
	CHECK(!bdos_seek(1), "seek past the end of an empty file");
	CHECK(!call(bdos_update_record, rec), "no update after a failed seek");
	CHECK(!call(bdos_read_record, got), "no read after a failed seek");
	CHECK(bdos_seek(0), "seek to the end of an empty file");

	/* append across two extent boundaries, without seeking */
	for (int n = 0; n < 300; n++) {
		fill(rec, 0, n, 0);
		CHECK(call(bdos_update_record, rec), "append %d", n);
		model[0].records++;
	}
	verify();

	CHECK(call(bdos_find_file, names[0]), "reopen");
	CHECK(bdos_seek(299) && call(bdos_read_record, got), "last record");
	CHECK(!call(bdos_read_record, got), "end of file after it");
	CHECK(bdos_seek(300) && !bdos_seek(301) && !bdos_seek(5000), "only one past the end");
	CHECK(!bdos_seek(32768u) && !bdos_seek(65535u), "record numbers that must not wrap");
	CHECK(!call(bdos_update_record, rec), "so nothing is written");

	/* a file that exactly fills an extent: its end has no extent of its own */
	create(1);
	CHECK(call(bdos_find_file, names[1]), "open");
	for (int n = 0; n < 128; n++) {
		fill(rec, 1, n, 0);
		CHECK(call(bdos_update_record, rec), "append %d", n);
		model[1].records++;
	}
	CHECK(call(bdos_find_file, names[1]) && bdos_seek(128), "seek to the end of a full extent");
	CHECK(!call(bdos_read_record, got), "nothing there yet");
	CHECK(bdos_seek(128), "seek again");
	fill(rec, 1, 128, 0);
	CHECK(call(bdos_update_record, rec), "append into a new extent");
	model[1].records++;
	CHECK(!bdos_seek(256), "two extents further is past the end");
	verify();
}

static void test_full(void) {
	unsigned char rec[128] = {1}, got[128];
	int n = 0;

	/* disk full: appending fails cleanly, overwriting still works */
	format();
	create(0);
	CHECK(call(bdos_find_file, names[0]), "open");
	while (n < 4000) { /* bounded, so a broken BDOS fails rather than hangs */
		fill(rec, 0, n, 0);
		if (!call(bdos_update_record, rec)) {
			break;
		}
		n++;
	}
	model[0].records = 0; /* more than the model holds: check by hand */
	CHECK(n == (TOTAL_BLOCKS - DIRECTORY_BLOCKS) * SECTORS_PER_BLOCK, "filled %d records", n);
	CHECK(bdos_free_blocks() == 0, "no blocks left");
	CHECK(bdos_seek(0) && call(bdos_update_record, rec), "overwrite on a full disk");
	CHECK(bdos_seek((unsigned) n - 1) && call(bdos_read_record, got), "last record readable");
	CHECK(bdos_seek((unsigned) n) && !call(bdos_read_record, got), "and nothing after it");

	/* directory full: no entry for the next extent */
	format();
	create(0);
	CHECK(call(bdos_find_file, names[0]), "open");
	for (int i = 0; i < 128; i++) {
		CHECK(call(bdos_update_record, rec), "fill the first extent");
	}
	for (int i = 1; i < DIR_SECTORS * ENTRIES_PER_SECTOR; i++) {
		char name[12];
		sprintf(name, "F%d", i);
		CHECK(call(bdos_create_file, name), "create %s", name);
	}
	unsigned free_before = bdos_free_blocks();
	CHECK(bdos_seek(128) && !call(bdos_update_record, rec), "no directory entry left");
	CHECK(bdos_free_blocks() == free_before, "and no block taken");
	CHECK(bdos_seek(127) && call(bdos_read_record, got), "the file is still readable");
}

/* Saved states let several files be open: interleave appends and reads on
 * three of them, one step each at a time. */
static void test_saved_states(void) {
	unsigned char state[3][64], rec[128], got[128], want[128];

	CHECK(sizeof current <= 40, "state is %d bytes, over BDOS_STATE_SIZE", (int) sizeof current);
	format();
	for (int f = 0; f < 3; f++) {
		create(f);
		CHECK(call(bdos_find_file, names[f]), "open %s", names[f]);
		host_transfer = state[f];
		bdos_save_file();
	}
	srand(99);
	for (int step = 0; step < 2500; step++) {
		int f = rand() % 3;
		int n = rand() % (model[f].records + 1);
		host_transfer = state[f];
		bdos_load_file();
		CHECK(bdos_seek((unsigned) n), "seek %d", n);
		if (n == model[f].records && n < MAX_RECORDS) {
			fill(rec, f, n, 0);
			if (call(bdos_update_record, rec)) {
				model[f].records++;
			}
		} else if (n < model[f].records) {
			fill(want, f, n, 0);
			CHECK(call(bdos_read_record, got) && !memcmp(got, want, 128), "%s record %d", names[f], n);
		}
		host_transfer = state[f];
		bdos_save_file();
	}
	verify();
}

/* Random seeks, reads, overwrites and appends on several files, while another
 * file is being written sequentially and files are deleted and recreated. */
static void test_random(unsigned seed) {
	unsigned char rec[128], got[128], want[128];
	int open = -1, pos = 0;

	srand(seed);
	format();
	for (int f = 0; f < 3; f++) {
		create(f);
	}
	create(3); /* last, so bdos_write_record() keeps appending to it */
	for (int step = 0; step < 6000; step++) {
		int what = rand() % 100;
		int f = rand() % 3;

		if (what < 4) {
			/* rename away and back: other directory changes while open */
			static const char away[] = "TMP.DAT\0ONE.DAT";
			static const char back[] = "ONE.DAT\0TMP.DAT";
			CHECK(call(bdos_rename_file, away), "rename away");
			CHECK(call(bdos_rename_file, back), "rename back");
		} else if (what < 24) {
			/* sequential append through the other, older interface */
			int n = model[3].records;
			fill(rec, 3, n, 5);
			if (n < 500 && call(bdos_write_record, rec)) {
				model[3].tag[n] = 5;
				model[3].records++;
			}
		} else if (what < 34 || open < 0) {
			CHECK(call(bdos_find_file, names[f]), "find");
			open = f;
			pos = 0;
		} else if (what < 55) {
			int n = rand() % (model[open].records + 3);
			int ok = bdos_seek((unsigned) n);
			CHECK(ok == (n <= model[open].records), "seek %d of %d gave %d", n, model[open].records, ok);
			pos = ok ? n : -1;
		} else if (what < 70) {
			int ok = call(bdos_read_record, got);
			CHECK(ok == (pos >= 0 && pos < model[open].records), "read at %d gave %d", pos, ok);
			if (ok) {
				fill(want, open, pos, model[open].tag[pos]);
				CHECK(!memcmp(got, want, 128), "read %s %d differs", names[open], pos);
				pos++;
			}
		} else {
			unsigned char tag = (unsigned char) rand();
			if (pos >= MAX_RECORDS - 1) {
				continue;
			}
			fill(rec, open, pos, tag);
			int ok = pos >= 0 && call(bdos_update_record, rec);
			if (ok) {
				model[open].tag[pos] = tag;
				if (pos == model[open].records) {
					model[open].records++;
				}
				pos++;
			} else if (pos >= 0) {
				/* disk full: only an append can fail */
				CHECK(pos == model[open].records, "overwrite at %d failed", pos);
				CHECK(bdos_free_blocks() == 0, "append failed with blocks free");
			}
		}
		if (step % 500 == 499) {
			verify();
			open = -1;
		}
	}
	verify();
}

int main(void) {
	test_edges();
	test_full();
	test_saved_states();
	for (unsigned seed = 1; seed <= 20; seed++) {
		test_random(seed);
	}
	if (failures) {
		printf("%d BDOS check(s) failed\n", failures);
		return 1;
	}
	printf("All BDOS tests passed.\n");
	return 0;
}
