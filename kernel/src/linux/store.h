#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "linux/vfs.h"

// Keeping files across a reboot. The filesystem lives in memory; what is
// under /root and /home is also written to a disk, as a log of the changes
// made to it, and put back at boot by going through that log again.
//
// The disk is one prepared for the purpose (tools/mkdata.py). It is used
// in two halves: the log grows in one, and when it has become mostly
// history it is replaced by a fresh description of what exists, written to
// the other half before the two swap roles. Every record is checksummed
// and numbered, so a log cut short by a power failure is simply read up to
// the last record that arrived whole.

void store_init(void);    // finds the disk and restores what it holds
bool store_active(void);
void store_flush(void);   // writes out what has not been written yet
uint64_t store_used_kib(void);  // how much of the disk the log takes up
uint64_t store_size_kib(void);  // and how much it may

// Called by the filesystem as changes are made. Each is ignored unless it
// concerns something kept on the disk.
void store_note_create(inode_t *dir, const char *name, inode_t *inode);
void store_note_write(inode_t *file, uint64_t pos, const void *buf, uint64_t len);
void store_note_truncate(inode_t *file);
void store_note_unlink(inode_t *dir, const char *name);
void store_note_link(inode_t *dir, const char *name, inode_t *inode);
void store_note_rename(inode_t *from_dir, const char *from, inode_t *to_dir, const char *to, inode_t *inode);
void store_note_attr(inode_t *inode);
void store_forget(inode_t *inode);  // it is about to be freed
