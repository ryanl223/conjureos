// TCP and UDP endpoints for the kernel, on lwIP's callback interface. See
// kernel/src/net/ksock.h.

#include <string.h>

#include "lwip/dns.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"

#include "heap.h"
#include "net/ksock.h"

// The Linux errno values used here.
enum {
    EAGAIN_ = 11, ENOMEM_ = 12, EINVAL_ = 22, EPIPE_ = 32, EADDRINUSE_ = 98, ENETUNREACH_ = 101, ECONNABORTED_ = 103,
    ECONNRESET_ = 104, ENOBUFS_ = 105, EISCONN_ = 106, ENOTCONN_ = 107, ETIMEDOUT_ = 110, ECONNREFUSED_ = 111,
    EHOSTUNREACH_ = 113, EALREADY_ = 114, EOPNOTSUPP_ = 95, EDESTADDRREQ_ = 89, EMSGSIZE_ = 90,
};

enum { NEW, CONNECTING, CONNECTED, LISTENING, FAILED };

#define MAX_WAITING 32  // connections not yet accepted; datagrams not yet read

struct datagram {
    struct pbuf *p;
    uint32_t ip;
    uint16_t port;
};

struct ksock {
    int type, state;
    int error;  // waiting to be reported, as a positive errno
    struct tcp_pcb *tcp;
    struct udp_pcb *udp;
    struct pbuf *received;  // TCP: bytes that have arrived and not been read
    bool peer_closed, write_closed, udp_connected;
    struct ksock *waiting[MAX_WAITING];  // listening: connections to hand out
    int nwaiting;
    struct datagram datagrams[MAX_WAITING];
    int first_datagram, ndatagrams;
    uint32_t activity;
};

extern bool conjure_net_started(void);

bool ksock_available(void) {
    return conjure_net_started();
}

static int errno_of(err_t err) {
    switch (err) {
    case ERR_OK: return 0;
    case ERR_MEM: case ERR_BUF: return ENOBUFS_;
    case ERR_TIMEOUT: return ETIMEDOUT_;
    case ERR_RTE: return EHOSTUNREACH_;
    case ERR_USE: return EADDRINUSE_;
    case ERR_ALREADY: return EALREADY_;
    case ERR_ISCONN: return EISCONN_;
    case ERR_CONN: return ENOTCONN_;
    case ERR_ABRT: return ECONNABORTED_;
    case ERR_RST: case ERR_CLSD: return ECONNRESET_;
    case ERR_IF: return ENETUNREACH_;
    default: return EINVAL_;
    }
}

static ip_addr_t address(uint32_t ip) {
    ip_addr_t a;
    ip_addr_set_ip4_u32(&a, ip);
    return a;
}

// ---- what lwIP calls when things happen ----

static err_t on_receive(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    struct ksock *s = arg;
    (void)pcb;
    (void)err;
    if (!p) {
        s->peer_closed = true;  // the other side has finished sending
    } else if (s->received) {
        pbuf_cat(s->received, p);
    } else {
        s->received = p;
    }
    s->activity++;
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    (void)pcb;
    (void)len;
    ((struct ksock *)arg)->activity++;  // room to send has opened up
    return ERR_OK;
}

// The connection is gone, and lwIP has already freed its side of it.
static void on_error(void *arg, err_t err) {
    struct ksock *s = arg;
    s->tcp = NULL;
    s->error = s->state == CONNECTING ? (err == ERR_RST ? ECONNREFUSED_ : ETIMEDOUT_) : errno_of(err);
    s->state = FAILED;
    s->activity++;
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    struct ksock *s = arg;
    (void)pcb;
    (void)err;
    s->state = CONNECTED;
    s->activity++;
    return ERR_OK;
}

static void watch(struct ksock *s) {
    tcp_arg(s->tcp, s);
    tcp_recv(s->tcp, on_receive);
    tcp_sent(s->tcp, on_sent);
    tcp_err(s->tcp, on_error);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    struct ksock *listener = arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    if (listener->nwaiting == MAX_WAITING) return ERR_MEM;  // lwIP turns the connection away
    struct ksock *s = kzalloc(sizeof *s);
    s->type = KSOCK_STREAM;
    s->state = CONNECTED;
    s->tcp = pcb;
    watch(s);
    listener->waiting[listener->nwaiting++] = s;
    listener->activity++;
    return ERR_OK;
}

static void on_datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    struct ksock *s = arg;
    (void)pcb;
    if (s->ndatagrams == MAX_WAITING) {  // nobody is reading fast enough: dropped, as UDP allows
        pbuf_free(p);
        return;
    }
    struct datagram *d = &s->datagrams[(s->first_datagram + s->ndatagrams++) % MAX_WAITING];
    d->p = p;
    d->ip = ip_addr_get_ip4_u32(from);
    d->port = port;
    s->activity++;
}

// ---- the interface ----

ksock_t *ksock_new(int type) {
    struct ksock *s = kzalloc(sizeof *s);
    s->type = type;
    if (type == KSOCK_STREAM) {
        s->tcp = tcp_new();
        if (s->tcp) watch(s);
    } else {
        s->udp = udp_new();
        if (s->udp) udp_recv(s->udp, on_datagram, s);
    }
    if (!s->tcp && !s->udp) {
        kfree(s);
        return NULL;
    }
    return s;
}

void ksock_close(ksock_t *s) {
    if (s->tcp) {
        // Nothing more is to be reported about it; lwIP finishes the
        // conversation with the other side on its own.
        tcp_arg(s->tcp, NULL);
        if (s->state == LISTENING) {
            tcp_accept(s->tcp, NULL);
        } else {
            tcp_recv(s->tcp, NULL);
            tcp_sent(s->tcp, NULL);
            tcp_err(s->tcp, NULL);
        }
        if (tcp_close(s->tcp) != ERR_OK) tcp_abort(s->tcp);
    }
    if (s->udp) udp_remove(s->udp);
    if (s->received) pbuf_free(s->received);
    for (int i = 0; i < s->nwaiting; i++) ksock_close(s->waiting[i]);
    for (int i = 0; i < s->ndatagrams; i++) pbuf_free(s->datagrams[(s->first_datagram + i) % MAX_WAITING].p);
    kfree(s);
}

int ksock_bind(ksock_t *s, uint32_t ip, uint16_t port) {
    ip_addr_t a = address(ip);
    if (s->type == KSOCK_STREAM) return s->tcp ? -errno_of(tcp_bind(s->tcp, &a, port)) : -EINVAL_;
    return -errno_of(udp_bind(s->udp, &a, port));
}

int ksock_connect(ksock_t *s, uint32_t ip, uint16_t port) {
    ip_addr_t a = address(ip);
    if (s->type == KSOCK_DGRAM) {
        err_t err = udp_connect(s->udp, &a, port);
        if (err == ERR_OK) s->udp_connected = true;
        return -errno_of(err);
    }
    if (s->state == CONNECTED) return -EISCONN_;
    if (s->state == CONNECTING) return -EALREADY_;
    if (s->state != NEW || !s->tcp) return -EINVAL_;
    err_t err = tcp_connect(s->tcp, &a, port, on_connected);
    if (err != ERR_OK) return -errno_of(err);
    s->state = CONNECTING;
    return 0;
}

bool ksock_connecting(const ksock_t *s) {
    return s->state == CONNECTING;
}

int ksock_listen(ksock_t *s, int backlog) {
    if (s->type != KSOCK_STREAM || s->state != NEW || !s->tcp) return -EOPNOTSUPP_;
    err_t err;
    struct tcp_pcb *listening = tcp_listen_with_backlog_and_err(s->tcp, backlog < 1 ? 1 : backlog > 255 ? 255 : (u8_t)backlog, &err);
    if (!listening) return -errno_of(err);
    s->tcp = listening;  // lwIP swaps the endpoint for a smaller one
    s->state = LISTENING;
    tcp_arg(listening, s);
    tcp_accept(listening, on_accept);
    return 0;
}

ksock_t *ksock_accept(ksock_t *s) {
    if (!s->nwaiting) return NULL;
    struct ksock *next = s->waiting[0];
    memmove(&s->waiting[0], &s->waiting[1], (size_t)--s->nwaiting * sizeof s->waiting[0]);
    return next;
}

int64_t ksock_send(ksock_t *s, const void *buf, uint64_t len, uint32_t to_ip, uint16_t to_port) {
    if (s->error) return -ksock_take_error(s);
    if (s->type == KSOCK_DGRAM) {
        if (len > 65507) return -EMSGSIZE_;
        if (!to_ip && !s->udp_connected) return -EDESTADDRREQ_;
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
        if (!p) return -ENOBUFS_;
        memcpy(p->payload, buf, len);
        ip_addr_t a = address(to_ip);
        err_t err = to_ip ? udp_sendto(s->udp, p, &a, to_port) : udp_send(s->udp, p);
        pbuf_free(p);
        return err == ERR_OK ? (int64_t)len : -errno_of(err);
    }
    if (s->write_closed || s->state == FAILED) return -EPIPE_;
    if (s->state != CONNECTED || !s->tcp) return -ENOTCONN_;
    u16_t room = tcp_sndbuf(s->tcp);
    if (!room) return -EAGAIN_;
    u16_t n = len < room ? (u16_t)len : room;
    err_t err = tcp_write(s->tcp, buf, n, TCP_WRITE_FLAG_COPY);
    if (err == ERR_MEM) return -EAGAIN_;  // its queue is full for the moment
    if (err != ERR_OK) return -errno_of(err);
    tcp_output(s->tcp);
    return n;
}

int64_t ksock_recv(ksock_t *s, void *buf, uint64_t len, bool peek, uint32_t *from_ip, uint16_t *from_port) {
    if (s->type == KSOCK_DGRAM) {
        if (!s->ndatagrams) return -EAGAIN_;
        struct datagram *d = &s->datagrams[s->first_datagram];
        u16_t n = len < d->p->tot_len ? (u16_t)len : d->p->tot_len;
        pbuf_copy_partial(d->p, buf, n, 0);
        if (from_ip) *from_ip = d->ip;
        if (from_port) *from_port = d->port;
        if (!peek) {
            pbuf_free(d->p);
            s->first_datagram = (s->first_datagram + 1) % MAX_WAITING;
            s->ndatagrams--;
        }
        return n;
    }
    if (from_ip || from_port) ksock_names(s, NULL, NULL, from_ip, from_port);
    if (!s->received) {
        if (s->error) return -ksock_take_error(s);
        if (s->peer_closed || s->state == FAILED) return 0;  // end of the stream
        return s->state == CONNECTED ? -EAGAIN_ : -ENOTCONN_;
    }
    u16_t n = len < s->received->tot_len ? (u16_t)len : s->received->tot_len;
    pbuf_copy_partial(s->received, buf, n, 0);
    if (!peek) {
        s->received = pbuf_free_header(s->received, n);
        if (s->tcp) tcp_recved(s->tcp, n);  // lets the other side send that much more
    }
    return n;
}

uint32_t ksock_pending(const ksock_t *s) {
    if (s->type == KSOCK_DGRAM) return s->ndatagrams ? s->datagrams[s->first_datagram].p->tot_len : 0;
    return s->received ? s->received->tot_len : 0;
}

int ksock_poll(ksock_t *s) {
    enum { IN = 1, OUT = 4, ERR = 8, HUP = 16 };
    if (s->type == KSOCK_DGRAM) return (s->ndatagrams ? IN : 0) | OUT;
    switch (s->state) {
    case LISTENING: return s->nwaiting ? IN : 0;
    case CONNECTING: return 0;
    case FAILED: return IN | OUT | HUP | (s->error ? ERR : 0);
    case CONNECTED:
        return (s->received || s->peer_closed ? IN : 0) | (s->tcp && tcp_sndbuf(s->tcp) >= TCP_MSS && !s->write_closed ? OUT : 0) |
               (s->peer_closed && s->write_closed ? HUP : 0);
    }
    return OUT | HUP;  // never connected
}

int ksock_take_error(ksock_t *s) {
    int error = s->error;
    s->error = 0;
    return error;
}

void ksock_shutdown(ksock_t *s, bool reading, bool writing) {
    if (s->type != KSOCK_STREAM || s->state != CONNECTED || !s->tcp) return;
    if (writing && !s->write_closed) {
        s->write_closed = true;
        tcp_shutdown(s->tcp, 0, 1);
    }
    if (reading) s->peer_closed = true;
    s->activity++;
}

// lwIP's option setters are statements, hence the long-hand form.
#define SET_OPTION(pcb, flag, on) do { if (on) ip_set_option(pcb, flag); else ip_reset_option(pcb, flag); } while (0)

void ksock_option(ksock_t *s, int option, bool on) {
    switch (option) {
    case KSOCK_REUSEADDR:
        if (s->tcp) SET_OPTION(s->tcp, SOF_REUSEADDR, on);
        if (s->udp) SET_OPTION(s->udp, SOF_REUSEADDR, on);
        break;
    case KSOCK_NODELAY:
        if (s->tcp && s->state != LISTENING) {
            if (on) tcp_nagle_disable(s->tcp);
            else tcp_nagle_enable(s->tcp);
        }
        break;
    case KSOCK_KEEPALIVE:
        if (s->tcp) SET_OPTION(s->tcp, SOF_KEEPALIVE, on);
        break;
    case KSOCK_BROADCAST:
        if (s->udp) SET_OPTION(s->udp, SOF_BROADCAST, on);
        break;
    }
}

void ksock_names(const ksock_t *s, uint32_t *local_ip, uint16_t *local_port, uint32_t *peer_ip, uint16_t *peer_port) {
    uint32_t lip = 0, pip = 0;
    uint16_t lport = 0, pport = 0;
    if (s->tcp) {
        lip = ip_addr_get_ip4_u32(&s->tcp->local_ip), lport = s->tcp->local_port;
        if (s->state == CONNECTED) pip = ip_addr_get_ip4_u32(&s->tcp->remote_ip), pport = s->tcp->remote_port;
    } else if (s->udp) {
        lip = ip_addr_get_ip4_u32(&s->udp->local_ip), lport = s->udp->local_port;
        if (s->udp_connected) pip = ip_addr_get_ip4_u32(&s->udp->remote_ip), pport = s->udp->remote_port;
    }
    if (local_ip) *local_ip = lip;
    if (local_port) *local_port = lport;
    if (peer_ip) *peer_ip = pip;
    if (peer_port) *peer_port = pport;
}

uint32_t *ksock_activity(ksock_t *s) {
    return &s->activity;
}

uint32_t ksock_address(void) {
    if (!conjure_net_started() || !netif_default || !netif_is_up(netif_default) || !netif_is_link_up(netif_default)) return 0;
    return ip4_addr_get_u32(netif_ip4_addr(netif_default));
}

uint32_t ksock_gateway(void) {
    if (!ksock_address()) return 0;
    return ip4_addr_get_u32(netif_ip4_gw(netif_default));
}

uint32_t ksock_dns_server(void) {
    if (!conjure_net_started()) return 0;
    return ip_addr_get_ip4_u32(dns_getserver(0));
}
