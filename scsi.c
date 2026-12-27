//              ---- scsi.c ----
// this source code (making up part of the USB storage driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// Sending SCSI's commands over USB. Each has three parts: what to do, the data, and how it went

#include "string.h"

#include "storage.h"

#define COMMAND_TIME 7000 // ms (FS drivers don't wait for more than 10 seconds)
#define COMMAND_LENGTH 31
#define COMMAND_SIGNATURE 0x43425355
#define STATUS_LENGTH 13
#define STATUS_SIGNATURE 0x53425355
#define STATUS_GOOD 0
#define STATUS_FAILED 1
#define RESET 0xFF // (a request for the interface)
#define REQUEST_SENSE 0x03
#define SENSE_LENGTH 18

struct command {
	u32 signature, tag, length;
	u8 flags; // USB_IN
	u8 unit;
	u8 packet_length;
	u8 packet[SCSI_PACKET];
} __attribute__((packed));
_Static_assert(sizeof(struct command) == COMMAND_LENGTH, "it's sent as it is");

struct status {
	u32 signature, tag;
	u32 missing;
	u8 status;
} __attribute__((packed));
_Static_assert(sizeof(struct status) == STATUS_LENGTH, "it comes as it is");

// (everything that's sent to it says what happened with this)
static usb_status see(struct disk *d, usb_status status){
	d->no_bus = d->no_bus || status == usb_gone;
	return status;
}

static scsi_result start_again(struct disk *d, u8 endpoint){
	const usb_status status = see(d, usb_control_transfer(&d->usb, USB_TO_ENDPOINT, USB_CLEAR_FEATURE, 0, endpoint, NULL, NULL));
	return (status == usb_ok) ? scsi_ok : (status == usb_gone) ? scsi_gone : scsi_broken;
}

scsi_result scsi_reset(struct disk *d){
	const usb_status status = see(d, usb_control_transfer(&d->usb, USB_CLASS | USB_TO_INTERFACE, RESET, 0, d->usb.about.number, NULL, NULL));
	if(status == usb_gone){
		return scsi_gone;
	}
	const scsi_result in = start_again(d, d->in);
	return (in == scsi_ok) ? start_again(d, d->out) : in;
}

static scsi_result get_status(struct disk *d, u32 *missing){
	struct status s;
	u32 length = 0;
	usb_status status = usb_failed;
	for(int tries = 0; tries < 2 && (status != usb_ok || length == 0); tries++){ // (the first can be a stall)
		length = sizeof(s);
		status = see(d, usb_data_transfer(&d->usb, d->in, &s, &length, COMMAND_TIME));
		if(status == usb_gone){
			return scsi_gone;
		}
	}
	if(status != usb_ok || length != sizeof(s) || s.signature != STATUS_SIGNATURE || s.tag != d->tag || s.status > STATUS_FAILED){
		return scsi_broken;
	}
	*missing = s.missing;
	return (s.status == STATUS_GOOD) ? scsi_ok : scsi_failed;
}

static scsi_result try_command(struct disk *d, const u8 *packet, u32 packet_length, bool to_disk, void *data, u32 length){
	struct command c = {
		.signature = COMMAND_SIGNATURE,
		.tag = ++d->tag,
		.length = length,
		.flags = to_disk ? 0 : USB_IN,
		.packet_length = packet_length,
	};
	u32 done = sizeof(c), missing = 0;
	memcpy(c.packet, packet, packet_length);
	usb_status status = see(d, usb_data_transfer(&d->usb, d->out, &c, &done, COMMAND_TIME));
	if(status != usb_ok || done != sizeof(c)){
		return (status == usb_gone) ? scsi_gone : scsi_broken;
	}
	done = length;
	if(length > 0){
		status = see(d, usb_data_transfer(&d->usb, to_disk ? d->out : d->in, data, &done, COMMAND_TIME));
		if(status != usb_ok && status != usb_stalled){ // (a stall means that there isn't any more)
			return (status == usb_gone) ? scsi_gone : scsi_broken;
		}
	}
	const scsi_result result = get_status(d, &missing);
	return (result == scsi_ok && (status != usb_ok || done != length || missing != 0)) ? scsi_failed : result;
}

scsi_result scsi_command(struct disk *d, const u8 *packet, u32 packet_length, bool to_disk, void *data, u32 length, struct scsi_sense *sense){
	const scsi_result result = try_command(d, packet, packet_length, to_disk, data, length);
	if(sense != NULL){
		*sense = (struct scsi_sense){ 0, 0 };
	}
	if(result == scsi_broken){
		return (scsi_reset(d) == scsi_gone) ? scsi_gone : scsi_broken;
	}
	if(result == scsi_failed){ // (it won't do anything else until it's been asked why)
		const u8 ask[6] = { REQUEST_SENSE, [4] = SENSE_LENGTH };
		u8 answer[SENSE_LENGTH];
		const scsi_result asked = try_command(d, ask, sizeof(ask), false, answer, sizeof(answer));
		if(asked == scsi_gone || asked == scsi_broken){
			return (asked == scsi_broken) ? scsi_reset(d) == scsi_gone ? scsi_gone : scsi_broken : scsi_gone;
		}
		if(asked == scsi_ok && sense != NULL){
			*sense = (struct scsi_sense){ answer[2] & 0xF, answer[12] };
		}
	}
	return result;
}
