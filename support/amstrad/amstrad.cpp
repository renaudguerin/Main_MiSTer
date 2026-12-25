// Amstrad CPC, Plus and GX4000: save the core's snapshot as a .sna file.
//
// "Save snapshot" makes the core write a complete SNA v3 file to DDR3 and then
// send its "Snapshot saved" OSD message, which Main already polls for and reads
// only once. That message is the save request. DDR3 is never read without it,
// so an image left there by an earlier core is not mistaken for a new one.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../file_io.h"
#include "../../menu.h"
#include "../../shmem.h"
#include "../../user_io.h"
#include "amstrad.h"

// DDR3 layout, in little-endian 32-bit words:
//   0,1  generation (never 0), then 0. All ones while the core is writing.
//   2,3  file size in words, then 0
//   4..  the .sna file
#define SLOT_ADDR  0x3E000000
#define SLOT_HDR   4
#define SNA_HDR    0x40   // 256-byte header
#define SNA_PLUS   0x240  // CPC+ chunk of the Plus models, after the RAM
#define SNA_MAX    (SNA_HDR + 128 * 256 + SNA_PLUS)

// The longest name is 255 bytes, including the number
#define STEM_SIZE  (256 - 8)

static char media[1024] = {}; // same size as the menu's selPath
static uint32_t sna[SNA_MAX];

void amstrad_set_media(const char *path)
{
	// Expansion ROMs come through here too. They are not what is being played.
	static const char *types[] = { ".dsk", ".cdt", ".cpr", ".cro", ".sna" };

	const char *ext = strrchr(path, '.');
	for (const char *type : types)
	{
		if (ext && !strcasecmp(ext, type)) snprintf(media, sizeof(media), "%s", path);
	}
}

// Copy the file out of DDR3. Returns its size in bytes, or 0 if there is no
// complete one, for example because the core has already started another. That
// one invalidates the generation before it touches the file, and later changes
// it, so an unchanged header after the copy means that the copy is whole.
static int read_slot()
{
	const uint32_t map_size = (SLOT_HDR + SNA_MAX) * 4;
	volatile uint32_t *slot = (volatile uint32_t *)shmem_map(SLOT_ADDR, map_size);
	if (!slot) return 0;

	uint32_t hdr[SLOT_HDR];
	for (int i = 0; i < SLOT_HDR; i++) hdr[i] = slot[i];

	const uint32_t words = hdr[2];
	int ok = hdr[0] && !hdr[1] && !hdr[3] && words >= SNA_HDR && words <= SNA_MAX;
	if (ok)
	{
		for (uint32_t i = 0; i < words; i++) sna[i] = slot[SLOT_HDR + i];
		for (int i = 0; i < SLOT_HDR; i++) if (slot[i] != hdr[i]) ok = 0;
	}
	shmem_unmap((void *)slot, map_size);
	if (!ok) return 0;

	const uint8_t *file = (const uint8_t *)sna;
	if (memcmp(file, "MV - SNA", 8) || file[0x10] != 3) return 0;

	const uint32_t ram_kb = file[0x6B] | (file[0x6C] << 8);
	if (ram_kb != 64 && ram_kb != 128) return 0;

	const uint32_t classic = SNA_HDR + ram_kb * 256;
	const int is_plus = words == classic + SNA_PLUS && !memcmp(sna + classic, "CPC+\xF8\x08\0\0", 8);
	return (words == classic || is_plus) ? words * 4 : 0;
}

// Name the file after the media, and return the length of its folder in media.
static int name_from_media(char *stem)
{
	const char *slash = strrchr(media, '/');
	const char *name = slash ? slash + 1 : media;
	const char *ext = strrchr(name, '.'); // amstrad_set_media requires one

	// Continue the numbering of a loaded snapshot instead of adding to it.
	int len = ext - name;
	if (!strcasecmp(ext, ".sna") && len > 4 && name[len - 4] == '_' && strspn(name + len - 3, "0123456789") == 3) len -= 4;
	snprintf(stem, STEM_SIZE, "%.*s", len, name);

	// Names in a zip can use any encoding and characters. exFAT and the OSD cannot.
	for (char *p = stem; *p; p++) if (*p < ' ' || *p > '~' || strchr("\"*:<>?\\|", *p)) *p = '_';

	// Media inside a zip: save beside the zip.
	const char *zip = strcasestr(media, ".zip/");
	const char *end = zip ? zip : name;
	while (end > media && end[-1] != '/') end--;
	return end - media;
}

// Save under the first free number in a folder, given like the media path: from
// the storage root, or absolute. path receives the result.
//
// The data goes to a temporary file first, so a power cut cannot leave part of a
// snapshot under the final name. Not every filesystem in use can rename without
// replacing (exFAT on the 5.15 kernel cannot), so O_EXCL claims the number with an
// empty file, and the rename replaces only that.
static int save_in(const char *folder, int folder_len, const char *stem, int size, char *path, size_t path_size)
{
	static char dir[1100], tmp[1200];
	int len = snprintf(dir, sizeof(dir), "%s%s%.*s", folder[0] == '/' ? "" : getRootDir(), folder[0] == '/' ? "" : "/", folder_len, folder);
	if (dir[len - 1] != '/') strcat(dir, "/");

	snprintf(tmp, sizeof(tmp), "%s.sna-XXXXXX", dir);
	int fd = mkostemp(tmp, O_CLOEXEC);
	if (fd < 0)
	{
		printf("Cannot create %s: %s\n", tmp, strerror(errno));
		return 0;
	}
	fchmod(fd, 0644); // mkostemp makes it private

	int ok = 1;
	for (int done = 0; ok && done < size;)
	{
		int ret = write(fd, (const char *)sna + done, size - done);
		if (ret > 0) done += ret;
		else if (!ret || errno != EINTR) ok = 0;
	}
	if (ok && fsync(fd)) ok = 0;
	if (close(fd)) ok = 0;

	for (int i = 1; ok && i <= 999; i++)
	{
		snprintf(path, path_size, "%s%s_%03d.sna", dir, stem, i);
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
		if (fd < 0 && errno == EEXIST) continue;
		if (fd < 0) break;
		close(fd);
		if (!rename(tmp, path)) return 1;
		unlink(path);
		break;
	}

	printf("Cannot save a snapshot in %s: %s\n", dir, strerror(errno));
	unlink(tmp);
	return 0;
}

int amstrad_core_info(const char *info)
{
	if (strncmp(info, "Snapshot ", 9)) return 0;

	// The menu is still open on Save snapshot, and Info shows nothing over it.
	MenuHide();
	if (strcmp(info, "Snapshot saved")) return 0; // refused or cancelled

	int size = read_slot();
	if (!size)
	{
		Info("Snapshot not saved:\nplease try again");
		return 1;
	}

	static char stem[STEM_SIZE], path[1400];
	int ok = 0;
	if (media[0])
	{
		int folder_len = name_from_media(stem);
		ok = save_in(media, folder_len, stem, size, path, sizeof(path));
	}
	else
	{
		snprintf(stem, sizeof(stem), "%s", CoreName);
	}

	if (!ok) ok = save_in(HomeDir(), strlen(HomeDir()), stem, size, path, sizeof(path));
	if (!ok)
	{
		// The games folder can be a read-only share. This one is on the SD card.
		static char states[512];
		int len = snprintf(states, sizeof(states), "%s/" SAVESTATE_DIR, getRootDir());
		mkdir(states, 0777);
		len += snprintf(states + len, sizeof(states) - len, "/%s", CoreName2);
		mkdir(states, 0777);
		ok = save_in(states, len, stem, size, path, sizeof(path));
	}

	if (!ok)
	{
		Info("Snapshot not saved:\ncannot write the file");
		return 1;
	}

	printf("Snapshot saved to %s\n", path);

	// Info does not wrap long lines
	static char msg[1500];
	int len = sprintf(msg, "Snapshot saved:");
	for (int i = 0; path[i]; i++)
	{
		if (!(i % 28)) msg[len++] = '\n';
		msg[len++] = path[i];
	}
	msg[len] = 0;
	Info(msg, 4000);
	return 1;
}
