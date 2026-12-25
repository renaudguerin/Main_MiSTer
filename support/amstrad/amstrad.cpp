// Amstrad CPC, Plus and GX4000: write the core's snapshots to the SD card.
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
//   4..  the .sna file: header, up to 128K of RAM, CPC+ chunk of the Plus models
#define SLOT_ADDR 0x3E000000
#define SLOT_HDR  4
#define SNA_HDR   (0x100 / 4)
#define SNA_MAX   ((0x100 + 0x20000 + 0x900) / 4)

static uint32_t slot[SLOT_HDR + SNA_MAX];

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

	// Use the first free number. O_EXCL never opens an existing file.
	for (int i = 1; i <= 999; i++)
	{
		snprintf(path, sizeof(path), "%s/snapshot_%03d.sna", dir, i);

		fileTYPE f = {};
		if (!FileOpenEx(&f, path, O_CREAT | O_EXCL | O_RDWR | O_SYNC, 1, 0))
		{
			if (errno == EEXIST) continue;
			break;
		}

		int ok = FileWriteAdv(&f, slot + SLOT_HDR, size) == size;
		if (FileClose(&f)) ok = 0;
		if (!ok)
		{
			FileDelete(path);
			break;
		}

		printf("Snapshot saved to %s\n", path);
		snprintf(msg, sizeof(msg), "Saved snapshot_%03d.sna\nin %s", i, dir);
		Info(msg, 4000);
		return;
	}

	printf("ERROR: cannot save snapshot %s\n", path);
	snprintf(msg, sizeof(msg), "Snapshot not saved:\ncannot write to\n%s", dir);
	Info(msg, 4000);
}

static void amstrad_poll()
{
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
