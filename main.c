//              ---- main.c ----
// this source code (making up part of the USB storage driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// USB sticks, and other disks (and CD drives) that are the same as those to USB

#include "stdlib.h"
#include "devmgr/devmgr.h"

#include "storage.h"

#define STORAGE DEVMGR_CLASS(USB_CLASS_STORAGE, 6, 0x50) // (SCSI's commands, only with bulk transfers)
#define FLUSH_AFTER 100 // (in 100ths of a second)
#define BUSY_LOOKS 2000
#define BUS_TIME 800 // how long to wait for the bus's driver (FS drivers don't wait for more than 1000)

// Any of the packets that devmgr, VFS or an FS driver sends
union packet {
	devmgr_packet header; // (VFS's is the same)
	devmgr_driver_find_device found;
	devmgr_device_connect device;
	devmgr_driver_engine_connect engine;
	vfs_disk_read read;
	vfs_disk_write write;
	vfs_disk_sync sync;
	char data[sizeof(vfs_disk_write) + VFS_DISK_READ_MAX];
	vfs_disk_fs_driver fs;
};

static struct disk *disks = NULL;
static cap_id vfs = { 0 }; // (once it has us)

u64 now(void){
	u64 time = 0;
	get_time(&time);
	return time;
}

static struct disk *find(u32 id){
	struct disk *d = disks;
	while(d != NULL && (d->id != id || d->gone)){
		d = d->next;
	}
	return d;
}

// ---- VFS ----
static void tell_vfs(struct disk *d){
	const vfs_disk_register vdr = {
		.header = { VFS_DISK_REGISTER, sizeof(vdr) - sizeof(vfs_packet) },
		.localid = d->id,
		.block_size = d->block_size,
		.blocks = d->blocks,
		.readable = true,
		.writable = d->writable,
	};
	if(vfs.id != 0 && d->ready && !d->told){
		d->told = ipc_reply(vfs, (void *)&vdr, sizeof(vdr), NULL, 0);
	}
}

static void engine_connected(cap_id cap){
	vfs = cap;
	for(struct disk *d = disks; d != NULL; d = d->next){
		tell_vfs(d);
	}
}

static void disk_lost(struct disk *d){
	const vfs_disk_gone vdg = {
		.header = { VFS_DISK_GONE, sizeof(vdg) - sizeof(vfs_packet) },
		.localid = d->id,
	};
	usb_close(&d->usb);
	d->gone = true;
	if(d->told){
		ipc_reply(vfs, (void *)&vdg, sizeof(vdg), NULL, 0);
	}
	d->told = false;
}

// ---- Finding them ----
static void ask_to_connect(const struct disk *d){
	if(!devmgr_dev_connect(d->id)){
		printf("USB-STORAGE: couldn't talk to devmgr\n");
	}
}

static void disk_found(u32 id){
	struct disk *d = calloc(1, sizeof(struct disk));
	if(d == NULL){
		printf("USB-STORAGE: no memory\n");
		return;
	}
	d->id = id;
	d->next = disks;
	disks = d;
	ask_to_connect(d);
}

static void connected(u32 id, cap_id cap){
	struct disk *d = find(id);
	if(d == NULL){
		cap_destroy(cap);
		return;
	}
	usb_close(&d->usb);
	d->no_bus = !usb_open(&d->usb, id, cap);
	if(!d->no_bus && disk_start(d)){
		tell_vfs(d);
	}else if(d->no_bus){
		usb_close(&d->usb); // (we'll get another, or hear that it's gone)
		ask_to_connect(d);
	}else if(d->ready){ // (it isn't the same one)
		disk_lost(d);
	}
}

static void from_devmgr(const union packet *p, size_t size, cap_id cap){
	const u32 type = p->header.type;
	if(size == sizeof(p->found) && type == DEVMGR_DRIVER_FIND_DEVICE){
		disk_found(p->found.Did);
	}else if(size == sizeof(p->device) && type == DEVMGR_DEVICE_CONNECT && cap.id != 0){
		connected(p->device.Did, cap);
	}else if(size == sizeof(p->device) && type == DEVMGR_DEVICE_GONE){
		struct disk *d = find(p->device.Did);
		if(d != NULL){
			printf("USB-STORAGE: %s has been unplugged\n", d->ready ? d->name : "one that we couldn't use");
			disk_lost(d);
		}
	}else if(size == sizeof(p->engine) && type == DEVMGR_DRIVER_ENGINE_CONNECT){
		engine_connected(p->engine.cap);
	}else{
		printf("USB-STORAGE: not handling 0x%x atm\n", (unsigned)type);
	}
}

bool wait_for_bus(struct disk *d){
	const u64 end = now() + BUS_TIME;
	usb_close(&d->usb);
	ask_to_connect(d);
	while(!d->gone && d->usb.cap.id == 0 && now() < end){
		union packet *p = malloc(sizeof(*p)); // (what's being done has the other one, and this can happen inside itself)
		cap_id from = devmgr_get_cap(), cap = { 0 };
		const size_t size = (p != NULL) ? ipc_recv(&from, p, sizeof(*p), &cap, 1, false) : 0;
		if(size >= sizeof(p->header)){
			from_devmgr(p, size, cap);
		}else{
			thread_sleep(10);
		}
		free(p);
	}
	return !d->gone && d->usb.cap.id != 0;
}

// Those that have been unplugged aren't freed until nothing's using them
static void free_lost(void){
	for(struct disk **p = &disks; *p != NULL; ){
		struct disk *d = *p;
		if(d->gone){
			*p = d->next;
			free(d);
		}else{
			p = &d->next;
		}
	}
}

// ---- What they're asked to do ----
static void read_blocks(cap_id from, const vfs_disk_read *vdr){
	static union {
		vfs_disk_read_reply reply;
		char data[sizeof(vfs_disk_read_reply) + VFS_DISK_READ_MAX];
	} r;
	struct disk *d = find(vdr->localid);
	u32 count = vdr->count;
	if(d == NULL || !d->ready || !disk_read(d, vdr->block, count, r.reply.data)){
		count = 0;
	}
	const size_t size = sizeof(r.reply) + ((count > 0) ? count * d->block_size : 0);
	r.reply.header = (vfs_packet){ VFS_DISK_READ, size - sizeof(vfs_packet) };
	r.reply.localid = vdr->localid;
	r.reply.uid = vdr->uid;
	r.reply.count = count;
	if(!ipc_reply(from, &r, size, NULL, 0)){
		printf("USB-STORAGE: couldn't answer a read\n");
	}
}

// Say how much of something that isn't a read has been done
static void answer(cap_id from, u32 type, u32 localid, u32 uid, u32 count){
	const vfs_disk_read_reply reply = {
		.header = { type, sizeof(reply) - sizeof(vfs_packet) },
		.localid = localid,
		.uid = uid,
		.count = count,
	};
	if(!ipc_reply(from, (void *)&reply, sizeof(reply), NULL, 0)){
		printf("USB-STORAGE: couldn't answer an FS driver\n");
	}
}

static void write_blocks(cap_id from, const vfs_disk_write *vdw, size_t length){
	struct disk *d = find(vdw->localid);
	const bool ok = d != NULL && d->ready && vdw->count <= VFS_DISK_READ_MAX / d->block_size && length == (size_t)vdw->count * d->block_size
		&& disk_write(d, vdw->block, vdw->count, vdw->data);
	if(d != NULL && !d->changed){
		d->changed = true;
		d->flush_at = now() + FLUSH_AFTER;
	}
	answer(from, VFS_DISK_WRITE, vdw->localid, vdw->uid, ok ? vdw->count : 0);
}

static bool flush(struct disk *d){
	d->changed = false;
	return disk_flush(d);
}

static void sync_disk(cap_id from, const vfs_disk_sync *vds){
	struct disk *d = find(vds->localid);
	bool ok = (d != NULL && d->ready);
	if(ok){
		ok = (!d->changed || flush(d)) && !d->sync_failed;
		d->sync_failed = false;
	}
	answer(from, VFS_DISK_SYNC, vds->localid, vds->uid, ok ? 1 : 0);
}

// Flush those that were written to a while ago. Returns if there are any that weren't
static bool flush_some(void){
	bool any = false;
	for(struct disk *d = disks; d != NULL; d = d->next){
		if(d->changed && !d->gone && now() >= d->flush_at){
			d->sync_failed = !flush(d) || d->sync_failed;
		}
		any = any || (d->changed && !d->gone);
	}
	return any;
}

static void from_fs(cap_id from, const union packet *p, size_t size){
	const u32 type = p->header.type;
	if(size == sizeof(p->read) && type == VFS_DISK_READ){
		read_blocks(from, &p->read);
	}else if(size >= sizeof(p->write) && type == VFS_DISK_WRITE){
		write_blocks(from, &p->write, size - sizeof(p->write));
	}else if(size == sizeof(p->sync) && type == VFS_DISK_SYNC){
		sync_disk(from, &p->sync);
	}else if(size == sizeof(p->fs) && type == VFS_DISK_FS_DRIVER){
		printf("USB-STORAGE: an FS driver has disk %u\n", (unsigned)p->fs.localid);
	}else{
		printf("USB-STORAGE: not handling 0x%x atm\n", (unsigned)type);
	}
}

// Something's gone: the bus's driver, for one of our disks, or an FS driver
static void cap_gone(cap_id cap){
	for(struct disk *d = disks; d != NULL; d = d->next){
		if(d->usb.cap.id == cap.id){
			usb_close(&d->usb);
			ask_to_connect(d);
			return;
		}
	}
	if(cap.id != vfs.id && cap.id != devmgr_get_cap().id){
		cap_destroy(cap); // (it's ours to free. There's one for each disk that an FS driver has had)
	}
}

int main(void){
	if(!devmgr_driv_init("USB-Storage", "DISK", "STORAGE") || !devmgr_driv_find_class("USB", STORAGE, DEVMGR_CLASS_ALL)){
		printf("USB-STORAGE: FAILURE telling devmgr about us\n");
		return 1;
	}
	printf("USB-STORAGE: started\n");
	u32 quiet = 0; // how often we've looked, and there wasn't anything
	while(1){
		static union packet p;
		cap_id from = { CAP_ALL }, cap = { 0 };
		const bool waiting = flush_some();
		free_lost();
		const size_t size = ipc_recv(&from, &p, sizeof(p), &cap, 1, !waiting);
		if(size >= sizeof(p.header) && from.id == devmgr_get_cap().id){
			from_devmgr(&p, size, cap);
		}else if(size >= sizeof(p.header)){
			quiet = 0;
			from_fs(from, &p, size);
		}else if(size == 0 && from.id != CAP_ALL){
			cap_gone(from);
		}else if(quiet++ < BUSY_LOOKS){
			yield(); // (whoever's writing will probably ask for more straight away)
		}else{
			thread_sleep(10);
		}
	}
}
