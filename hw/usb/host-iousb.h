#ifndef HW_USB_HOST_IOUSB_H
#define HW_USB_HOST_IOUSB_H

typedef struct USBHostStorage USBHostStorage;

USBHostStorage *usb_host_storage_open(uint64_t entry);
void usb_host_storage_close(USBHostStorage *storage);
void usb_host_storage_submit(USBHostStorage *storage, USBPacket *p,
                             size_t length);
void usbip_complete_data(USBPacket *p, size_t actual);
void usb_host_storage_cancel(USBHostStorage *storage, USBPacket *p);
bool usb_host_storage_clear_halt(USBHostStorage *storage, int address);

#endif
