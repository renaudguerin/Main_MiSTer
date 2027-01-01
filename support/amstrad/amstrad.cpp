// Amstrad CPC, Plus and GX4000: write the core's snapshots to the SD card, and
// create blank disks.
//
// "Save snapshot" makes the core write a complete .sna file to DDR3 and then
// raise an upload request. DDR3 is read only on that request, so an image left
// there by an earlier core is never saved.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "../../file_io.h"
#include "../../menu.h"
#include "../../shmem.h"
#include "../../spi.h"
#include "../../user_io.h"
#include "amstrad.h"

#define SNA_INDEX 6 // same as the core's "F6,SNA" entry

// DDR3 layout, in little-endian 32-bit words:
//   0,1  generation, then 0. All ones while the core is writing.
//   2,3  file size in words, then 0
//   4..  the .sna file: header, up to 576K of RAM, CPC+ chunk of the Plus models
#define SLOT_ADDR 0x3E000000
#define SLOT_HDR  4
#define SNA_HDR   (0x100 / 4)
#define SNA_MAX   ((0x100 + 0x90000 + 0x900) / 4)

static uint32_t slot[SLOT_HDR + SNA_MAX];
static char notice[400]; // shown once the menu is closed

// Write a new file under the first free number. O_EXCL never opens an existing file.
static int create_file(char *path, size_t len, const char *dir, const char *name, const char *ext, void *data, int size)
{
	for (int i = 1; i <= 999; i++)
	{
		snprintf(path, len, "%s/%s_%03d.%s", dir, name, i, ext);

		fileTYPE f = {};
		if (!FileOpenEx(&f, path, O_CREAT | O_EXCL | O_RDWR | O_SYNC, 1, 0))
		{
			if (errno == EEXIST) continue;
			break;
		}

		int ok = FileWriteAdv(&f, data, size) == size;
		if (FileClose(&f)) ok = 0;
		if (ok) return 1;
		FileDelete(path);
		break;
	}

	printf("ERROR: cannot create %s\n", path);
	return 0;
}

// Copy the file out of DDR3 and return its size in bytes, or 0 if there is no
// complete one. The core invalidates the generation before it writes another
// file, so an unchanged header after the copy means that the copy is whole.
static int read_slot()
{
	volatile uint32_t *mem = (volatile uint32_t *)shmem_map(SLOT_ADDR, sizeof(slot));
	if (!mem) return 0;

	int ok = 1;
	for (int i = 0; i < SLOT_HDR + SNA_MAX; i++) slot[i] = mem[i];
	for (int i = 0; i < SLOT_HDR; i++) if (mem[i] != slot[i]) ok = 0;
	shmem_unmap((void *)mem, sizeof(slot));

	if (!ok || !slot[0] || slot[1] || slot[2] < SNA_HDR || slot[2] > SNA_MAX) return 0;
	if (memcmp(slot + SLOT_HDR, "MV - SNA", 8)) return 0;
	return slot[2] * 4;
}

static void save_snapshot()
{
	int size = read_slot();
	if (!size)
	{
		Info("Snapshot not saved:\nplease try again");
		return;
	}

	char dir[300], path[330], msg[400];
	snprintf(dir, sizeof(dir), "%s/%s", SAVE_DIR, CoreName2);
	FileCreatePath(SAVE_DIR);
	FileCreatePath(dir);

	if (create_file(path, sizeof(path), dir, "snapshot", "sna", slot + SLOT_HDR, size))
	{
		printf("Snapshot saved to %s\n", path);
		snprintf(msg, sizeof(msg), "Saved %s\nin %s", strrchr(path, '/') + 1, dir);
	}
	else snprintf(msg, sizeof(msg), "Snapshot not saved:\ncannot write to\n%s", dir);
	Info(msg, 4000);
}

// The core cannot enlarge an image, so FORMAT on the CPC is limited to the space
// of each track. Here it is more than the 6250 bytes of a real track.
#define DISK_TRACKS    42
#define DISK_FORMATTED 40
#define DISK_BLOCK     (26 * 256)
#define DISK_SIZE      (256 + DISK_TRACKS * DISK_BLOCK)

// An extended DSK, formatted as DATA: 9 sectors of 512 bytes in AMSDOS's order.
static void blank_disk(uint8_t *disk)
{
	static const uint8_t ids[9] = { 0xC1, 0xC6, 0xC2, 0xC7, 0xC3, 0xC8, 0xC4, 0xC9, 0xC5 };

	memset(disk, 0, DISK_SIZE);
	memcpy(disk, "EXTENDED CPC DSK File\r\nDisk-Info\r\nAmstrad MiSTer", 48);
	disk[0x30] = DISK_TRACKS;
	disk[0x31] = 1; // side
	memset(disk + 0x34, DISK_BLOCK / 256, DISK_TRACKS);

	for (int c = 0; c < DISK_TRACKS; c++)
	{
		uint8_t *track = disk + 256 + c * DISK_BLOCK;
		memcpy(track, "Track-Info\r\n", 12);
		track[0x10] = c;
		track[0x14] = 2;    // N, 512 bytes
		track[0x16] = 0x4E; // GAP3
		track[0x17] = 0xE5; // filler
		if (c >= DISK_FORMATTED) continue;

		track[0x15] = sizeof(ids);
		for (int i = 0; i < (int)sizeof(ids); i++)
		{
			uint8_t *id = track + 0x18 + i * 8;
			id[0] = c;
			id[2] = ids[i];
			id[3] = 2;
			id[7] = 2; // stored length, 512
		}
		memset(track + 256, 0xE5, sizeof(ids) * 512);
	}
}

// OSD "New blank disk in A": never replaces a file.
void amstrad_new_disk()
{
	static uint8_t disk[DISK_SIZE];
	char dir[300], path[330];

	// The core also sends an OSD message, for a Main without this function. Drop it.
	spi_uio_cmd(UIO_INFO_GET);

	snprintf(dir, sizeof(dir), "%s", HomeDir());
	FileCreatePath(GAMES_DIR);
	FileCreatePath(dir);
	blank_disk(disk);

	if (!create_file(path, sizeof(path), dir, "blank", "dsk", disk, sizeof(disk)))
	{
		snprintf(notice, sizeof(notice), "Disk not created:\ncannot write to\n%s", dir);
		return;
	}

	user_io_set_index(0);
	int ok = user_io_file_mount(path, 0);
	snprintf(notice, sizeof(notice), ok ? "New disk in A:\n%s" : "Disk not mounted:\n%s", strrchr(path, '/') + 1);
}

static void amstrad_poll()
{
	if (notice[0] && !user_io_osd_is_visible())
	{
		Info(notice, 4000);
		notice[0] = 0;
	}

	if (spi_uio_cmd(UIO_CHK_UPLOAD) != ((SNA_INDEX << 8) | 1)) return;

	// The core also sends an OSD message, for a Main that does not save the file.
	// Drop it, or it would replace the result shown here.
	spi_uio_cmd(UIO_INFO_GET);
	save_snapshot();
}

char is_cpc()
{
	static int is_cpc_type = 0;
	if (!is_cpc_type && user_io_get_core_name(1)[0]) is_cpc_type = strcasecmp(user_io_get_core_name(1), "amstrad") ? 2 : 1;
	if (is_cpc_type == 1) core_poll = amstrad_poll;
	return (is_cpc_type == 1);
}
