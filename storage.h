//              ---- storage.h ----
// this source code (making up part of the USB storage driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#ifndef storage_h
#define storage_h

#include "stdio.h"
#include "sys/types.h"
#include "sys/os.h"
#include "usb/usb.h"
#include "vfs/disk.h"

struct disk {
	struct disk *next;
	u32 id; // devmgr's, and VFS's
	usb_device usb; // (its cap's 0 if we can't talk to it now)
	u8 in, out;
	u32 tag; // the last command's
	bool gone; // it's been unplugged
	bool no_bus; // the cap has died since it was connected. (It could still be there)

	bool ready; // these are right:
	u32 block_size;
	u64 blocks;
	bool writable;
	char name[25]; // who made it, and what it is

	bool told; // does VFS know about it ?
	bool changed; // has anything been written since it was last flushed ?
	u64 flush_at;
	bool no_flush; // (it doesn't know how to)
	bool sync_failed; // (and nobody's been told)
};

// ---- scsi.c ----
typedef enum {
	scsi_ok,
	scsi_failed, // it said no (scsi_sense has why)
	scsi_broken, // it's confused, or not answering
	scsi_gone
} scsi_result;
struct scsi_sense {
	u8 key, code;
};
#define SENSE_NOT_READY 2
#define SENSE_ILLEGAL 5
#define SENSE_ATTENTION 6
#define SCSI_PACKET 16
// Make it forget whatever it was doing
scsi_result scsi_reset(struct disk *d);
// Send it a command, and data to it or from it. (sense can be NULL)
scsi_result scsi_command(struct disk *d, const u8 *packet, u32 packet_length, bool to_disk, void *data, u32 length, struct scsi_sense *sense);

// ---- disk.c: these can wait for the bus's driver to be started again ----
// Find out what it is. false: we can't use it. (If it was ready before, it has to be the same one)
// That's also false if the bus has ended again (no_bus), which doesn't say anything about the disk
bool disk_start(struct disk *d);
bool disk_read(struct disk *d, u64 block, u32 count, void *to);
bool disk_write(struct disk *d, u64 block, u32 count, const void *from);
bool disk_flush(struct disk *d);

// ---- main.c ----
// The cap for this disk has died. Wait until there's another. false: it's gone, or it's been too long
bool wait_for_bus(struct disk *d);
u64 now(void); // (in 100ths of a second)

#endif
