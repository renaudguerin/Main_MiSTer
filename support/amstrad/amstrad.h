#ifndef AMSTRAD_H
#define AMSTRAD_H

// Remember the disk, tape, cartridge or snapshot the user last selected.
void amstrad_set_media(const char *path);

// Handle an OSD message from the core. Returns 0 if it still has to be shown.
int amstrad_core_info(const char *info);

#endif
