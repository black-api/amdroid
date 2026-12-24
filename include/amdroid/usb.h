#ifndef AMDROID_USB_H
#define AMDROID_USB_H
#include "amdroid/types.h"
/* A USB mass-storage disk (bulk-only transport, SCSI commands). */
int usb_disk_present(void);
void usb_disk_info(u32 *blocks, u32 *block_size, char vendor[9], char product[17]);
int usb_disk_read(u32 lba, u32 count, void *buf);
int usb_disk_write(u32 lba, u32 count, const void *buf);

/* Class-driver plumbing over xHCI (additive; used by the UVC driver).
 * A control transfer on EP0 of slot (setup bytes, data may be NULL when
 * len is 0). Returns 0 on success. */
int usb_xfer_control(int slot, const u8 setup[8], int dir_in, u8 *data, u16 len);
/* SET_INTERFACE. Returns 0 on success. */
int usb_set_interface(int slot, int iface, int alt);
/* Configure a streaming IN endpoint (isochronous, bulk or interrupt by
 * bmAttributes bits 1:0 of the endpoint descriptor) for UVC altsettings.
 * Returns the endpoint's device-context index, or -1. */
int usb_configure_stream_ep(int slot, u8 ep_addr, u16 mps_raw, u8 attrs);
/* Queue one packet-sized IN transfer on a configured streaming endpoint and
 * wait for it. Returns bytes transferred (>=0) or -1 on error/timeout. */
int usb_stream_in(int slot, int dci, u8 *buf, u32 len, u32 timeout_ms);
#endif
