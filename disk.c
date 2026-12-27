//              ---- disk.c ----
// this source code (making up part of the USB storage driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// What disks are asked to do

#include "string.h"

#include "storage.h"

#define TEST_READY 0x00
#define INQUIRY 0x12
#define INQUIRY_LENGTH 36
#define MODE_SENSE 0x1A
#define MODE_LENGTH 4
#define MODE_READ_ONLY 0x80
#define READ_CAPACITY 0x25
#define READ_10 0x28
#define WRITE_10 0x2A
#define SYNCHRONIZE 0x35
#define READ_16 0x88
#define WRITE_16 0x8A
#define READ_CAPACITY_16 0x9E
#define TYPE_DISK 0
#define TYPE_CD 5

#define TRIES 3
#define READY_TIME 500 // how long one can take to be ready (in 100ths of a second)

static u32 big_endian(const u8 *from){
	return (u32)from[0] << 24 | from[1] << 16 | from[2] << 8 | from[3];
}

static void to_big_endian(u8 *to, u32 value){
	to[0] = value >> 24;
	to[1] = value >> 16;
	to[2] = value >> 8;
	to[3] = value;
}

// Try a command a few times. If the bus's driver ends, this waits for the next one, and then asks again: doing any
// of these twice is the same as once
static bool ask(struct disk *d, const u8 *packet, u32 packet_length, bool to_disk, void *data, u32 length, struct scsi_sense *sense){
	struct scsi_sense why = { 0, 0 };
	for(int tries = 0; tries < TRIES && !d->gone; tries++){
		const scsi_result result = (d->usb.cap.id != 0) ? scsi_command(d, packet, packet_length, to_disk, data, length, &why) : scsi_gone;
		if(result == scsi_ok){
			return true;
		}
		if(result == scsi_gone && !wait_for_bus(d)){
			break;
		}
		if(result == scsi_failed && why.key == SENSE_ILLEGAL){
			break; // (it never will)
		}
	}
	if(sense != NULL){
		*sense = why;
	}
	return false;
}

static bool wait_ready(struct disk *d){
	const u8 test[6] = { TEST_READY };
	const u64 end = now() + READY_TIME;
	struct scsi_sense why;
	while(1){
		const scsi_result result = scsi_command(d, test, sizeof(test), false, NULL, 0, &why);
		if(result == scsi_ok || result == scsi_gone || now() > end){
			return result == scsi_ok;
		}
		thread_sleep(100);
	}
}

static bool get_size(struct disk *d, u64 *blocks, u32 *block_size){
	const u8 ask_10[10] = { READ_CAPACITY };
	u8 answer[32]; // (the last block, and how big they are)
	if(scsi_command(d, ask_10, sizeof(ask_10), false, answer, 8, NULL) != scsi_ok){
		return false;
	}
	*blocks = (u64)big_endian(answer) + 1;
	*block_size = big_endian(answer + 4);
	if(big_endian(answer) == 0xFFFFFFFF){ // (there are more than that can say)
		const u8 ask_16[16] = { READ_CAPACITY_16, 0x10, [13] = sizeof(answer) };
		if(scsi_command(d, ask_16, sizeof(ask_16), false, answer, sizeof(answer), NULL) != scsi_ok){
			return false;
		}
		*blocks = ((u64)big_endian(answer) << 32 | big_endian(answer + 4)) + 1;
		*block_size = big_endian(answer + 8);
	}
	return *block_size >= 512 && *block_size <= VFS_DISK_READ_MAX && (*block_size & (*block_size - 1)) == 0;
}

static bool is_read_only(struct disk *d){
	const u8 ask_mode[6] = { MODE_SENSE, 0, 0x3F, 0, 192 };
	u8 answer[192] = { 0 };
	// (there's usually less than that, which isn't an error here. If it doesn't say, it's not)
	scsi_command(d, ask_mode, sizeof(ask_mode), false, answer, sizeof(answer), NULL);
	return answer[2] & MODE_READ_ONLY;
}

bool disk_start(struct disk *d){
	const u8 inquiry[6] = { INQUIRY, [4] = INQUIRY_LENGTH };
	u8 about[INQUIRY_LENGTH];
	char name[sizeof(d->name)];
	u64 blocks;
	u32 block_size;
	d->in = usb_find_endpoint(&d->usb, usb_bulk, USB_IN);
	d->out = usb_find_endpoint(&d->usb, usb_bulk, 0);
	if(d->in == 0 || d->out == 0){
		return false;
	}
	// (the last driver could have ended in the middle of a command. If that was a write, the disk would write what we
	// send it next)
	if(scsi_reset(d) != scsi_ok || scsi_command(d, inquiry, sizeof(inquiry), false, about, sizeof(about), NULL) != scsi_ok){
		if(!d->no_bus){
			printf("USB-STORAGE: it isn't answering\n");
		}
		return false;
	}
	const u8 type = about[0] & 0x1F;
	if((type != TYPE_DISK && type != TYPE_CD) || !wait_ready(d) || !get_size(d, &blocks, &block_size)){
		if(!d->no_bus){
			printf("USB-STORAGE: there isn't a disk in it, or we can't use it\n");
		}
		return false;
	}
	memcpy(name, about + 8, sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	if(d->ready){
		return d->blocks == blocks && d->block_size == block_size && strcmp(d->name, name) == 0;
	}
	strcpy(d->name, name);
	d->blocks = blocks;
	d->block_size = block_size;
	d->writable = (type == TYPE_DISK && !is_read_only(d));
	d->ready = true;
	printf("USB-STORAGE: %s: %u MB%s\n", d->name, (unsigned)(blocks * block_size >> 20), d->writable ? "" : ", read-only");
	return true;
}

static bool has_blocks(const struct disk *d, u64 block, u32 count){
	return count > 0 && count <= VFS_DISK_READ_MAX / d->block_size && block < d->blocks && count <= d->blocks - block;
}

static bool move(struct disk *d, bool write, u64 block, u32 count, void *data){
	u8 packet[SCSI_PACKET] = { 0 };
	u32 length;
	if(block >> 32 != 0){
		packet[0] = write ? WRITE_16 : READ_16;
		to_big_endian(&packet[2], block >> 32);
		to_big_endian(&packet[6], (u32)block);
		to_big_endian(&packet[10], count);
		length = 16;
	}else{
		packet[0] = write ? WRITE_10 : READ_10;
		to_big_endian(&packet[2], (u32)block);
		packet[7] = count >> 8;
		packet[8] = count;
		length = 10;
	}
	return has_blocks(d, block, count) && ask(d, packet, length, write, data, count * d->block_size, NULL);
}

bool disk_read(struct disk *d, u64 block, u32 count, void *to){
	return move(d, false, block, count, to);
}

bool disk_write(struct disk *d, u64 block, u32 count, const void *from){
	return d->writable && move(d, true, block, count, (void *)from);
}

bool disk_flush(struct disk *d){
	const u8 packet[10] = { SYNCHRONIZE };
	struct scsi_sense why;
	if(d->no_flush || ask(d, packet, sizeof(packet), false, NULL, 0, &why)){
		return true;
	}
	if(why.key == SENSE_ILLEGAL){ // (most sticks don't have a cache)
		d->no_flush = true;
		return true;
	}
	return false;
}
