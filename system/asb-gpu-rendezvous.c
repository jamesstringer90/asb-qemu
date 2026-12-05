#include "qemu/osdep.h"
#include "hw/hyperv/asb-mach-rendezvous.h"
#include "qemu/error-report.h"
#include "system/system.h"

static mach_port_t rendezvous_endpoint = MACH_PORT_NULL;
static mach_port_t receive_port = MACH_PORT_NULL;
static void (*control_start)(void *);
static void *control_opaque;

void asb_gpu_rendezvous_set_control_start(void (*start)(void *), void *opaque)
{
    control_start = start;
    control_opaque = opaque;
}

void asb_gpu_rendezvous_close_receive(void)
{
    mach_port_t port = qatomic_xchg(&receive_port, MACH_PORT_NULL);
    if (MACH_PORT_VALID(port)) {
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    }
}

static void asb_gpu_rendezvous_close(void)
{
    asb_gpu_rendezvous_close_receive();
    if (MACH_PORT_VALID(rendezvous_endpoint)) {
        mach_port_deallocate(mach_task_self(), rendezvous_endpoint);
        rendezvous_endpoint = MACH_PORT_NULL;
    }
}

void asb_gpu_rendezvous_prepare(void)
{
    const char *value = g_getenv(ASB_GPU_RENDEZVOUS_SLOT_ENV);
    if (!value) {
        return;
    }
    if (value[0] < '0' || value[0] > '2' || value[1]) {
        g_unsetenv(ASB_GPU_RENDEZVOUS_SLOT_ENV);
        warn_report("GPU-PV Mach rendezvous has an invalid inherited slot");
        return;
    }
    unsigned slot = value[0] - '0';
    g_unsetenv(ASB_GPU_RENDEZVOUS_SLOT_ENV);

    mach_port_array_t ports = NULL;
    mach_msg_type_number_t count = 0;
    const mach_port_t task = mach_task_self();
    kern_return_t rc = mach_ports_lookup(task, &ports, &count);
    if (rc != KERN_SUCCESS) {
        warn_report("GPU-PV Mach rendezvous lookup failed: 0x%x", rc);
        return;
    }

    mach_port_t inherited = MACH_PORT_NULL;
    if (slot < count && MACH_PORT_VALID(ports[slot])) {
        inherited = ports[slot];
        ports[slot] = MACH_PORT_NULL;
        rc = mach_ports_register(task, ports, count);
    } else {
        rc = KERN_INVALID_NAME;
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        if (MACH_PORT_VALID(ports[i])) {
            mach_port_deallocate(task, ports[i]);
        }
    }
    if (ports) {
        vm_deallocate(task, (vm_address_t)ports, count * sizeof(*ports));
    }
    if (rc != KERN_SUCCESS) {
        if (MACH_PORT_VALID(inherited)) {
            mach_port_deallocate(task, inherited);
            error_report("GPU-PV Mach rendezvous cannot detach its inherited slot: 0x%x", rc);
            exit(EXIT_FAILURE);
        }
        warn_report("GPU-PV Mach rendezvous inherited slot is not available: 0x%x", rc);
        return;
    }
    rendezvous_endpoint = inherited;
    atexit(asb_gpu_rendezvous_close);
}

void asb_gpu_rendezvous_publish(void)
{
    if (control_start) {
        void (*start)(void *) = control_start;
        void *opaque = control_opaque;
        asb_gpu_rendezvous_set_control_start(NULL, NULL);
        start(opaque);
    }
    if (!MACH_PORT_VALID(rendezvous_endpoint)) {
        return;
    }
    const mach_port_t task = mach_task_self();
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t rc = KERN_NO_ACCESS;
    if (geteuid() != 0 && getuid() == geteuid()) {
        rc = mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port);
        if (rc == KERN_SUCCESS) {
            rc = mach_port_insert_right(task, port, port,
                                        MACH_MSG_TYPE_MAKE_SEND);
        }
    }
    qatomic_store_release(&receive_port, port);
    if (rc == KERN_SUCCESS) {
        AsbGpuMachPortMessage offer = { 0 };
        offer.header.msgh_bits = MACH_MSGH_BITS_COMPLEX |
                                 MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
        offer.header.msgh_size = sizeof(offer);
        offer.header.msgh_remote_port = rendezvous_endpoint;
        offer.header.msgh_id = ASB_GPU_RENDEZVOUS_QEMU;
        offer.body.msgh_descriptor_count = 1;
        offer.port.name = port;
        offer.port.disposition = MACH_MSG_TYPE_COPY_SEND;
        offer.port.type = MACH_MSG_PORT_DESCRIPTOR;
        rc = mach_msg(&offer.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                      sizeof(offer), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        mach_port_deallocate(task, port);
    }
    if (rc != KERN_SUCCESS) {
        warn_report("GPU-PV Mach rendezvous offer failed: 0x%x", rc);
        asb_gpu_rendezvous_close();
        return;
    }
    mach_port_deallocate(task, rendezvous_endpoint);
    rendezvous_endpoint = MACH_PORT_NULL;
}

uint32_t asb_gpu_rendezvous_receive_port(void)
{
    return qatomic_load_acquire(&receive_port);
}

uint32_t asb_gpu_rendezvous_receive_external(uint64_t epoch, uint64_t client,
                                            uint64_t sequence, uint64_t bytes,
                                            const void *audit, size_t audit_bytes)
{
    struct {
        AsbGpuMachExternalHeapMessage offer;
        mach_msg_audit_trailer_t trailer;
    } message = { 0 };
    mach_msg_header_t *header = &message.offer.port.header;
    const mach_msg_port_descriptor_t *port = &message.offer.port.port;
    const mach_msg_audit_trailer_t *trailer = &message.trailer;
    const mach_msg_bits_t bits = MACH_MSGH_BITS_COMPLEX |
        MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND);
    const mach_msg_option_t options = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_INTERRUPT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    mach_port_type_t type;
    mach_msg_return_t ret;
    const mach_port_t inbox = asb_gpu_rendezvous_receive_port();

    G_STATIC_ASSERT(offsetof(typeof(message), trailer) ==
                    sizeof(AsbGpuMachExternalHeapMessage));
    if (!MACH_PORT_VALID(inbox)) {
        return MACH_PORT_NULL;
    }

    ret = mach_msg(header, options, 0, sizeof(message), inbox, 0,
                   MACH_PORT_NULL);
    if (ret != MACH_MSG_SUCCESS) {
        if ((ret & ~MACH_MSG_MASK) == MACH_RCV_BODY_ERROR) {
            mach_msg_destroy(header);
        }
        return MACH_PORT_NULL;
    }

    if (header->msgh_id != ASB_GPU_MACH_EXTERNAL_HEAP ||
        header->msgh_size != sizeof(message.offer) ||
        (header->msgh_bits & MACH_MSGH_BITS_USER) != bits ||
        header->msgh_local_port != inbox ||
        header->msgh_remote_port != MACH_PORT_NULL ||
        header->msgh_voucher_port != MACH_PORT_NULL ||
        message.offer.port.body.msgh_descriptor_count != 1 ||
        port->type != MACH_MSG_PORT_DESCRIPTOR ||
        port->disposition != MACH_MSG_TYPE_PORT_SEND ||
        !MACH_PORT_VALID(port->name) ||
        trailer->msgh_trailer_type != MACH_MSG_TRAILER_FORMAT_0 ||
        trailer->msgh_trailer_size != sizeof(*trailer) ||
        !audit || audit_bytes != sizeof(trailer->msgh_audit) ||
        memcmp(audit, &trailer->msgh_audit, audit_bytes) ||
        !epoch || !client || !sequence || !bytes ||
        message.offer.epoch != epoch || message.offer.client != client ||
        message.offer.sequence != sequence || message.offer.bytes != bytes ||
        mach_port_type(mach_task_self(), port->name, &type) != KERN_SUCCESS ||
        (type & MACH_PORT_TYPE_ALL_RIGHTS) != MACH_PORT_TYPE_SEND) {
        mach_msg_destroy(header);
        return MACH_PORT_NULL;
    }

    return port->name;
}
