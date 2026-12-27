#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "host-iousb.h"

#define TYPE_USB_IP "usb-ip"
#define IOUSB_PATH "/IOUSBHostInterface/"
OBJECT_DECLARE_SIMPLE_TYPE(USBIPState, USB_IP)

enum {
    USBIP_VERSION = 0x0111,
    OP_REQ_IMPORT = 0x8003,
    OP_REP_IMPORT = 3,
    USBIP_CMD_SUBMIT = 1,
    USBIP_CMD_UNLINK = 2,
    USBIP_RET_SUBMIT = 3,
    USBIP_RET_UNLINK = 4,
    USBIP_HEADER = 48,
    USBIP_IMPORT_SIZE = 320,
    USBIP_MAX_PENDING = 64,
    USBIP_ISO_DEPTH = 12,
    USBIP_ISO_DESC = 16,
    USBIP_ISO_ASAP = 2,
};

#define USBIP_UNLINK_BIT (1u << 31)

typedef struct USBIPStream {
    GQueue ready;
    unsigned int pending;
    uint16_t interval;
    bool error;
} USBIPStream;

typedef struct USBIPTransfer {
    USBPacket *packet;
    uint32_t length;
    int offset;
    bool in;
    bool reset;
    USBIPStream *stream;
    uint8_t setup[8];
} USBIPTransfer;

struct USBIPState {
    USBDevice dev;
    USBHostStorage *storage;
    CharFrontend chr;
    char *busid;
    uint32_t devid;
    uint32_t seq;
    GHashTable *pending;
    GByteArray *input;
    GByteArray *output;
    unsigned int needed;
    unsigned int received;
    unsigned int sent;
    guint watch;
    QEMUBH *flush;
    bool failed;
    GBytes *config;
    uint8_t alternate[256];
    USBIPStream streams[2][USB_MAX_ENDPOINTS + 1];
};

static gboolean usbip_writable(void *channel, GIOCondition cond, void *opaque)
{
    USBIPState *s = opaque;

    s->watch = 0;
    qemu_bh_schedule(s->flush);
    return G_SOURCE_REMOVE;
}

static void usbip_flush(void *opaque)
{
    USBIPState *s = opaque;
    int n;

    if (s->failed) {
        qemu_chr_fe_disconnect(&s->chr);
        return;
    }
    if (s->watch || !s->output->len) {
        return;
    }
    n = qemu_chr_fe_write(&s->chr, s->output->data + s->sent,
                          s->output->len - s->sent);
    if (!s->needed) {
        return;
    }
    if (n > 0) {
        s->sent += n;
        if (s->sent == s->output->len) {
            g_byte_array_set_size(s->output, 0);
            s->sent = 0;
        }
    } else if (n < 0 && errno != EAGAIN) {
        qemu_chr_fe_disconnect(&s->chr);
        return;
    }
    if (s->output->len) {
        s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                         usbip_writable, s);
        if (!s->watch) {
            qemu_chr_fe_disconnect(&s->chr);
        }
    }
}

static uint8_t *usbip_enqueue(USBIPState *s, unsigned int len)
{
    unsigned int offset = s->output->len;

    qemu_bh_schedule(s->flush);
    if (s->sent && offset + len > 8 * MiB) {
        g_byte_array_remove_range(s->output, 0, s->sent);
        offset -= s->sent;
        s->sent = 0;
    }
    if (s->failed || offset + len > 8 * MiB) {
        s->failed = true;
        return NULL;
    }
    g_byte_array_set_size(s->output, offset + len);
    return memset(s->output->data + offset, 0, MIN(len, USBIP_HEADER));
}

static void usbip_submit(USBIPState *s, USBPacket *p, bool in,
                         size_t len, uint8_t *control)
{
    USBIPTransfer *t;
    uint8_t *h;
    int ep = p ? p->ep->nr : 0;
    bool iso = p && p->ep->type == USB_ENDPOINT_XFER_ISOC;
    USBIPStream *stream = &s->streams[in][ep];

    if (!s->dev.attached || !s->needed || len > MiB ||
        g_hash_table_size(s->pending) >= USBIP_MAX_PENDING) {
        if (p) {
            p->status = USB_RET_IOERROR;
        } else {
            s->failed = true;
            qemu_bh_schedule(s->flush);
        }
        return;
    }
    h = usbip_enqueue(s, USBIP_HEADER + (in ? 0 : len) +
                      (iso ? USBIP_ISO_DESC : 0));
    if (!h) {
        if (p) {
            p->status = USB_RET_IOERROR;
        }
        return;
    }
    do {
        s->seq = (s->seq + 1) & ~USBIP_UNLINK_BIT;
    } while (!s->seq || g_hash_table_contains(s->pending,
                                              GUINT_TO_POINTER(s->seq)));
    t = g_new0(USBIPTransfer, 1);
    t->packet = iso ? NULL : p;
    t->length = len;
    t->offset = ep ? p->actual_length : 0;
    t->in = in;
    g_hash_table_insert(s->pending, GUINT_TO_POINTER(s->seq), t);

    stl_be_p(h, USBIP_CMD_SUBMIT);
    stl_be_p(h + 4, s->seq);
    stl_be_p(h + 8, s->devid);
    stl_be_p(h + 12, in);
    stl_be_p(h + 16, ep);
    stl_be_p(h + 24, len);
    stl_be_p(h + 28, UINT32_MAX);
    stl_be_p(h + 36, stream->interval);
    if (iso) {
        uint8_t *desc = h + USBIP_HEADER + (in ? 0 : len);

        t->stream = stream;
        stream->pending++;
        stl_be_p(h + 20, USBIP_ISO_ASAP);
        stl_be_p(h + 32, 1);
        memset(desc, 0, USBIP_ISO_DESC);
        stl_be_p(desc + 4, len);
    }
    if (!p) {
        t->reset = true;
        h[41] = USB_REQ_SET_CONFIGURATION;
        return;
    }
    if (!ep) {
        memcpy(t->setup, s->dev.setup_buf, sizeof(t->setup));
        memcpy(h + 40, t->setup, sizeof(t->setup));
        if (!in && len) {
            memcpy(h + USBIP_HEADER, control, len);
        }
    } else if (!in && len) {
        usb_packet_copy(p, h + USBIP_HEADER, len);
    }
    p->status = iso ? USB_RET_SUCCESS : USB_RET_ASYNC;
}

static void usbip_unlink(USBIPState *s, USBIPTransfer *t, uint32_t seq)
{
    uint8_t *h = usbip_enqueue(s, USBIP_HEADER);

    t->packet = NULL;
    t->stream = NULL;
    if (h) {
        stl_be_p(h, USBIP_CMD_UNLINK);
        stl_be_p(h + 4, seq | USBIP_UNLINK_BIT);
        stl_be_p(h + 8, s->devid);
        stl_be_p(h + 20, seq);
    }
}

static void usbip_cancel(USBDevice *dev, USBPacket *p)
{
    USBIPState *s = USB_IP(dev);
    GHashTableIter it;
    gpointer key, value;

    if (!s->needed) {
        return;
    }
    if (s->storage && p->ep->nr) {
        usb_host_storage_cancel(s->storage, p);
        return;
    }
    g_hash_table_iter_init(&it, s->pending);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        USBIPTransfer *t = value;

        if (t->packet == p) {
            usbip_unlink(s, t, GPOINTER_TO_UINT(key));
            return;
        }
    }
}

static void usbip_stop_iso(USBIPState *s, int iface)
{
    for (int in = 0; in < 2; in++) {
        int pid = in ? USB_TOKEN_IN : USB_TOKEN_OUT;

        for (int i = 1; i <= USB_MAX_ENDPOINTS; i++) {
            USBIPStream *stream = &s->streams[in][i];

            if (iface >= 0 && usb_ep_get(&s->dev, pid, i)->ifnum != iface) {
                continue;
            }
            if (s->needed && stream->pending) {
                GHashTableIter it;
                gpointer key, value;

                g_hash_table_iter_init(&it, s->pending);
                while (g_hash_table_iter_next(&it, &key, &value)) {
                    USBIPTransfer *t = value;

                    if (t->stream == stream) {
                        usbip_unlink(s, t, GPOINTER_TO_UINT(key));
                    }
                }
            }
            g_queue_clear_full(&stream->ready, (GDestroyNotify)g_bytes_unref);
            stream->pending = 0;
            stream->error = false;
        }
    }
}

static void usbip_reset(USBDevice *dev)
{
    USBIPState *s = USB_IP(dev);
    bool configured = dev->configuration || g_hash_table_size(s->pending);

    usbip_stop_iso(s, -1);
    for (int i = 0; i <= 2 * USB_MAX_ENDPOINTS; i++) {
        int pid = i & 1 ? USB_TOKEN_IN : USB_TOKEN_OUT;
        USBEndpoint *ep = usb_ep_get(dev, pid, (i + 1) / 2);
        USBPacket *p;

        while ((p = QTAILQ_FIRST(&ep->queue))) {
            p->status = USB_RET_REMOVE_FROM_QUEUE;
            dev->port->ops->complete(dev->port, p);
        }
        ep->halted = false;
    }
    dev->configuration = 0;
    memset(s->alternate, 0, sizeof(s->alternate));
    usb_ep_reset(dev);
    if (configured && dev->attached && s->needed) {
        usbip_submit(s, NULL, false, 0, NULL);
    }
}

static void usbip_control(USBDevice *dev, USBPacket *p, int request,
                          int value, int index, int length, uint8_t *data)
{
    USBIPState *s = USB_IP(dev);

    switch (request) {
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
        if (s->storage) {
            if (value || length ||
                !usb_host_storage_clear_halt(s->storage, index)) {
                p->status = USB_RET_STALL;
            }
            return;
        }
        break;
    case DeviceOutRequest | USB_REQ_SET_ADDRESS:
        dev->addr = value;
        return;
    case DeviceOutRequest | USB_REQ_SET_CONFIGURATION:
        usbip_stop_iso(s, -1);
        break;
    case InterfaceOutRequest | USB_REQ_SET_INTERFACE:
        if (index > UINT8_MAX || value > UINT8_MAX || length) {
            p->status = USB_RET_STALL;
            return;
        }
        usbip_stop_iso(s, index);
        break;
    }
    usbip_submit(s, p, (request >> 8) & USB_DIR_IN, length, data);
}

static void usbip_iso(USBIPState *s, USBPacket *p, size_t length)
{
    bool in = p->pid == USB_TOKEN_IN;
    USBIPStream *stream = &s->streams[in][p->ep->nr];
    int size = p->ep->max_packet_size;

    if (!length) {
        return;
    }
    if (size <= 0 || (!in && length > size)) {
        p->status = USB_RET_IOERROR;
        return;
    }
    if (in) {
        GBytes *packet = g_queue_pop_head(&stream->ready);

        if (packet) {
            size_t bytes;
            const void *data = g_bytes_get_data(packet, &bytes);

            if (bytes > length) {
                p->status = USB_RET_BABBLE;
            } else if (bytes) {
                usb_packet_copy(p, (void *)data, bytes);
            }
            g_bytes_unref(packet);
        }
        while (p->status == USB_RET_SUCCESS &&
               stream->pending + stream->ready.length < USBIP_ISO_DEPTH &&
               g_hash_table_size(s->pending) < USBIP_MAX_PENDING - 1) {
            usbip_submit(s, p, true, size, NULL);
        }
    } else if (stream->pending < USBIP_ISO_DEPTH &&
               g_hash_table_size(s->pending) < USBIP_MAX_PENDING - 1) {
        usbip_submit(s, p, false, length, NULL);
    } else {
        p->status = USB_RET_IOERROR;
    }
    if (stream->error) {
        stream->error = false;
        p->status = USB_RET_IOERROR;
    }
}

static void usbip_data(USBDevice *dev, USBPacket *p)
{
    USBIPState *s = USB_IP(dev);
    size_t length = usb_packet_size(p);

    if (length > INT_MAX || p->actual_length < 0 ||
        (size_t)p->actual_length > length) {
        p->status = USB_RET_IOERROR;
        return;
    }
    length -= p->actual_length;
    switch (p->ep->type) {
    case USB_ENDPOINT_XFER_ISOC:
        usbip_iso(s, p, length);
        return;
    case USB_ENDPOINT_XFER_BULK:
        length = MIN(length, MiB);
        if (s->storage) {
            usb_host_storage_submit(s->storage, p, length);
            return;
        }
        break;
    case USB_ENDPOINT_XFER_INT:
        break;
    default:
        p->status = USB_RET_STALL;
        return;
    }
    usbip_submit(s, p, p->pid == USB_TOKEN_IN, length, NULL);
}

void usbip_complete_data(USBPacket *p, size_t actual)
{
    USBDevice *dev = p->ep->dev;

    if (p->status == USB_RET_SUCCESS && actual == MiB &&
        (size_t)p->actual_length < usb_packet_size(p)) {
        usbip_data(dev, p);
        if (p->status == USB_RET_ASYNC) {
            return;
        }
    }
    usb_packet_complete(dev, p);
}

static void usbip_endpoints(USBIPState *s)
{
    USBDevice *dev = &s->dev;
    const uint8_t *d;
    size_t len;
    int iface = -1;

    for (int i = 1; i <= USB_MAX_ENDPOINTS; i++) {
        usb_ep_set_type(dev, USB_TOKEN_IN, i, USB_ENDPOINT_XFER_INVALID);
        usb_ep_set_type(dev, USB_TOKEN_OUT, i, USB_ENDPOINT_XFER_INVALID);
        s->streams[0][i].interval = s->streams[1][i].interval = 0;
    }
    if (!s->config || !dev->configuration) {
        return;
    }
    d = g_bytes_get_data(s->config, &len);
    while (len >= 2 && d[0] >= 2 && d[0] <= len) {
        if (d[1] == USB_DT_INTERFACE && d[0] >= 9) {
            iface = s->alternate[d[2]] == d[3] ? d[2] : -1;
        } else if (d[1] == USB_DT_ENDPOINT && d[0] >= 7 && iface >= 0) {
            bool in = d[2] & USB_DIR_IN;
            int pid = in ? USB_TOKEN_IN : USB_TOKEN_OUT;
            int ep = d[2] & 15;
            int type = d[3] & 3;

            if (ep && !(d[2] & 0x70) && type != USB_ENDPOINT_XFER_CONTROL) {
                usb_ep_set_type(dev, pid, ep, type);
                usb_ep_set_ifnum(dev, pid, ep, iface);
                usb_ep_set_max_packet_size(dev, pid, ep, lduw_le_p(d + 4));
                if (type != USB_ENDPOINT_XFER_BULK) {
                    bool exp = dev->speed >= USB_SPEED_HIGH ||
                               type == USB_ENDPOINT_XFER_ISOC;
                    s->streams[in][ep].interval = exp ?
                        1 << (CLAMP(d[6], 1, 16) - 1) : MAX(d[6], 1);
                }
            }
        }
        len -= d[0];
        d += d[0];
    }
}

static void usbip_control_done(USBIPState *s, const uint8_t *setup,
                               const uint8_t *data, unsigned int len)
{
    uint16_t value = lduw_le_p(setup + 2);
    uint16_t index = lduw_le_p(setup + 4);

    switch ((setup[0] << 8) | setup[1]) {
    case DeviceRequest | USB_REQ_GET_DESCRIPTOR:
        if (value != (USB_DT_CONFIG << 8) || len < 9 || data[0] < 9 ||
            data[1] != USB_DT_CONFIG || lduw_le_p(data + 2) != len) {
            return;
        }
        g_clear_pointer(&s->config, g_bytes_unref);
        s->config = g_bytes_new(data, len);
        break;
    case DeviceOutRequest | USB_REQ_SET_CONFIGURATION:
        s->dev.configuration = value;
        memset(s->alternate, 0, sizeof(s->alternate));
        break;
    case InterfaceOutRequest | USB_REQ_SET_INTERFACE:
        if (index >= ARRAY_SIZE(s->alternate)) {
            return;
        }
        s->alternate[index] = value;
        break;
    default:
        return;
    }
    usbip_endpoints(s);
}

static bool usbip_import(USBIPState *s, const uint8_t *h)
{
    USBDevice *dev = &s->dev;
    Error *err = NULL;
    uint32_t bus, addr;

    if (lduw_be_p(h) != USBIP_VERSION || lduw_be_p(h + 2) != OP_REP_IMPORT ||
        ldl_be_p(h + 4)) {
        return false;
    }
    if (s->received == 8) {
        s->needed = USBIP_IMPORT_SIZE;
        return true;
    }
    bus = ldl_be_p(h + 296);
    addr = ldl_be_p(h + 300);
    if (strncmp((const char *)h + 264, s->busid, 32) ||
        bus > UINT16_MAX || addr > UINT16_MAX) {
        return false;
    }
    s->devid = (bus << 16) | addr;
    switch (ldl_be_p(h + 304)) {
    case 1:
        dev->speed = USB_SPEED_LOW;
        break;
    case 2:
        dev->speed = USB_SPEED_FULL;
        break;
    case 3:
        dev->speed = USB_SPEED_HIGH;
        break;
    case 5:
    case 6:
        dev->speed = USB_SPEED_SUPER;
        break;
    default:
        return false;
    }
    if (!strcmp(s->busid, "asb") &&
        !memcmp(h + 8, IOUSB_PATH, strlen(IOUSB_PATH))) {
        const char *id = (const char *)h + 8 + strlen(IOUSB_PATH);
        uint64_t entry;
        uint8_t *reply;

        if (id[16] || qemu_strtou64(id, NULL, 16, &entry) || !entry) {
            return false;
        }
        s->storage = usb_host_storage_open(entry);
        reply = usbip_enqueue(s, 4);
        if (!reply) {
            return false;
        }
        stl_be_p(reply, !!s->storage);
    }
    dev->speedmask = 1 << dev->speed;
    usbip_reset(dev);
    usb_device_attach(dev, &err);
    if (err) {
        error_report_err(err);
        return false;
    }
    return true;
}

static bool usbip_reply(USBIPState *s, const uint8_t *h)
{
    uint32_t command = ldl_be_p(h);
    uint32_t seq = ldl_be_p(h + 4);
    int32_t status = ldl_be_p(h + 20);
    uint32_t actual = ldl_be_p(h + 24);
    uint32_t packets = ldl_be_p(h + 32);
    unsigned int length;
    gpointer key = GUINT_TO_POINTER(seq & ~USBIP_UNLINK_BIT);
    USBIPTransfer *t = g_hash_table_lookup(s->pending, key);
    USBPacket *p;

    if (command == USBIP_RET_UNLINK && (seq & USBIP_UNLINK_BIT)) {
        if (t && (t->packet || t->stream)) {
            return false;
        }
        if (status) {
            g_hash_table_remove(s->pending, key);
        }
        return true;
    }
    if (command != USBIP_RET_SUBMIT || (seq & USBIP_UNLINK_BIT) ||
        !t || actual > t->length || (t->reset && status)) {
        return false;
    }
    if (packets == UINT32_MAX) {
        packets = 0;
    }
    if (packets > 1 || (t->packet && packets) || (t->stream && !packets)) {
        return false;
    }
    length = USBIP_HEADER + (t->in ? actual : 0);
    if (s->received < length + packets * USBIP_ISO_DESC) {
        s->needed = length + packets * USBIP_ISO_DESC;
        return true;
    }
    if (t->stream) {
        USBIPStream *stream = t->stream;
        const uint8_t *desc = h + length;

        if (!stream->pending || ldl_be_p(desc) ||
            ldl_be_p(desc + 4) != t->length || ldl_be_p(desc + 8) != actual) {
            return false;
        }
        stream->pending--;
        if (status || ldl_be_p(desc + 12)) {
            stream->error = true;
        } else if (t->in) {
            g_queue_push_tail(&stream->ready,
                              g_bytes_new(h + USBIP_HEADER, actual));
        }
    }
    p = t->packet;
    if (p) {
        p->status = !status ? USB_RET_SUCCESS :
                    status == -32 ? USB_RET_STALL : USB_RET_IOERROR;
        p->actual_length = t->offset;
        if (t->in && !status && actual) {
            if (p->ep->nr) {
                usb_packet_copy(p, (void *)(h + USBIP_HEADER), actual);
            } else {
                memcpy(s->dev.data_buf, h + USBIP_HEADER, actual);
                p->actual_length = actual;
            }
        } else if (!status) {
            p->actual_length += actual;
        }
        if (!status && !p->ep->nr) {
            usbip_control_done(s, t->setup, h + USBIP_HEADER, actual);
        }
    }
    g_hash_table_remove(s->pending, key);
    if (p) {
        if (p->ep->nr) {
            usbip_complete_data(p, actual);
        } else {
            usb_generic_async_ctrl_complete(&s->dev, p);
        }
    }
    return true;
}

static int usbip_can_read(void *opaque)
{
    USBIPState *s = opaque;

    return s->needed - s->received;
}

static uint8_t *usbip_read_buffer(void *opaque, int len)
{
    USBIPState *s = opaque;

    if (len <= 0 || len > usbip_can_read(s)) {
        return NULL;
    }
    if (s->input->len < s->needed) {
        g_byte_array_set_size(s->input, s->needed);
    }
    return s->input->data + s->received;
}

static void usbip_read(void *opaque, const uint8_t *buf, int len)
{
    USBIPState *s = opaque;
    uint8_t *dst = usbip_read_buffer(s, len);
    bool valid;

    if (!dst) {
        qemu_chr_fe_disconnect(&s->chr);
        return;
    }
    if (buf != dst) {
        memcpy(dst, buf, len);
    }
    s->received += len;
    if (s->received != s->needed) {
        return;
    }
    valid = s->dev.attached ? usbip_reply(s, s->input->data) :
                              usbip_import(s, s->input->data);
    if (!valid) {
        qemu_chr_fe_disconnect(&s->chr);
    } else if (s->needed && s->received == s->needed) {
        s->received = 0;
        s->needed = USBIP_HEADER;
    }
}

static void usbip_close(USBIPState *s)
{
    s->needed = 0;
    s->failed = false;
    s->sent = 0;
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    qemu_bh_cancel(s->flush);
    if (s->dev.attached) {
        usb_device_detach(&s->dev);
    }
    g_clear_pointer(&s->storage, usb_host_storage_close);
    usbip_stop_iso(s, -1);
    g_clear_pointer(&s->config, g_bytes_unref);
    g_hash_table_remove_all(s->pending);
    s->received = 0;
    g_byte_array_set_size(s->output, 0);
}

static void usbip_event(void *opaque, QEMUChrEvent event)
{
    USBIPState *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        uint8_t *h;

        usbip_close(s);
        s->needed = 8;
        h = usbip_enqueue(s, 40);
        stw_be_p(h, USBIP_VERSION);
        stw_be_p(h + 2, OP_REQ_IMPORT);
        memcpy(h + 8, s->busid, strlen(s->busid));
        if (!strcmp(s->busid, "asb")) {
            memcpy(h + 36, "USB1", 4);
        }
    } else if (event == CHR_EVENT_CLOSED) {
        usbip_close(s);
    }
}

static void usbip_realize(USBDevice *dev, Error **errp)
{
    USBIPState *s = USB_IP(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "usb-ip requires a chardev");
        return;
    }
    if (!s->busid || !*s->busid || strlen(s->busid) >= 32) {
        error_setg(errp, "usb-ip requires a busid of 1 to 31 bytes");
        return;
    }
    dev->auto_attach = 0;
    dev->flags |= (1 << USB_DEV_FLAG_IS_HOST) |
                  (1 << USB_DEV_FLAG_RESET_ON_XHCI_RESET);
    s->input = g_byte_array_new();
    s->output = g_byte_array_new();
    s->pending = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                       NULL, g_free);
    s->flush = qemu_bh_new_guarded(usbip_flush, s,
                                   &DEVICE(dev)->mem_reentrancy_guard);
    qemu_chr_fe_set_handlers(&s->chr, usbip_can_read, usbip_read,
                             usbip_event, NULL, s, NULL, true);
    s->chr.chr_read_buffer = usbip_read_buffer;
}

static void usbip_unrealize(USBDevice *dev)
{
    USBIPState *s = USB_IP(dev);

    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, NULL,
                             NULL, false);
    usbip_close(s);
    qemu_bh_delete(s->flush);
    g_hash_table_destroy(s->pending);
    g_byte_array_unref(s->input);
    g_byte_array_unref(s->output);
}

static const Property usbip_properties[] = {
    DEFINE_PROP_CHR("chardev", USBIPState, chr),
    DEFINE_PROP_STRING("busid", USBIPState, busid),
};

static const VMStateDescription vmstate_usbip = {
    .name = TYPE_USB_IP,
    .unmigratable = true,
};

static void usbip_class_init(ObjectClass *klass, const void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    uc->realize = usbip_realize;
    uc->unrealize = usbip_unrealize;
    uc->product_desc = "USB/IP device";
    uc->cancel_packet = usbip_cancel;
    uc->handle_reset = usbip_reset;
    uc->handle_control = usbip_control;
    uc->handle_data = usbip_data;
    dc->vmsd = &vmstate_usbip;
    device_class_set_props(dc, usbip_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo usbip_type_info = {
    .name = TYPE_USB_IP,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBIPState),
    .class_init = usbip_class_init,
};

static void usbip_register_types(void)
{
    type_register_static(&usbip_type_info);
}

type_init(usbip_register_types)
