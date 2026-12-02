#include "heap.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "linux/process.h"
#include "net/ksock.h"
#include "net/nic.h"

// The Linux socket calls. Two kinds of socket exist:
//
//   internet sockets (AF_INET), TCP and UDP, carried by the network stack
//   through net/ksock.h;
//   local sockets (AF_UNIX): two connected ends that programs use like a
//   two-way pipe. They come as a pair from socketpair, mostly for talking
//   to a child, or by one program listening at a name (a file, or a name in
//   the "abstract" space that starts with a zero byte) and others
//   connecting to it.
//
// IPv6, raw sockets, local datagram sockets addressed by name, and passing
// descriptors over a local socket are not here yet.

#define AF_UNIX  1
#define AF_INET  2
#define SOCK_NONBLOCK 0x800
#define SOCK_CLOEXEC  0x80000
#define MSG_PEEK      0x2
#define MSG_DONTWAIT  0x40
#define MSG_NOSIGNAL  0x4000
#define O_NONBLOCK    0x800
#define SIGPIPE       13

enum { POLLIN = 1, POLLOUT = 4, POLLERR = 8, POLLHUP = 16 };

// The network stack is built to use SSE; the program's floating-point
// registers are put aside while it runs.
static uint8_t fpu_area[512] __attribute__((aligned(16)));
#define NET(call) ({                                              \
    __asm__ volatile("fxsave %0" : "=m"(fpu_area));               \
    __typeof__(call) result_ = (call);                            \
    __asm__ volatile("fxrstor %0" : : "m"(fpu_area));             \
    result_;                                                      \
})
#define NET_VOID(call) do {                                       \
    __asm__ volatile("fxsave %0" : "=m"(fpu_area));               \
    call;                                                         \
    __asm__ volatile("fxrstor %0" : : "m"(fpu_area));             \
} while (0)

static bool user_ok(uint64_t ptr, uint64_t len) {
    return ptr && ptr < USER_TOP && len <= USER_TOP - ptr;
}

static uint16_t swap16(uint16_t v) {
    return (uint16_t)(v << 8 | v >> 8);
}

// A call that would have to wait does, unless the descriptor or the call
// says not to.
static int64_t or_wait(open_file_t *f, int flags, int64_t result) {
    if (result != -EAGAIN || (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT)) return result;
    process_block(WAIT_RETRY);
    return -ERESTARTSYS;
}

static int64_t broken_pipe(int flags) {
    if (!(flags & MSG_NOSIGNAL)) signal_send_thread(current, SIGPIPE);
    return -EPIPE;
}

// ---- local pairs ----

#define LOCAL_BUFFER (256 * 1024)

#define LOCAL_WAITING 32

struct local {
    struct local *peer;  // NULL once the other end has closed, or if never connected
    uint8_t *data;       // what the other end has written and this end not yet read
    uint32_t head, len;
    bool write_closed;
    uint32_t activity;
    // One that others connect to: the file that is its name (or its name
    // in the abstract space), whether it is listening yet, and the far ends
    // of connections made to it that it has not accepted.
    inode_t *name;
    char abstract[108];
    uint32_t abstract_len;
    bool listening;
    struct local *waiting[LOCAL_WAITING];
    unsigned nwaiting;
};

static struct local *abstract_names[16];  // the sockets bound in the abstract space

static int64_t local_read(open_file_t *f, void *buf, uint64_t len) {
    struct local *s = f->object;
    if (!s->data) return -ENOTCONN;
    if (!s->len) return !s->peer || s->peer->write_closed ? 0 : -EAGAIN;
    uint64_t n = len < s->len ? len : s->len;
    for (uint64_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = s->data[(s->head + i) % LOCAL_BUFFER];
    s->head = (s->head + (uint32_t)n) % LOCAL_BUFFER;
    s->len -= (uint32_t)n;
    s->activity++;
    if (s->peer) s->peer->activity++;  // there is room to write again
    return (int64_t)n;
}

static int64_t local_send(struct local *s, const void *buf, uint64_t len, int flags) {
    if (!s->data) return -ENOTCONN;
    if (!s->peer || s->write_closed) return broken_pipe(flags);
    struct local *to = s->peer;
    if (to->len == LOCAL_BUFFER) return -EAGAIN;
    uint64_t n = len < LOCAL_BUFFER - to->len ? len : LOCAL_BUFFER - to->len;
    for (uint64_t i = 0; i < n; i++) to->data[(to->head + to->len + i) % LOCAL_BUFFER] = ((const uint8_t *)buf)[i];
    to->len += (uint32_t)n;
    to->activity++;
    return (int64_t)n;
}

static int64_t local_write(open_file_t *f, const void *buf, uint64_t len) {
    return local_send(f->object, buf, len, 0);
}

static int local_poll(open_file_t *f) {
    struct local *s = f->object;
    if (s->listening) return s->nwaiting ? POLLIN : 0;
    if (!s->data) return POLLOUT | POLLHUP;
    return (s->len || !s->peer || s->peer->write_closed ? POLLIN : 0) | (s->peer && s->peer->len < LOCAL_BUFFER ? POLLOUT : 0) |
           (s->peer ? 0 : POLLHUP);
}

static void local_free(struct local *s) {
    if (s->peer) {
        s->peer->peer = NULL;
        s->peer->activity++;
    }
    kfree(s->data);
    kfree(s);
}

static void local_close(open_file_t *f) {
    struct local *s = f->object;
    // Whoever connected and was never accepted finds the line dead. The
    // name stays in the filesystem, as it does on Linux, until removed.
    for (unsigned i = 0; i < s->nwaiting; i++) local_free(s->waiting[i]);
    if (s->name) {
        s->name->listener = NULL;
        vfs_release(s->name);
    }
    for (unsigned i = 0; i < sizeof abstract_names / sizeof abstract_names[0]; i++)
        if (abstract_names[i] == s) abstract_names[i] = NULL;
    local_free(s);
}

static int64_t local_ioctl(open_file_t *f, uint64_t request, uint64_t arg) {
    struct local *s = f->object;
    if (request != 0x541b) return -ENOTTY;  // FIONREAD
    if (!user_ok(arg, 4)) return -EFAULT;
    *(int *)arg = (int)s->len;
    return 0;
}

static const file_ops_t local_ops = {.read = local_read, .write = local_write, .poll = local_poll, .close = local_close, .ioctl = local_ioctl};

static int64_t local_new(struct local **out, int flags, bool connected) {
    struct local *s = kzalloc(sizeof *s);
    if (connected) s->data = kmalloc(LOCAL_BUFFER);
    int64_t fd = fs_install(&local_ops, s, S_IFSOCK | 0777, flags & (SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (fd < 0) {
        kfree(s->data);
        kfree(s);
        return fd;
    }
    fs_file((uint64_t)fd)->activity = &s->activity;
    *out = s;
    return fd;
}

// A local address: the family, then up to 108 bytes of name. A name that
// starts with a zero byte is in the abstract space, and all its bytes
// count; any other is a path. Returns its length, or -errno.
static int local_address(uint64_t addr, uint64_t len, char name[109]) {
    if (len < 3 || len > 110 || !user_ok(addr, len)) return -EINVAL;
    if (*(const uint16_t *)addr != AF_UNIX) return -EAFNOSUPPORT;
    uint32_t n = (uint32_t)len - 2;
    memcpy(name, (const char *)addr + 2, n);
    name[n] = '\0';
    return name[0] ? (int)strlen(name) : (int)n;
}

static struct local **abstract_find(const char *name, uint32_t len) {
    for (unsigned i = 0; i < sizeof abstract_names / sizeof abstract_names[0]; i++)
        if (abstract_names[i] && abstract_names[i]->abstract_len == len && memcmp(abstract_names[i]->abstract, name, len) == 0)
            return &abstract_names[i];
    return NULL;
}

static int64_t local_bind(struct local *s, uint64_t addr, uint64_t len) {
    char name[109];
    int n = local_address(addr, len, name);
    if (n < 0) return n;
    if (s->name || s->abstract_len || s->data) return -EINVAL;  // it has a name already, or is one end of a pair
    if (!name[0]) {
        if (abstract_find(name, (uint32_t)n)) return -EADDRINUSE;
        for (unsigned i = 0; i < sizeof abstract_names / sizeof abstract_names[0]; i++) {
            if (abstract_names[i]) continue;
            memcpy(s->abstract, name, (size_t)n);
            s->abstract_len = (uint32_t)n;
            abstract_names[i] = s;
            return 0;
        }
        return -ENOBUFS;
    }
    inode_t *dir, *node;
    char leaf[256];
    int err = vfs_lookup_parent(current->files->cwd, name, &dir, leaf);
    if (!err) err = vfs_create(dir, leaf, S_IFSOCK | (0777 & ~current->files->umask), &node);
    if (err) return err == -EEXIST ? -EADDRINUSE : err;
    node->listener = s;
    vfs_hold(node);
    s->name = node;
    return 0;
}

static int64_t local_connect(struct local *s, uint64_t addr, uint64_t len) {
    char name[109];
    int n = local_address(addr, len, name);
    if (n < 0) return n;
    if (s->data || s->listening) return -EISCONN;
    struct local *to = NULL;
    if (!name[0]) {
        struct local **found = abstract_find(name, (uint32_t)n);
        to = found ? *found : NULL;
    } else {
        inode_t *node;
        int err = vfs_lookup(current->files->cwd, name, true, &node);
        if (err) return err;
        if (inode_is(node, S_IFSOCK)) to = node->listener;
    }
    if (!to || !to->listening) return -ECONNREFUSED;  // nobody is listening there (any more)
    if (to->nwaiting == LOCAL_WAITING) return -EAGAIN;
    // The connection is made here and now: its far end waits to be accepted.
    struct local *far = kzalloc(sizeof *far);
    far->data = kmalloc(LOCAL_BUFFER);
    s->data = kmalloc(LOCAL_BUFFER);
    s->peer = far;
    far->peer = s;
    to->waiting[to->nwaiting++] = far;
    to->activity++;
    s->activity++;
    return 0;
}

static int64_t local_accept(open_file_t *f, struct local *s, int flags) {
    if (!s->listening) return -EINVAL;
    if (!s->nwaiting) return or_wait(f, 0, -EAGAIN);
    struct local *far = s->waiting[0];
    int64_t fd = fs_install(&local_ops, far, S_IFSOCK | 0777, flags & (SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (fd < 0) return fd;
    fs_file((uint64_t)fd)->activity = &far->activity;
    s->nwaiting--;
    memmove(s->waiting, s->waiting + 1, s->nwaiting * sizeof s->waiting[0]);
    return fd;
}

// ---- internet sockets ----

struct inet {
    ksock_t *k;
    int type;
    bool connect_started;
};

static int64_t inet_read(open_file_t *f, void *buf, uint64_t len) {
    struct inet *s = f->object;
    return NET(ksock_recv(s->k, buf, len, false, NULL, NULL));
}

static int64_t inet_write(open_file_t *f, const void *buf, uint64_t len) {
    struct inet *s = f->object;
    int64_t n = NET(ksock_send(s->k, buf, len, 0, 0));
    return n == -EPIPE ? broken_pipe(0) : n;
}

static int inet_poll(open_file_t *f) {
    struct inet *s = f->object;
    return NET(ksock_poll(s->k));
}

static void inet_close(open_file_t *f) {
    struct inet *s = f->object;
    NET_VOID(ksock_close(s->k));
    kfree(s);
}

static int64_t inet_ioctl(open_file_t *f, uint64_t request, uint64_t arg) {
    struct inet *s = f->object;
    if (request != 0x541b) return -ENOTTY;  // FIONREAD
    if (!user_ok(arg, 4)) return -EFAULT;
    *(int *)arg = (int)NET(ksock_pending(s->k));
    return 0;
}

static const file_ops_t inet_ops = {.read = inet_read, .write = inet_write, .poll = inet_poll, .close = inet_close, .ioctl = inet_ioctl};

static int64_t inet_install(ksock_t *k, int type, int flags) {
    struct inet *s = kzalloc(sizeof *s);
    s->k = k;
    s->type = type;
    int64_t fd = fs_install(&inet_ops, s, S_IFSOCK | 0777, flags & (SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (fd < 0) {
        NET_VOID(ksock_close(k));
        kfree(s);
        return fd;
    }
    fs_file((uint64_t)fd)->activity = NET(ksock_activity(k));
    return fd;
}

// ---- addresses ----

// A struct sockaddr_in: the family, then port and address in network order.
struct address {
    uint16_t family, port;
    uint32_t ip;
    uint8_t unused[8];
};

static int address_in(uint64_t addr, uint64_t len, uint32_t *ip, uint16_t *port) {
    struct address a;
    if (len < 8 || !user_ok(addr, 8)) return -EINVAL;
    memcpy(&a, (const void *)addr, 8);
    if (a.family != AF_INET) return -EAFNOSUPPORT;
    *ip = a.ip;
    *port = swap16(a.port);
    return 0;
}

// Fills in a caller's address buffer, whose size is at len_ptr, as far as
// it has room, and reports the address's full size there.
static int address_out(uint64_t addr, uint64_t len_ptr, uint16_t family, uint32_t ip, uint16_t port) {
    if (!addr || !len_ptr) return 0;
    if (!user_ok(len_ptr, 4)) return -EFAULT;
    struct address a = {.family = family, .port = swap16(port), .ip = ip};
    uint32_t room = *(const uint32_t *)len_ptr, size = family == AF_INET ? 16 : 2;
    if (!user_ok(addr, room < size ? room : size)) return -EFAULT;
    memcpy((void *)addr, &a, room < size ? room : size);
    *(uint32_t *)len_ptr = size;
    return 0;
}

static struct inet *inet_of(open_file_t *f) {
    return f && f->ops == &inet_ops ? f->object : NULL;
}

static struct local *local_of(open_file_t *f) {
    return f && f->ops == &local_ops ? f->object : NULL;
}

// For the calls below: the socket behind a descriptor, or the error to give.
#define SOCKET_OR_FAIL(fd)                              \
    open_file_t *f = fs_file(fd);                       \
    if (!f) return -EBADF;                              \
    struct inet *s = inet_of(f);                        \
    struct local *l = local_of(f);                      \
    if (!s && !l) return -ENOTSOCK

// ---- the calls ----

int64_t socket_create(int domain, int type, int protocol) {
    (void)protocol;
    int kind = type & 0xf;
    if (domain == AF_UNIX) {
        struct local *l;
        return local_new(&l, type, false);
    }
    if (domain != AF_INET) return -EAFNOSUPPORT;
    if (kind != KSOCK_STREAM && kind != KSOCK_DGRAM) return -EPROTONOSUPPORT;
    if (!NET(ksock_available())) return -ENETDOWN;
    ksock_t *k = NET(ksock_new(kind));
    return k ? inet_install(k, kind, type) : -ENOBUFS;
}

int64_t socket_pair(int domain, int type, int protocol, uint64_t out) {
    (void)protocol;
    if (domain != AF_UNIX) return -EOPNOTSUPP;
    if (!user_ok(out, 8)) return -EFAULT;
    struct local *a, *b;
    int64_t first = local_new(&a, type, true);
    if (first < 0) return first;
    int64_t second = local_new(&b, type, true);
    if (second < 0) {
        fs_close((uint64_t)first);
        return second;
    }
    a->peer = b;
    b->peer = a;
    int fds[2] = {(int)first, (int)second};
    memcpy((void *)out, fds, sizeof fds);
    return 0;
}

int64_t socket_connect(uint64_t fd, uint64_t addr, uint64_t len) {
    SOCKET_OR_FAIL(fd);
    if (l) return local_connect(l, addr, len);
    if (!s->connect_started) {
        uint32_t ip;
        uint16_t port;
        int err = address_in(addr, len, &ip, &port);
        if (!err) err = NET(ksock_connect(s->k, ip, port));
        if (err || s->type == KSOCK_DGRAM) return err;
        s->connect_started = true;
        if (f->flags & O_NONBLOCK) return -EINPROGRESS;
    }
    // A TCP connection takes a moment. A blocking call comes back here
    // until it is made or has failed.
    if (NET(ksock_connecting(s->k))) return f->flags & O_NONBLOCK ? -EALREADY : or_wait(f, 0, -EAGAIN);
    return -NET(ksock_take_error(s->k));
}

int64_t socket_bind(uint64_t fd, uint64_t addr, uint64_t len) {
    SOCKET_OR_FAIL(fd);
    if (l) return local_bind(l, addr, len);
    uint32_t ip;
    uint16_t port;
    int err = address_in(addr, len, &ip, &port);
    return err ? err : NET(ksock_bind(s->k, ip, port));
}

int64_t socket_listen(uint64_t fd, int backlog) {
    SOCKET_OR_FAIL(fd);
    if (l) {
        if (l->data || (!l->name && !l->abstract_len)) return -EINVAL;  // connected already, or with no name to be found by
        l->listening = true;
        return 0;
    }
    return NET(ksock_listen(s->k, backlog));
}

int64_t socket_accept(uint64_t fd, uint64_t addr, uint64_t len_ptr, int flags) {
    SOCKET_OR_FAIL(fd);
    if (l) {
        int64_t accepted = local_accept(f, l, flags);
        if (accepted >= 0) address_out(addr, len_ptr, AF_UNIX, 0, 0);
        return accepted;
    }
    ksock_t *k = NET(ksock_accept(s->k));
    if (!k) return or_wait(f, 0, -EAGAIN);
    uint32_t ip;
    uint16_t port;
    NET_VOID(ksock_names(k, NULL, NULL, &ip, &port));
    int64_t accepted = inet_install(k, KSOCK_STREAM, flags);
    if (accepted >= 0) address_out(addr, len_ptr, AF_INET, ip, port);
    return accepted;
}

// Sending and receiving, with the data already in (or going to) memory the
// kernel can use directly.
static int64_t send_to(open_file_t *f, const void *buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len) {
    struct inet *s = inet_of(f);
    if (!s) return or_wait(f, flags, local_send(f->object, buf, len, flags));
    uint32_t ip = 0;
    uint16_t port = 0;
    if (addr && s->type == KSOCK_DGRAM) {
        int err = address_in(addr, addr_len, &ip, &port);
        if (err) return err;
    }
    int64_t n = NET(ksock_send(s->k, buf, len, ip, port));
    return n == -EPIPE ? broken_pipe(flags) : or_wait(f, flags, n);
}

static int64_t receive_from(open_file_t *f, void *buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len_ptr) {
    struct inet *s = inet_of(f);
    if (!s) {
        if (flags & MSG_PEEK) return -EOPNOTSUPP;
        int64_t n = or_wait(f, flags, local_read(f, buf, len));
        if (n >= 0) address_out(addr, addr_len_ptr, AF_UNIX, 0, 0);
        return n;
    }
    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t n = NET(ksock_recv(s->k, buf, len, flags & MSG_PEEK, &ip, &port));
    if (n >= 0) address_out(addr, addr_len_ptr, AF_INET, ip, port);
    return or_wait(f, flags, n);
}

int64_t socket_sendto(uint64_t fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len) {
    SOCKET_OR_FAIL(fd);
    if (len && !user_ok(buf, len)) return -EFAULT;
    return send_to(f, (const void *)buf, len, flags, addr, addr_len);
}

int64_t socket_recvfrom(uint64_t fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len_ptr) {
    SOCKET_OR_FAIL(fd);
    if (len && !user_ok(buf, len)) return -EFAULT;
    return receive_from(f, (void *)buf, len, flags, addr, addr_len_ptr);
}

// A struct msghdr: an optional address, a list of buffers, and "control"
// data (descriptors passed between processes), which is not supported.
struct message {
    uint64_t name;
    uint32_t name_len, pad;
    uint64_t buffers, nbuffers, control, control_len;
    int32_t flags, pad2;
};

int64_t socket_message(uint64_t fd, uint64_t msg, int flags, bool sending) {
    SOCKET_OR_FAIL(fd);
    if (!process_range_ok(current, msg, sizeof(struct message), !sending)) return -EFAULT;
    struct message *m = (struct message *)msg;
    if (m->nbuffers > 1024 || (m->nbuffers && !user_ok(m->buffers, m->nbuffers * 16))) return -EINVAL;
    const uint64_t *v = (const uint64_t *)m->buffers;  // pairs of address and length
    uint64_t total = 0;
    for (uint64_t i = 0; i < m->nbuffers; i++) {
        if (v[2 * i + 1] && !user_ok(v[2 * i], v[2 * i + 1])) return -EFAULT;
        total += v[2 * i + 1];
    }
    if (total > (1 << 20)) total = 1 << 20;  // more than this goes in a later call

    // The buffers are gathered into, or filled from, one stretch of memory.
    uint8_t *whole = kmalloc(total ? total : 1);
    int64_t n;
    if (sending) {
        uint64_t at = 0;
        for (uint64_t i = 0; i < m->nbuffers && at < total; i++) {
            uint64_t part = v[2 * i + 1] < total - at ? v[2 * i + 1] : total - at;
            memcpy(whole + at, (const void *)v[2 * i], part);
            at += part;
        }
        n = send_to(f, whole, total, flags, m->name, m->name_len);
    } else {
        n = receive_from(f, whole, total, flags, m->name, m->name ? (uint64_t)&m->name_len : 0);
        uint64_t at = 0;
        for (uint64_t i = 0; n > 0 && i < m->nbuffers && at < (uint64_t)n; i++) {
            uint64_t part = v[2 * i + 1] < (uint64_t)n - at ? v[2 * i + 1] : (uint64_t)n - at;
            memcpy((void *)v[2 * i], whole + at, part);
            at += part;
        }
        if (n >= 0) {
            m->control_len = 0;
            m->flags = 0;
        }
    }
    kfree(whole);
    return n;
}

// Several messages in one call. Each entry is a struct message followed by
// a count of the bytes it carried.
int64_t socket_messages(uint64_t fd, uint64_t list, uint64_t count, int flags, bool sending) {
    if (count > 64) count = 64;
    if (!process_range_ok(current, list, count * 64, true)) return -EFAULT;
    int64_t done = 0, n = 0;
    for (; (uint64_t)done < count; done++) {
        // Only the first may wait; after that, whatever is ready.
        n = socket_message(fd, list + (uint64_t)done * 64, flags | (done ? MSG_DONTWAIT : 0), sending);
        if (n < 0) break;
        *(uint32_t *)(list + (uint64_t)done * 64 + 56) = (uint32_t)n;
    }
    return done ? done : n;
}

int64_t socket_shutdown(uint64_t fd, int how) {
    SOCKET_OR_FAIL(fd);
    if (how < 0 || how > 2) return -EINVAL;
    if (s) {
        NET_VOID(ksock_shutdown(s->k, how != 1, how != 0));
    } else if (how != 0) {
        l->write_closed = true;
        if (l->peer) l->peer->activity++;
    }
    return 0;
}

int64_t socket_name(uint64_t fd, uint64_t addr, uint64_t len_ptr, bool peer) {
    SOCKET_OR_FAIL(fd);
    if (!user_ok(len_ptr, 4)) return -EFAULT;
    if (l) return peer && !l->peer ? -ENOTCONN : address_out(addr, len_ptr, AF_UNIX, 0, 0);
    uint32_t local_ip, peer_ip;
    uint16_t local_port, peer_port;
    NET_VOID(ksock_names(s->k, &local_ip, &local_port, &peer_ip, &peer_port));
    if (peer && !peer_port) return -ENOTCONN;
    return address_out(addr, len_ptr, AF_INET, peer ? peer_ip : local_ip, peer ? peer_port : local_port);
}

int64_t socket_setopt(uint64_t fd, int level, int option, uint64_t value, uint64_t len) {
    SOCKET_OR_FAIL(fd);
    int on = 0;
    if (len >= 4 && user_ok(value, 4)) on = *(const int *)value;
    if (s && level == 1) {  // SOL_SOCKET
        if (option == 2) NET_VOID(ksock_option(s->k, KSOCK_REUSEADDR, on));
        if (option == 6) NET_VOID(ksock_option(s->k, KSOCK_BROADCAST, on));
        if (option == 9) NET_VOID(ksock_option(s->k, KSOCK_KEEPALIVE, on));
    } else if (s && level == 6 && option == 1) {  // IPPROTO_TCP, TCP_NODELAY
        NET_VOID(ksock_option(s->k, KSOCK_NODELAY, on));
    }
    return 0;  // options that tune things are accepted; nothing depends on them
}

int64_t socket_getopt(uint64_t fd, int level, int option, uint64_t value, uint64_t len_ptr) {
    SOCKET_OR_FAIL(fd);
    if (!user_ok(len_ptr, 4) || *(const uint32_t *)len_ptr < 4 || !user_ok(value, 4)) return -EINVAL;
    int result = 0;
    if (level == 1) {
        switch (option) {
        case 3: result = s ? s->type : KSOCK_STREAM; break;              // SO_TYPE
        case 4: result = s ? NET(ksock_take_error(s->k)) : 0; break;     // SO_ERROR
        case 7: case 8: result = LOCAL_BUFFER; break;                    // SO_SNDBUF, SO_RCVBUF
        case 39: result = s ? AF_INET : AF_UNIX; break;                  // SO_DOMAIN
        }
    }
    *(int *)value = result;
    *(uint32_t *)len_ptr = 4;
    return 0;
}

uint32_t socket_address(void) {
    return NET(ksock_address());
}

uint32_t socket_gateway(void) {
    return NET(ksock_gateway());
}

const uint8_t *socket_hardware_address(void) {
    return ksock_available() ? nic_mac() : NULL;
}

uint32_t socket_dns_server(void) {
    return NET(ksock_dns_server());
}
