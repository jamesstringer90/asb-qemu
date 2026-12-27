#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "hw/usb/usb.h"
#include "host-iousb.h"
#import <IOUSBHost/IOUSBHost.h>
#import <IOKit/usb/USB.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>

typedef struct StorageTransfer {
    USBHostStorage *storage;
    bool large;
    USBPacket *packet;
    QEMUBH *bh;
    NSMutableData *data;
    size_t actual;
    IOReturn status;
} StorageTransfer;

typedef struct StorageEndpoint {
    IOUSBHostPipe *pipe;
    StorageTransfer *pending;
    StorageTransfer *idle[2];
} StorageEndpoint;

struct USBHostStorage {
    IOUSBHostInterface *interface;
    StorageEndpoint ep[2];
};

static void storage_transfer_free(StorageTransfer *t)
{
    if (t) {
        qemu_bh_delete(t->bh);
        [t->data release];
        g_free(t);
    }
}

static void storage_abort(StorageEndpoint *ep)
{
    ep->pending->packet = NULL;
    ep->pending = NULL;
    [ep->pipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:NULL];
}

void usb_host_storage_close(USBHostStorage *storage)
{
    for (int i = 0; i < 2; i++) {
        StorageEndpoint *ep = &storage->ep[i];

        if (ep->pending) {
            storage_abort(ep);
        }
        storage_transfer_free(ep->idle[0]);
        storage_transfer_free(ep->idle[1]);
        [ep->pipe release];
    }
    [storage->interface destroy];
    [storage->interface release];
    g_free(storage);
}

USBHostStorage *usb_host_storage_open(uint64_t entry)
{
    io_service_t node = IOServiceGetMatchingService(
        kIOMainPortDefault, IORegistryEntryIDMatching(entry));

    if (!node) {
        return NULL;
    }
    @autoreleasepool {
        USBHostStorage *s = g_new0(USBHostStorage, 1);
        const IOUSBInterfaceDescriptor *iface;
        const IOUSBConfigurationDescriptor *config;
        const IOUSBEndpointDescriptor *desc = NULL;

        if (IOObjectConformsTo(node, "IOUSBHostInterface")) {
            s->interface = [[IOUSBHostInterface alloc] initWithIOService:node
                options:0 queue:nil error:NULL interestHandler:nil];
        }
        IOObjectRelease(node);
        iface = s->interface.interfaceDescriptor;
        config = s->interface.configurationDescriptor;

        if (!iface || !config || iface->bInterfaceClass != 8 ||
            iface->bInterfaceProtocol != 0x50 || iface->bNumEndpoints != 2 ||
            config->bNumInterfaces != 1 || iface->bAlternateSetting ||
            IOUSBGetNextInterfaceDescriptor(
                config, (const IOUSBDescriptorHeader *)iface)) {
            goto fail;
        }
        for (int i = 0; i < 2; i++) {
            StorageEndpoint *ep;

            desc = IOUSBGetNextEndpointDescriptor(
                config, iface, (const IOUSBDescriptorHeader *)desc);
            if (!desc || (desc->bmAttributes & 3) != USB_ENDPOINT_XFER_BULK) {
                goto fail;
            }
            ep = &s->ep[!!(desc->bEndpointAddress & USB_DIR_IN)];
            if (ep->pipe) {
                goto fail;
            }
            ep->pipe = [s->interface copyPipeWithAddress:desc->bEndpointAddress
                                                   error:NULL];
            if (!ep->pipe) {
                goto fail;
            }
        }
        return s;
fail:
        usb_host_storage_close(s);
        return NULL;
    }
}

bool usb_host_storage_clear_halt(USBHostStorage *s, int address)
{
    IOUSBHostPipe *pipe = s->ep[!!(address & USB_DIR_IN)].pipe;

    return pipe.endpointAddress == address && [pipe clearStallWithError:NULL];
}

void usb_host_storage_cancel(USBHostStorage *s, USBPacket *p)
{
    StorageEndpoint *ep = &s->ep[p->pid == USB_TOKEN_IN];

    if (ep->pending && ep->pending->packet == p) {
        storage_abort(ep);
    }
}

static void storage_complete(void *opaque)
{
    StorageTransfer *t = opaque;
    USBPacket *p = t->packet;
    StorageEndpoint *ep;

    if (!p) {
        storage_transfer_free(t);
        return;
    }
    ep = &t->storage->ep[p->pid == USB_TOKEN_IN];
    ep->pending = NULL;
    ep->idle[t->large] = t;
    t->packet = NULL;
    if (t->status != kIOReturnSuccess || t->actual > t->data.length) {
        p->status = (t->status == kIOUSBPipeStalled ||
                     t->status == kUSBHostReturnPipeStalled) ?
                    USB_RET_STALL : USB_RET_IOERROR;
    } else {
        p->status = USB_RET_SUCCESS;
        if (p->pid == USB_TOKEN_IN && t->actual) {
            usb_packet_copy(p, t->data.mutableBytes, t->actual);
        } else {
            p->actual_length += t->actual;
        }
    }
    usbip_complete_data(p, t->actual);
}

void usb_host_storage_submit(USBHostStorage *s, USBPacket *p, size_t length)
{
    bool in = p->pid == USB_TOKEN_IN;
    StorageEndpoint *ep = &s->ep[in];
    unsigned address = p->ep->nr | (in ? USB_DIR_IN : 0);
    bool large = length > p->ep->max_packet_size;

    if (ep->pending || ep->pipe.endpointAddress != address) {
        p->status = USB_RET_STALL;
        return;
    }
    @autoreleasepool {
        StorageTransfer *t = ep->idle[large];

        ep->idle[large] = NULL;
        if (!t) {
            t = g_new0(StorageTransfer, 1);
            t->storage = s;
            t->large = large;
            t->bh = qemu_bh_new(storage_complete, t);
        }
        t->packet = p;
        if (t->data.length != length) {
            [t->data release];
            t->data = nil;
            if (length) {
                t->data = [[s->interface ioDataWithCapacity:length
                                                      error:NULL] retain];
                if (!t->data) {
                    t->data = [[NSMutableData alloc] initWithLength:length];
                }
            }
        }
        if (!in && length) {
            int offset = p->actual_length;

            usb_packet_copy(p, t->data.mutableBytes, length);
            p->actual_length = offset;
        }
        if (![ep->pipe enqueueIORequestWithData:t->data completionTimeout:0
              error:NULL completionHandler:^(IOReturn status, NSUInteger actual) {
                  t->status = status;
                  t->actual = actual;
                  qemu_bh_schedule(t->bh);
              }]) {
            storage_transfer_free(t);
            p->status = USB_RET_IOERROR;
            return;
        }
        ep->pending = t;
        p->status = USB_RET_ASYNC;
    }
}
