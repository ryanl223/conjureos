#include "usb/xhci.h"
#include "io.h"
#include "lib.h"
#include "mm.h"
#include "time.h"
#include "usb/hid_kbd.h"

// Polled xHCI driver: no interrupts, one event ring. It handles devices on
// the root ports and behind hubs, and knows two device classes: hubs and HID
// boot keyboards. Register and structure layouts follow the xHCI 1.2
// specification; hub requests follow USB 2.0 chapter 11 and USB 3.2 chapter 10.

// Capability registers
#define CAP_HCSPARAMS1 0x04
#define CAP_HCSPARAMS2 0x08
#define CAP_HCCPARAMS1 0x10
#define CAP_DBOFF      0x14
#define CAP_RTSOFF     0x18

// Operational registers
#define OP_USBCMD   0x00
#define OP_USBSTS   0x04
#define OP_PAGESIZE 0x08
#define OP_CRCR     0x18
#define OP_DCBAAP   0x30
#define OP_CONFIG   0x38
#define OP_PORTSC(port) (0x400 + 0x10 * ((port) - 1))

// Runtime registers, interrupter 0
#define RT_ERSTSZ 0x28
#define RT_ERSTBA 0x30
#define RT_ERDP   0x38

#define CMD_RUN    (1u << 0)
#define CMD_RESET  (1u << 1)
#define STS_HALTED (1u << 0)
#define STS_CNR    (1u << 11)

#define PORT_CCS     (1u << 0)   // device connected
#define PORT_PED     (1u << 1)   // enabled; writing 1 disables the port
#define PORT_PR      (1u << 4)   // reset
#define PORT_PP      (1u << 9)   // power
#define PORT_CSC     (1u << 17)  // connect status changed
#define PORT_PRC     (1u << 21)  // reset finished
#define PORT_CHANGES 0x00fe0000u // all change bits; each clears when written 1
#define PORT_KEEP    0x0e00c3e0u // the plain read/write bits, to write back as they are

enum { SPEED_FULL = 1, SPEED_LOW = 2, SPEED_HIGH = 3, SPEED_SUPER = 4 };

enum {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_EP = 12,
    TRB_EVALUATE_CONTEXT = 13, TRB_RESET_EP = 14, TRB_SET_TR_DEQUEUE = 16, TRB_NOOP_COMMAND = 23,
    TRB_EV_TRANSFER = 32, TRB_EV_COMMAND = 33, TRB_EV_PORT = 34,
};
#define TRB_TYPE(t)      ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c)  (((c) >> 10) & 0x3f)
#define TRB_TOGGLE_CYCLE (1u << 1)
#define TRB_ISP          (1u << 2)   // event on short packet
#define TRB_IOC          (1u << 5)   // event on completion
#define TRB_IDT          (1u << 6)   // data is in the TRB itself
#define TRB_DIR_IN       (1u << 16)

enum { CC_SUCCESS = 1, CC_STALL = 6, CC_SHORT_PACKET = 13 };

enum { EP_CONTROL = 4, EP_INTERRUPT_IN = 7 };

enum {
    REQ_GET_STATUS = 0, REQ_CLEAR_FEATURE = 1, REQ_SET_FEATURE = 3, REQ_GET_DESCRIPTOR = 6,
    REQ_SET_CONFIGURATION = 9, REQ_HID_SET_IDLE = 0x0a, REQ_HID_SET_PROTOCOL = 0x0b, REQ_HUB_SET_DEPTH = 12,
};

// Hub port features, and bits of the port status and change words.
enum { HUB_PORT_RESET = 4, HUB_PORT_POWER = 8 };
#define HUB_STATUS_CONNECTED  (1u << 0)
#define HUB_STATUS_ENABLED    (1u << 1)
#define HUB_STATUS_LOW_SPEED  (1u << 9)   // USB 2 hubs only
#define HUB_STATUS_HIGH_SPEED (1u << 10)  // USB 2 hubs only
#define HUB_CHANGE_CONNECTION (1u << 0)
#define HUB_CHANGE_RESET      (1u << 4)

#define HUB_MAX_PORTS 15  // as many as a route string can name
#define HUB_MAX_DEPTH 5   // hubs in a row below a root port

typedef struct {
    uint64_t param;
    uint32_t status, control;
} trb_t;

#define RING_TRBS (PAGE_SIZE / sizeof(trb_t))

// A ring the driver produces on: the command ring or an endpoint's transfer
// ring. One page, whose last TRB links back to the first.
typedef struct {
    trb_t *trbs;
    uint64_t phys;
    uint32_t enqueue, cycle;
} ring_t;

struct xhci;

typedef enum { DRV_NONE, DRV_KEYBOARD, DRV_HUB } driver_t;

typedef struct usb_dev {
    bool used;
    struct xhci *hc;
    struct usb_dev *parent;    // the hub it is plugged into; NULL on a root port
    uint8_t slot, speed;
    uint8_t port;              // port number on the parent hub, or the root port
    uint8_t root_port, depth;  // depth: how many hubs sit between it and the root port
    uint32_t route;            // the hub port numbers on the way down, 4 bits each
    uint8_t tt_slot, tt_port;  // for low/full speed behind a high-speed hub: that hub and port
    uint16_t ep0_mps;
    ring_t ep0;
    uint64_t in_ctx_phys, out_ctx_phys, buf_phys;
    uint8_t *in_ctx, *out_ctx;
    uint8_t *buf;  // one page for control transfer data
    driver_t driver;

    // The interrupt IN endpoint both drivers listen on.
    bool intr_halted;
    uint8_t intr_dci, intr_len, intr_errors;
    uint64_t intr_retry_at;
    ring_t intr_ring;
    uint64_t intr_buf_phys;
    uint8_t *intr_buf;

    uint8_t kbd_state[8];

    bool hub_changed;     // some port needs looking at
    uint8_t hub_ports, hub_ttt;
    uint16_t hub_failed;  // ports whose device could not be set up; left alone until replugged
    struct usb_dev *child[HUB_MAX_PORTS + 1];
} usb_dev_t;

typedef struct xhci {
    uint8_t *cap, *op, *rt;
    volatile uint32_t *doorbell;
    uint32_t max_slots, max_ports, ctx_size;
    bool dma64;
    uint64_t *dcbaa;
    ring_t cmd;
    volatile trb_t *events;
    uint64_t events_phys;
    uint32_t ev_dequeue, ev_cycle;
    bool port_changed;
    uint8_t port_usb[256];  // USB major version of each port, from the protocol capabilities
    bool port_failed[256];  // root ports whose device could not be set up
    usb_dev_t *slot_dev[256];
    usb_dev_t *port_dev[256];
} xhci_t;

static xhci_t controllers[4];
static unsigned ncontrollers;
static usb_dev_t devices[32];

static void dispatch(xhci_t *hc, const trb_t *ev);

// ---- registers ----

static uint32_t rd32(uint8_t *base, uint32_t off) { return *(volatile uint32_t *)(base + off); }
static void wr32(uint8_t *base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }
static void wr64(uint8_t *base, uint32_t off, uint64_t v) {
    wr32(base, off, (uint32_t)v);
    wr32(base, off + 4, v >> 32);
}

static bool wait_bits(uint8_t *base, uint32_t off, uint32_t mask, uint32_t want, uint32_t timeout_ms) {
    uint64_t end = time_us() + (uint64_t)timeout_ms * 1000;
    while ((rd32(base, off) & mask) != want) {
        if (time_us() > end) return false;
        cpu_pause();
    }
    return true;
}

// Memory the controller reads and writes itself. A controller without 64-bit
// addressing can only reach the low 4 GiB.
static uint64_t dma_page(xhci_t *hc) {
    uint64_t phys = pmm_alloc();
    if (!hc->dma64 && (phys >> 32)) panic("xhci: controller needs memory below 4 GiB");
    return phys;
}

// ---- rings ----

static void ring_reset(ring_t *r) {
    memset(r->trbs, 0, PAGE_SIZE);
    r->enqueue = 0;
    r->cycle = 1;
    r->trbs[RING_TRBS - 1] = (trb_t){r->phys, 0, TRB_TYPE(TRB_LINK) | TRB_TOGGLE_CYCLE};
}

static void ring_init(xhci_t *hc, ring_t *r) {
    r->phys = dma_page(hc);
    r->trbs = phys_to_virt(r->phys);
    ring_reset(r);
}

// Adds a TRB and returns its physical address, which is how events refer to it.
static uint64_t ring_push(ring_t *r, uint64_t param, uint32_t status, uint32_t control) {
    r->trbs[r->enqueue] = (trb_t){param, status, control | r->cycle};
    uint64_t addr = r->phys + r->enqueue * sizeof(trb_t);
    if (++r->enqueue == RING_TRBS - 1) {
        // Hand the link TRB over as well and start the next lap.
        r->trbs[RING_TRBS - 1].control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE_CYCLE | r->cycle;
        r->cycle ^= 1;
        r->enqueue = 0;
    }
    return addr;
}

static void ring_doorbell(xhci_t *hc, uint8_t slot, uint8_t target) {
    __asm__ volatile("" : : : "memory");  // the TRBs must be in memory before the controller looks
    hc->doorbell[slot] = target;
}

static bool next_event(xhci_t *hc, trb_t *out) {
    volatile trb_t *e = &hc->events[hc->ev_dequeue];
    if ((e->control & 1) != hc->ev_cycle) return false;
    out->param = e->param;
    out->status = e->status;
    out->control = e->control;
    if (++hc->ev_dequeue == RING_TRBS) {
        hc->ev_dequeue = 0;
        hc->ev_cycle ^= 1;
    }
    // Tell the controller how far we have read; bit 3 clears its busy flag.
    wr64(hc->rt, RT_ERDP, (hc->events_phys + hc->ev_dequeue * sizeof(trb_t)) | (1u << 3));
    return true;
}

// Waits for one particular event: the completion of the command at cmd_addr,
// or (when cmd_addr is 0) a transfer event from the given endpoint. Any other
// event that turns up meanwhile is handled as usual.
static bool wait_event(xhci_t *hc, uint64_t cmd_addr, uint8_t slot, uint8_t dci, uint32_t timeout_ms, trb_t *out) {
    uint64_t end = time_us() + (uint64_t)timeout_ms * 1000;
    for (;;) {
        while (next_event(hc, out)) {
            unsigned type = TRB_GET_TYPE(out->control);
            if (cmd_addr ? (type == TRB_EV_COMMAND && out->param == cmd_addr)
                         : (type == TRB_EV_TRANSFER && (out->control >> 24) == slot &&
                            ((out->control >> 16) & 0x1f) == dci))
                return true;
            dispatch(hc, out);
        }
        if (time_us() > end) return false;
        cpu_pause();
    }
}

// Runs a command. Returns 0, or the negated completion code, or -1 on timeout.
static int command(xhci_t *hc, uint64_t param, uint32_t control, trb_t *result) {
    uint64_t addr = ring_push(&hc->cmd, param, 0, control);
    ring_doorbell(hc, 0, 0);
    trb_t ev;
    if (!wait_event(hc, addr, 0, 0, 2000, &ev)) {
        kprintf("xhci: command %u timed out\n", TRB_GET_TYPE(control));
        return -1;
    }
    if (result) *result = ev;
    unsigned cc = ev.status >> 24;
    return cc == CC_SUCCESS ? 0 : -(int)cc;
}

// ---- devices ----

// Where a device is plugged in: "5" on root port 5, "5.2.1" further down.
// Returns a static buffer.
static const char *path(const usb_dev_t *d) {
    static char buf[24];
    char *p = buf;
    if (d->root_port >= 100) *p++ = '0' + d->root_port / 100;
    if (d->root_port >= 10) *p++ = '0' + d->root_port / 10 % 10;
    *p++ = '0' + d->root_port % 10;
    for (unsigned tier = 0; tier < d->depth; tier++) {
        unsigned n = (d->route >> (4 * tier)) & 0xf;
        *p++ = '.';
        if (n >= 10) *p++ = '1';
        *p++ = '0' + n % 10;
    }
    *p = '\0';
    return buf;
}

// Contexts are 32 or 64 bytes each depending on the controller. In an input
// context, index 0 is the control context, 1 the slot, and 1 + DCI an endpoint.
static uint32_t *in_ctx(usb_dev_t *d, unsigned index) {
    return (uint32_t *)(d->in_ctx + index * d->hc->ctx_size);
}

static void fill_ep0_ctx(usb_dev_t *d) {
    uint32_t *ep0 = in_ctx(d, 2);
    ep0[1] = (3u << 1) | (EP_CONTROL << 3) | ((uint32_t)d->ep0_mps << 16);
    ep0[2] = (uint32_t)d->ep0.phys | 1;
    ep0[3] = d->ep0.phys >> 32;
    ep0[4] = 8;
}

// Gets a halted endpoint going again with an empty ring.
static void ep_recover(usb_dev_t *d, uint8_t dci, ring_t *r) {
    uint32_t target = ((uint32_t)dci << 16) | ((uint32_t)d->slot << 24);
    command(d->hc, 0, TRB_TYPE(TRB_RESET_EP) | target, NULL);
    ring_reset(r);
    command(d->hc, r->phys | 1, TRB_TYPE(TRB_SET_TR_DEQUEUE) | target, NULL);
}

// A control transfer on endpoint 0. Data goes out from, or comes back in,
// d->buf. Returns 0 or a negative error.
static int control(usb_dev_t *d, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len) {
    bool in = type & 0x80;
    uint64_t setup = type | ((uint64_t)request << 8) | ((uint64_t)value << 16) |
                     ((uint64_t)index << 32) | ((uint64_t)len << 48);
    uint32_t transfer_type = len ? (in ? 3 : 2) : 0;
    ring_push(&d->ep0, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (transfer_type << 16));
    if (len) ring_push(&d->ep0, d->buf_phys, len, TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0));
    // The status stage runs in the opposite direction to the data.
    uint64_t status = ring_push(&d->ep0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | ((len && in) ? 0 : TRB_DIR_IN));
    ring_doorbell(d->hc, d->slot, 1);

    bool short_packet = false;
    for (;;) {
        trb_t ev;
        if (!wait_event(d->hc, 0, d->slot, 1, short_packet ? 50 : 2000, &ev)) {
            // Some controllers report a short data stage and nothing after it.
            if (short_packet) return 0;
            kprintf("usb: port %s: control request 0x%02x timed out\n", path(d), request);
            return -1;
        }
        unsigned cc = ev.status >> 24;
        if (cc == CC_SHORT_PACKET) { short_packet = true; continue; }
        if (cc == CC_SUCCESS) {
            if (ev.param == status) return 0;
            continue;
        }
        if (cc == CC_STALL) ep_recover(d, 1, &d->ep0);
        return -(int)cc;
    }
}

static usb_dev_t *dev_alloc(void) {
    for (unsigned i = 0; i < sizeof devices / sizeof devices[0]; i++)
        if (!devices[i].used) {
            devices[i].used = true;
            return &devices[i];
        }
    return NULL;
}

// Forgets a device that is gone or unusable, and everything plugged into it.
static void dev_release(usb_dev_t *d) {
    xhci_t *hc = d->hc;
    for (unsigned port = 1; port <= HUB_MAX_PORTS; port++)
        if (d->child[port]) dev_release(d->child[port]);
    static const uint8_t none[8];
    if (d->driver == DRV_KEYBOARD) hid_kbd_report(d->kbd_state, none);  // let go of any keys still held
    command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)d->slot << 24), NULL);
    hc->dcbaa[d->slot] = 0;
    hc->slot_dev[d->slot] = NULL;
    if (d->parent) d->parent->child[d->port] = NULL;
    else if (hc->port_dev[d->port] == d) hc->port_dev[d->port] = NULL;
    uint64_t pages[] = {d->in_ctx_phys, d->out_ctx_phys, d->buf_phys, d->ep0.phys, d->intr_ring.phys, d->intr_buf_phys};
    for (unsigned i = 0; i < sizeof pages / sizeof pages[0]; i++)
        if (pages[i]) pmm_free(pages[i]);
    memset(d, 0, sizeof *d);
}

// ---- the interrupt endpoint ----

static void intr_queue(usb_dev_t *d) {
    ring_push(&d->intr_ring, d->intr_buf_phys, d->intr_len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(d->hc, d->slot, d->intr_dci);
}

// Runs while events are being read, where starting a command or a control
// transfer is not safe: anything that needs one is left for service().
static void intr_event(usb_dev_t *d, const trb_t *ev) {
    unsigned cc = ev->status >> 24;
    if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET) {
        d->intr_halted = true;
        d->intr_retry_at = time_us() + 100000 * (1 + d->intr_errors);
        return;
    }
    d->intr_errors = 0;
    unsigned got = d->intr_len - (ev->status & 0xffffff);
    if (d->driver == DRV_KEYBOARD) {
        if (got >= 8) hid_kbd_report(d->kbd_state, d->intr_buf);
    } else if (d->driver == DRV_HUB) {
        d->hub_changed = true;  // the report says which ports; all get looked at anyway
    }
    intr_queue(d);
}

// Sets up the device's interrupt IN endpoint and starts listening on it for
// the given driver. A hub also gets marked as one in its slot context here.
static bool intr_start(usb_dev_t *d, driver_t driver, uint8_t ep_addr, uint16_t ep_mps, uint8_t ep_interval) {
    xhci_t *hc = d->hc;

    // xHCI wants the polling interval as a power of two of 125 us microframes.
    unsigned interval;
    if (d->speed >= SPEED_HIGH) {
        interval = ep_interval ? ep_interval - 1 : 0;
        if (interval > 15) interval = 15;
    } else {
        unsigned microframes = (ep_interval ? ep_interval : 1) * 8;
        for (interval = 3; interval < 10 && (2u << interval) <= microframes; interval++) {}
    }

    d->intr_dci = (ep_addr & 0x0f) * 2 + 1;
    d->intr_len = ep_mps > 64 ? 64 : ep_mps;
    ring_init(hc, &d->intr_ring);
    d->intr_buf_phys = dma_page(hc);
    d->intr_buf = phys_to_virt(d->intr_buf_phys);

    memset(d->in_ctx, 0, PAGE_SIZE);
    in_ctx(d, 0)[1] = 1u | (1u << d->intr_dci);  // update the slot, add the endpoint
    uint32_t *slot = in_ctx(d, 1);
    memcpy(slot, d->out_ctx, hc->ctx_size);
    slot[0] = (slot[0] & ~(0x1fu << 27)) | ((uint32_t)d->intr_dci << 27);
    if (driver == DRV_HUB) {
        slot[0] |= 1u << 26;
        slot[1] = (slot[1] & 0x00ffffff) | ((uint32_t)d->hub_ports << 24);
        if (d->speed == SPEED_HIGH) slot[2] = (slot[2] & ~(3u << 16)) | ((uint32_t)d->hub_ttt << 16);
    }
    uint32_t *ep = in_ctx(d, 1 + d->intr_dci);
    ep[0] = interval << 16;
    ep[1] = (3u << 1) | (EP_INTERRUPT_IN << 3) | ((uint32_t)ep_mps << 16);
    ep[2] = (uint32_t)d->intr_ring.phys | 1;
    ep[3] = d->intr_ring.phys >> 32;
    ep[4] = ((uint32_t)ep_mps << 16) | ep_mps;
    if (command(hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), NULL) < 0) return false;

    d->driver = driver;
    intr_queue(d);
    return true;
}

// ---- drivers ----

static bool kbd_start(usb_dev_t *d, uint8_t iface, uint8_t ep_addr, uint16_t ep_mps, uint8_t ep_interval) {
    if (ep_mps < 8) return false;
    // Boot protocol gives the fixed 8-byte report; with idle rate 0 the
    // keyboard only reports changes. Not every keyboard accepts the latter.
    if (control(d, 0x21, REQ_HID_SET_PROTOCOL, 0, iface, 0) < 0) return false;
    control(d, 0x21, REQ_HID_SET_IDLE, 0, iface, 0);
    return intr_start(d, DRV_KEYBOARD, ep_addr, ep_mps, ep_interval);
}

static bool hub_start(usb_dev_t *d, uint8_t ep_addr, uint16_t ep_mps, uint8_t ep_interval) {
    bool usb3 = d->speed >= SPEED_SUPER;
    if (d->depth >= HUB_MAX_DEPTH) {
        kprintf("usb: port %s: too many hubs in a row, ignoring this one\n", path(d));
        return true;
    }
    if (usb3 && control(d, 0x20, REQ_HUB_SET_DEPTH, d->depth, 0, 0) < 0) return false;
    // Only the fixed start of the hub descriptor is needed: port count,
    // characteristics, and how long ports take to power up (in 2 ms units).
    if (control(d, 0xa0, REQ_GET_DESCRIPTOR, usb3 ? 0x2a00 : 0x2900, 0, usb3 ? 12 : 7) < 0) return false;
    d->hub_ports = d->buf[2] > HUB_MAX_PORTS ? HUB_MAX_PORTS : d->buf[2];
    d->hub_ttt = ((d->buf[3] | (d->buf[4] << 8)) >> 5) & 3;
    unsigned power_good_ms = d->buf[5] * 2;

    if (!intr_start(d, DRV_HUB, ep_addr, ep_mps, ep_interval)) return false;
    for (unsigned port = 1; port <= d->hub_ports; port++) control(d, 0x23, REQ_SET_FEATURE, HUB_PORT_POWER, port, 0);
    mdelay(power_good_ms < 100 ? 100 : power_good_ms);
    d->hub_changed = true;  // have every port looked at once
    return true;
}

// Gives the device an address, reads its descriptors and starts it if it is
// something we have a driver for.
static bool dev_setup(usb_dev_t *d) {
    xhci_t *hc = d->hc;
    static const char *const speeds[] = {"?", "full", "low", "high", "super", "super+"};

    memset(d->in_ctx, 0, PAGE_SIZE);
    in_ctx(d, 0)[1] = 0x3;  // add the slot and endpoint 0
    uint32_t *slot = in_ctx(d, 1);
    slot[0] = (1u << 27) | ((uint32_t)d->speed << 20) | d->route;
    slot[1] = (uint32_t)d->root_port << 16;
    slot[2] = d->tt_slot | ((uint32_t)d->tt_port << 8);
    fill_ep0_ctx(d);
    if (command(hc, d->in_ctx_phys, TRB_TYPE(TRB_ADDRESS_DEVICE) | ((uint32_t)d->slot << 24), NULL) < 0) return false;

    // The first 8 bytes of the device descriptor hold endpoint 0's real packet
    // size, which for full-speed devices was only a guess so far.
    if (control(d, 0x80, REQ_GET_DESCRIPTOR, 0x0100, 0, 8) < 0) return false;
    unsigned mps = d->speed >= SPEED_SUPER ? 1u << (d->buf[7] & 0xf) : d->buf[7];
    if (mps != d->ep0_mps && mps >= 8) {
        d->ep0_mps = mps;
        memset(d->in_ctx, 0, PAGE_SIZE);
        in_ctx(d, 0)[1] = 0x2;
        fill_ep0_ctx(d);
        if (command(hc, d->in_ctx_phys, TRB_TYPE(TRB_EVALUATE_CONTEXT) | ((uint32_t)d->slot << 24), NULL) < 0) return false;
    }

    if (control(d, 0x80, REQ_GET_DESCRIPTOR, 0x0100, 0, 18) < 0) return false;
    unsigned vendor = d->buf[8] | (d->buf[9] << 8), product = d->buf[10] | (d->buf[11] << 8);
    unsigned first_class = d->buf[4];

    if (control(d, 0x80, REQ_GET_DESCRIPTOR, 0x0200, 0, 9) < 0) return false;
    unsigned total = d->buf[2] | (d->buf[3] << 8);
    if (total > PAGE_SIZE) total = PAGE_SIZE;
    if (control(d, 0x80, REQ_GET_DESCRIPTOR, 0x0200, 0, total) < 0) return false;

    // Walk the configuration for the first interface we can drive, a boot
    // keyboard (HID class 3, subclass 1, protocol 1) or a hub (class 9), and
    // that interface's interrupt IN endpoint.
    uint8_t config = d->buf[5], iface = 0, ep_addr = 0, ep_interval = 0;
    uint16_t ep_mps = 0;
    driver_t candidate = DRV_NONE, driver = DRV_NONE;
    for (unsigned i = 0; i + 2 <= total && d->buf[i] >= 2 && i + d->buf[i] <= total; i += d->buf[i]) {
        const uint8_t *p = d->buf + i;
        if (p[1] == 4 && p[0] >= 9) {
            if (!first_class) first_class = p[5];
            iface = p[2];
            candidate = (p[5] == 3 && p[6] == 1 && p[7] == 1) ? DRV_KEYBOARD : p[5] == 9 ? DRV_HUB : DRV_NONE;
        } else if (p[1] == 5 && p[0] >= 7 && candidate != DRV_NONE && (p[2] & 0x80) && (p[3] & 3) == 3) {
            driver = candidate;
            ep_addr = p[2];
            ep_mps = (p[4] | (p[5] << 8)) & 0x7ff;
            ep_interval = p[6];
            break;
        }
    }

    const char *what = driver == DRV_KEYBOARD ? "keyboard" : driver == DRV_HUB ? "hub" : "no driver";
    kprintf("usb: port %s: %04x:%04x, %s speed, class %02x: %s\n", path(d), vendor, product,
            speeds[d->speed < 6 ? d->speed : 0], first_class, what);
    if (driver == DRV_NONE) return true;
    if (control(d, 0x00, REQ_SET_CONFIGURATION, config, 0, 0) < 0) return false;
    return driver == DRV_KEYBOARD ? kbd_start(d, iface, ep_addr, ep_mps, ep_interval)
                                  : hub_start(d, ep_addr, ep_mps, ep_interval);
}

// Takes on a device that has just been reset and enabled on a root port
// (parent NULL) or on a hub's port. False if it could not be set up.
static bool dev_attach(xhci_t *hc, usb_dev_t *parent, unsigned port, unsigned speed) {
    trb_t ev;
    if (command(hc, 0, TRB_TYPE(TRB_ENABLE_SLOT), &ev) < 0) return false;
    usb_dev_t *d = dev_alloc();
    if (!d) {
        kprintf("usb: too many devices\n");
        command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (ev.control & 0xff000000), NULL);
        return false;
    }
    d->hc = hc;
    d->slot = ev.control >> 24;
    d->port = port;
    d->speed = speed;
    d->parent = parent;
    if (parent) {
        d->root_port = parent->root_port;
        d->depth = parent->depth + 1;
        d->route = parent->route | ((uint32_t)port << (4 * parent->depth));
        // A low or full speed device below a high-speed hub talks through that
        // hub's transaction translator, and so does everything below it.
        if (speed < SPEED_HIGH) {
            d->tt_slot = parent->speed == SPEED_HIGH ? parent->slot : parent->tt_slot;
            d->tt_port = parent->speed == SPEED_HIGH ? port : parent->tt_port;
        }
        parent->child[port] = d;
    } else {
        d->root_port = port;
        hc->port_dev[port] = d;
    }
    d->ep0_mps = speed >= SPEED_SUPER ? 512 : speed == SPEED_HIGH ? 64 : 8;
    d->in_ctx_phys = dma_page(hc);
    d->out_ctx_phys = dma_page(hc);
    d->buf_phys = dma_page(hc);
    d->in_ctx = phys_to_virt(d->in_ctx_phys);
    d->out_ctx = phys_to_virt(d->out_ctx_phys);
    d->buf = phys_to_virt(d->buf_phys);
    ring_init(hc, &d->ep0);
    hc->dcbaa[d->slot] = d->out_ctx_phys;
    hc->slot_dev[d->slot] = d;

    if (!dev_setup(d)) {
        kprintf("usb: port %s: could not set the device up\n", path(d));
        dev_release(d);
        return false;
    }
    return true;
}

// ---- hub ports ----

static bool hub_port_status(usb_dev_t *hub, unsigned port, uint16_t *status, uint16_t *change) {
    if (control(hub, 0xa3, REQ_GET_STATUS, 0, port, 4) < 0) return false;
    *status = hub->buf[0] | (hub->buf[1] << 8);
    *change = hub->buf[2] | (hub->buf[3] << 8);
    return true;
}

static void hub_clear_changes(usb_dev_t *hub, unsigned port, uint16_t change) {
    // The feature that clears each bit of the change word; the last three
    // exist on USB 3 hubs only.
    static const uint8_t feature[8] = {16, 17, 18, 19, 20, 29, 25, 26};
    for (unsigned bit = 0; bit < 8; bit++)
        if (change & (1u << bit)) control(hub, 0x23, REQ_CLEAR_FEATURE, feature[bit], port, 0);
}

static bool hub_port_connect(usb_dev_t *hub, unsigned port) {
    uint16_t status, change;
    bool usb3 = hub->speed >= SPEED_SUPER;
    mdelay(100);  // let the connection settle
    if (!hub_port_status(hub, port, &status, &change)) return false;
    if (!(status & HUB_STATUS_CONNECTED)) return true;

    // As on the root ports: USB 3 links come up by themselves, USB 2 needs a reset.
    if (!(usb3 && (status & HUB_STATUS_ENABLED))) {
        if (control(hub, 0x23, REQ_SET_FEATURE, HUB_PORT_RESET, port, 0) < 0) return false;
        uint64_t end = time_us() + 500000;
        do {
            mdelay(10);
            if (!hub_port_status(hub, port, &status, &change)) return false;
        } while (!(change & HUB_CHANGE_RESET) && time_us() < end);
        hub_clear_changes(hub, port, change);
        mdelay(20);  // the device gets some time to recover from the reset
        if (!hub_port_status(hub, port, &status, &change)) return false;
    }
    if (!(status & HUB_STATUS_ENABLED)) {
        kprintf("usb: port %s.%u: no response to reset\n", path(hub), port);
        return false;
    }
    unsigned speed = usb3 ? SPEED_SUPER
                   : (status & HUB_STATUS_LOW_SPEED) ? SPEED_LOW
                   : (status & HUB_STATUS_HIGH_SPEED) ? SPEED_HIGH : SPEED_FULL;
    return dev_attach(hub->hc, hub, port, speed);
}

static void hub_scan(usb_dev_t *hub) {
    hub->hub_changed = false;
    for (unsigned port = 1; port <= hub->hub_ports; port++) {
        uint16_t status, change;
        if (!hub_port_status(hub, port, &status, &change)) return;  // the hub itself is in trouble
        hub_clear_changes(hub, port, change);
        bool connected = status & HUB_STATUS_CONNECTED;
        bool replugged = change & HUB_CHANGE_CONNECTION;
        if (!connected || replugged) hub->hub_failed &= ~(1u << port);
        usb_dev_t *d = hub->child[port];
        if (d && (!connected || replugged)) {
            kprintf("usb: port %s: device removed\n", path(d));
            dev_release(d);
            d = NULL;
        }
        if (connected && !d && !(hub->hub_failed & (1u << port)) && !hub_port_connect(hub, port))
            hub->hub_failed |= 1u << port;
    }
}

// ---- root ports ----

static bool port_reset(xhci_t *hc, unsigned port) {
    uint32_t reg = OP_PORTSC(port);
    // A USB 3 port trains its link and enables itself; USB 2 needs a reset.
    if (hc->port_usb[port] >= 3 && wait_bits(hc->op, reg, PORT_PED, PORT_PED, 200)) return true;
    wr32(hc->op, reg, (rd32(hc->op, reg) & PORT_KEEP) | PORT_PR);
    if (!wait_bits(hc->op, reg, PORT_PRC, PORT_PRC, 500)) return false;
    uint32_t sc = rd32(hc->op, reg);
    wr32(hc->op, reg, (sc & PORT_KEEP) | (sc & PORT_CHANGES));
    mdelay(20);  // the device gets some time to recover from the reset
    return rd32(hc->op, reg) & PORT_PED;
}

static bool port_connect(xhci_t *hc, unsigned port) {
    mdelay(100);  // let the connection settle
    if (!(rd32(hc->op, OP_PORTSC(port)) & PORT_CCS)) return true;
    if (!port_reset(hc, port)) {
        kprintf("usb: port %u: no response to reset\n", port);
        return false;
    }
    return dev_attach(hc, NULL, port, (rd32(hc->op, OP_PORTSC(port)) >> 10) & 0xf);
}

static void scan_ports(xhci_t *hc) {
    hc->port_changed = false;
    for (unsigned port = 1; port <= hc->max_ports; port++) {
        uint32_t reg = OP_PORTSC(port);
        uint32_t sc = rd32(hc->op, reg);
        if (sc & PORT_CHANGES) wr32(hc->op, reg, (sc & PORT_KEEP) | (sc & PORT_CHANGES));
        bool connected = sc & PORT_CCS;
        bool replugged = sc & PORT_CSC;  // also set when a device was swapped between two scans
        if (!connected || replugged) hc->port_failed[port] = false;
        usb_dev_t *d = hc->port_dev[port];
        if (d && (!connected || replugged)) {
            kprintf("usb: port %s: device removed\n", path(d));
            dev_release(d);
            d = NULL;
        }
        if (connected && !d && !hc->port_failed[port] && !port_connect(hc, port)) hc->port_failed[port] = true;
    }
}

// ---- controller ----

static void dispatch(xhci_t *hc, const trb_t *ev) {
    switch (TRB_GET_TYPE(ev->control)) {
    case TRB_EV_PORT:
        hc->port_changed = true;
        break;
    case TRB_EV_TRANSFER: {
        usb_dev_t *d = hc->slot_dev[ev->control >> 24];
        if (d && d->driver != DRV_NONE && ((ev->control >> 16) & 0x1f) == d->intr_dci) intr_event(d, ev);
        break;
    }
    }
}

// Reads pending events, then does the work they called for that needs
// commands or control transfers: ports that changed, endpoints that failed.
static void service(xhci_t *hc) {
    trb_t ev;
    for (int budget = 64; budget && next_event(hc, &ev); budget--) dispatch(hc, &ev);

    // Setting up one hub can turn up more hubs, so go round a few times.
    for (int pass = 0; pass < 8; pass++) {
        bool worked = false;
        if (hc->port_changed) {
            scan_ports(hc);
            worked = true;
        }
        for (unsigned i = 0; i < sizeof devices / sizeof devices[0]; i++) {
            usb_dev_t *d = &devices[i];
            if (d->used && d->hc == hc && d->driver == DRV_HUB && d->hub_changed) {
                hub_scan(d);
                worked = true;
            }
        }
        if (!worked) break;
    }

    // A failed endpoint is retried a few times, further and further apart. If
    // the device was pulled, its port reports that before the retries run out.
    for (unsigned i = 0; i < sizeof devices / sizeof devices[0]; i++) {
        usb_dev_t *d = &devices[i];
        if (!d->used || d->hc != hc || !d->intr_halted || time_us() < d->intr_retry_at) continue;
        d->intr_halted = false;
        if (++d->intr_errors > 5) {
            kprintf("usb: port %s: device stopped responding\n", path(d));
            continue;
        }
        ep_recover(d, d->intr_dci, &d->intr_ring);
        intr_queue(d);
    }
}

// Walks the extended capabilities: takes the controller away from the
// firmware and notes which ports are USB 2 and which USB 3.
static void read_ext_caps(xhci_t *hc) {
    uint32_t off = (rd32(hc->cap, CAP_HCCPARAMS1) >> 16) << 2;
    while (off) {
        uint32_t v = rd32(hc->cap, off);
        if ((v & 0xff) == 1) {  // USB legacy support
            if (v & (1u << 16)) {
                wr32(hc->cap, off, v | (1u << 24));  // ask for ownership
                bool released = wait_bits(hc->cap, off, 1u << 16, 0, 1000);
                kprintf("xhci: firmware %s the controller\n", released ? "handed over" : "did not release");
            }
            // Stop the firmware's SMI handlers from reacting to what we do.
            uint32_t ctl = rd32(hc->cap, off + 4);
            wr32(hc->cap, off + 4, (ctl & ((0x7u << 1) | (0xffu << 5) | (0x7u << 17))) | (0x7u << 29));
        } else if ((v & 0xff) == 2) {  // supported protocol
            uint32_t ports = rd32(hc->cap, off + 8);
            unsigned first = ports & 0xff, count = (ports >> 8) & 0xff;
            for (unsigned p = first; p < first + count && p < 256; p++) hc->port_usb[p] = v >> 24;
            if (count) kprintf("xhci: ports %u-%u are USB %u\n", first, first + count - 1, v >> 24);
        }
        uint32_t next = (v >> 8) & 0xff;
        off = next ? off + (next << 2) : 0;
    }
}

bool xhci_init(const pci_dev_t *pd) {
    if (ncontrollers == sizeof controllers / sizeof controllers[0]) return false;
    xhci_t *hc = &controllers[ncontrollers];
    memset(hc, 0, sizeof *hc);

    uint64_t size = 0;
    uint64_t bar = pci_bar(pd, 0, &size);
    if (!bar) {
        kprintf("xhci: %02x:%02x.%u has no memory assigned\n", pd->bus, pd->dev, pd->fn);
        return false;
    }
    // Memory decoding and DMA on, legacy interrupt line off (we poll).
    pci_write16(pd, 0x04, (pci_read16(pd, 0x04) | 0x0006 | 0x0400));

    hc->cap = map_mmio(bar, size);
    uint32_t hcs1 = rd32(hc->cap, CAP_HCSPARAMS1);
    uint32_t hcs2 = rd32(hc->cap, CAP_HCSPARAMS2);
    uint32_t hcc1 = rd32(hc->cap, CAP_HCCPARAMS1);
    hc->op = hc->cap + (rd32(hc->cap, 0) & 0xff);
    hc->rt = hc->cap + (rd32(hc->cap, CAP_RTSOFF) & ~0x1fu);
    hc->doorbell = (volatile uint32_t *)(hc->cap + (rd32(hc->cap, CAP_DBOFF) & ~0x3u));
    hc->max_slots = hcs1 & 0xff;
    hc->max_ports = hcs1 >> 24;
    hc->dma64 = hcc1 & 1;
    hc->ctx_size = (hcc1 & 4) ? 64 : 32;
    kprintf("xhci: %02x:%02x.%u at 0x%lx, version %x.%02x, %u ports, %u slots\n", pd->bus, pd->dev, pd->fn,
            bar, rd32(hc->cap, 0) >> 24, (rd32(hc->cap, 0) >> 16) & 0xff, hc->max_ports, hc->max_slots);

    read_ext_caps(hc);

    // Stop, then reset. The controller says when it is ready again.
    wr32(hc->op, OP_USBCMD, rd32(hc->op, OP_USBCMD) & ~CMD_RUN);
    if (!wait_bits(hc->op, OP_USBSTS, STS_HALTED, STS_HALTED, 100)) kprintf("xhci: did not halt\n");
    wr32(hc->op, OP_USBCMD, CMD_RESET);
    if (!wait_bits(hc->op, OP_USBCMD, CMD_RESET, 0, 1000) || !wait_bits(hc->op, OP_USBSTS, STS_CNR, 0, 1000)) {
        kprintf("xhci: reset did not finish\n");
        return false;
    }
    if (!(rd32(hc->op, OP_PAGESIZE) & 1)) {
        kprintf("xhci: controller does not do 4 KiB pages\n");
        return false;
    }

    wr32(hc->op, OP_CONFIG, hc->max_slots);

    // Device context base array; its entry 0 points at the scratchpad pages
    // the controller asks for to use as it likes.
    uint64_t dcbaa_phys = dma_page(hc);
    hc->dcbaa = phys_to_virt(dcbaa_phys);
    unsigned scratch = (((hcs2 >> 21) & 0x1f) << 5) | ((hcs2 >> 27) & 0x1f);
    if (scratch > PAGE_SIZE / 8) {
        kprintf("xhci: wants %u scratchpad pages, more than supported\n", scratch);
        return false;
    }
    if (scratch) {
        uint64_t list_phys = dma_page(hc);
        uint64_t *list = phys_to_virt(list_phys);
        for (unsigned i = 0; i < scratch; i++) list[i] = dma_page(hc);
        hc->dcbaa[0] = list_phys;
    }
    wr64(hc->op, OP_DCBAAP, dcbaa_phys);

    ring_init(hc, &hc->cmd);
    wr64(hc->op, OP_CRCR, hc->cmd.phys | 1);

    // Event ring: a single one-page segment, described by a one-entry table.
    hc->events_phys = dma_page(hc);
    hc->events = phys_to_virt(hc->events_phys);
    hc->ev_cycle = 1;
    uint64_t erst_phys = dma_page(hc);
    uint64_t *erst = phys_to_virt(erst_phys);
    erst[0] = hc->events_phys;
    erst[1] = RING_TRBS;
    wr32(hc->rt, RT_ERSTSZ, 1);
    wr64(hc->rt, RT_ERDP, hc->events_phys);
    wr64(hc->rt, RT_ERSTBA, erst_phys);

    wr32(hc->op, OP_USBCMD, CMD_RUN);
    if (!wait_bits(hc->op, OP_USBSTS, STS_HALTED, 0, 100)) {
        kprintf("xhci: did not start\n");
        return false;
    }
    ncontrollers++;

    for (unsigned port = 1; port <= hc->max_ports; port++) {
        uint32_t sc = rd32(hc->op, OP_PORTSC(port));
        if (!(sc & PORT_PP)) wr32(hc->op, OP_PORTSC(port), (sc & PORT_KEEP) | PORT_PP);
    }
    mdelay(100);  // power and connections settle

    if (command(hc, 0, TRB_TYPE(TRB_NOOP_COMMAND), NULL) < 0) {
        kprintf("xhci: controller does not answer commands\n");
        return true;
    }
    hc->port_changed = true;
    service(hc);
    return true;
}

void xhci_poll(void) {
    for (unsigned i = 0; i < ncontrollers; i++) service(&controllers[i]);
}
