#include "heap.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "linux/process.h"
#include "rtc.h"
#include "time.h"

// Three small things a program can hold a descriptor for and wait on:
//
//   epoll    a queue that watches other descriptors and reports the ones
//            that have become readable or writable; what event loops are
//            built on
//   eventfd  a counter one thread adds to in order to wake another
//   timerfd  a timer that becomes readable when it goes off

enum { POLLIN = 1, POLLOUT = 4, POLLERR = 8, POLLHUP = 16 };

#define O_NONBLOCK 0x800
#define O_CLOEXEC  0x80000
#define S_IFREG_   0100000
#define S_IFDIR_   0040000

// ---- epoll ----

#define EPOLLONESHOT (1u << 30)
#define EPOLLET      (1u << 31)

struct watch {
    struct watch *next;
    int fd;
    open_file_t *file;
    uint32_t events;
    uint64_t data;
    uint32_t reported;  // edge-triggered: what was ready, and the activity count, when last reported
    uint32_t activity;
    bool disabled;      // one-shot, and it has fired
};

struct epoll {
    struct epoll *next;
    struct watch *watches;
};

static struct epoll *epolls;

// What a watched descriptor has to report right now, if anything.
static uint32_t watch_ready(struct watch *w, bool consume) {
    if (w->disabled) return 0;
    uint32_t ready = (uint32_t)fs_poll_file(w->file) & (w->events | POLLERR | POLLHUP);
    if (w->events & EPOLLET) {
        // Only news counts: something has become ready that was not, or
        // more has arrived since the last report.
        uint32_t activity = w->file->activity ? *w->file->activity : 0;
        bool news = (ready & ~w->reported) || (ready && activity != w->activity);
        if (consume || !ready) {
            w->reported = ready;
            w->activity = activity;
        }
        if (!news) return 0;
    }
    if (ready && consume && (w->events & EPOLLONESHOT)) w->disabled = true;
    return ready;
}

static int epoll_poll(open_file_t *f) {
    struct epoll *ep = f->object;
    for (struct watch *w = ep->watches; w; w = w->next)
        if (watch_ready(w, false)) return POLLIN;
    return 0;
}

static void epoll_close(open_file_t *f) {
    struct epoll *ep = f->object;
    for (struct epoll **link = &epolls; *link; link = &(*link)->next)
        if (*link == ep) {
            *link = ep->next;
            break;
        }
    while (ep->watches) {
        struct watch *w = ep->watches;
        ep->watches = w->next;
        kfree(w);
    }
    kfree(ep);
}

static const file_ops_t epoll_ops = {.poll = epoll_poll, .close = epoll_close};

// A file that is going away is dropped from every queue watching it.
void event_forget_file(open_file_t *f) {
    for (struct epoll *ep = epolls; ep; ep = ep->next)
        for (struct watch **link = &ep->watches; *link;) {
            struct watch *w = *link;
            if (w->file == f) {
                *link = w->next;
                kfree(w);
            } else {
                link = &w->next;
            }
        }
}

int64_t event_epoll_create(int flags) {
    struct epoll *ep = kzalloc(sizeof *ep);
    int64_t fd = fs_install(&epoll_ops, ep, 0600, flags & O_CLOEXEC);
    if (fd < 0) {
        kfree(ep);
        return fd;
    }
    ep->next = epolls;
    epolls = ep;
    return fd;
}

static struct epoll *epoll_of(uint64_t fd) {
    open_file_t *f = fs_file(fd);
    return f && f->ops == &epoll_ops ? f->object : NULL;
}

int64_t event_epoll_ctl(uint64_t epfd, int op, uint64_t fd, uint64_t event) {
    struct epoll *ep = epoll_of(epfd);
    open_file_t *file = fs_file(fd);
    if (!ep || !file) return -EBADF;
    if (file->object == ep) return -EINVAL;
    // Ordinary files and directories are always ready, and cannot be watched.
    if (!file->ops && !file->pipe && ((file->inode->mode & 0170000) == S_IFREG_ || (file->inode->mode & 0170000) == S_IFDIR_)) return -EPERM;
    struct watch **link = &ep->watches;
    while (*link && !((*link)->fd == (int)fd && (*link)->file == file)) link = &(*link)->next;
    struct watch *w = *link;
    uint32_t events = 0;
    uint64_t data = 0;
    if (op != 2) {  // everything but removal says what to watch for
        if (!process_range_ok(current, event, 12, false)) return -EFAULT;
        memcpy(&events, (const void *)event, 4);
        memcpy(&data, (const char *)event + 4, 8);
    }
    switch (op) {
    case 1:  // EPOLL_CTL_ADD
        if (w) return -EEXIST;
        w = kzalloc(sizeof *w);
        w->fd = (int)fd;
        w->file = file;
        w->events = events;
        w->data = data;
        w->next = ep->watches;
        ep->watches = w;
        return 0;
    case 2:  // EPOLL_CTL_DEL
        if (!w) return -ENOENT;
        *link = w->next;
        kfree(w);
        return 0;
    case 3:  // EPOLL_CTL_MOD
        if (!w) return -ENOENT;
        w->events = events;
        w->data = data;
        w->disabled = false;
        w->reported = 0;
        return 0;
    }
    return -EINVAL;
}

int64_t event_epoll_wait(uint64_t epfd, uint64_t events, int64_t max, int64_t timeout_us) {
    struct epoll *ep = epoll_of(epfd);
    if (!ep) return -EBADF;
    if (max <= 0) return -EINVAL;
    if (!process_range_ok(current, events, (uint64_t)max * 12, true)) return -EFAULT;
    int64_t count = 0;
    for (struct watch *w = ep->watches; w && count < max; w = w->next) {
        uint32_t ready = watch_ready(w, true);
        if (!ready) continue;
        char *out = (char *)events + count * 12;
        memcpy(out, &ready, 4);
        memcpy(out + 4, &w->data, 8);
        count++;
    }
    if (!count && timeout_us != 0) return process_wait_retry(timeout_us);
    current->timeout_at = 0;
    return count;
}

// ---- eventfd ----

struct counter {
    uint64_t value;
    bool semaphore;  // each read takes one, instead of everything
    uint32_t activity;
};

static int64_t counter_read(open_file_t *f, void *buf, uint64_t len) {
    struct counter *c = f->object;
    if (len < 8) return -EINVAL;
    if (!c->value) return -EAGAIN;
    uint64_t taken = c->semaphore ? 1 : c->value;
    c->value -= taken;
    c->activity++;
    memcpy(buf, &taken, 8);
    return 8;
}

static int64_t counter_write(open_file_t *f, const void *buf, uint64_t len) {
    struct counter *c = f->object;
    uint64_t add;
    if (len < 8) return -EINVAL;
    memcpy(&add, buf, 8);
    if (add == ~0ULL) return -EINVAL;
    if (add > ~0ULL - 1 - c->value) return -EAGAIN;
    c->value += add;
    c->activity++;
    return 8;
}

static int counter_poll(open_file_t *f) {
    struct counter *c = f->object;
    return (c->value ? POLLIN : 0) | POLLOUT;
}

static void free_object(open_file_t *f) {
    kfree(f->object);
}

static const file_ops_t counter_ops = {.read = counter_read, .write = counter_write, .poll = counter_poll, .close = free_object};

int64_t event_eventfd(uint64_t initial, int flags) {
    struct counter *c = kzalloc(sizeof *c);
    c->value = initial;
    c->semaphore = flags & 1;
    int64_t fd = fs_install(&counter_ops, c, 0600, flags & (O_CLOEXEC | O_NONBLOCK));
    if (fd < 0) kfree(c);
    else fs_file((uint64_t)fd)->activity = &c->activity;
    return fd;
}

// ---- inotify ----

// Watching files for changes is not implemented, but programs that ask for
// it mostly do so to be helpful (reloading a settings file, say) and carry
// on better with a watcher that never reports anything than with an error.
static int64_t nothing_to_read(open_file_t *f, void *buf, uint64_t len) {
    (void)f, (void)buf, (void)len;
    return -EAGAIN;
}

static int never_ready(open_file_t *f) {
    (void)f;
    return 0;
}

static void nothing_to_free(open_file_t *f) {
    (void)f;
}

static const file_ops_t inotify_ops = {.read = nothing_to_read, .poll = never_ready, .close = nothing_to_free};

int64_t event_inotify(int flags) {
    return fs_install(&inotify_ops, NULL, 0600, flags & (O_CLOEXEC | O_NONBLOCK));
}

// ---- timerfd ----

struct timer {
    uint64_t next;      // when it next goes off, by the time since boot; 0 if not set
    uint64_t interval;  // and how often after that; 0 for once
    uint32_t activity;
};

static int64_t timer_read(open_file_t *f, void *buf, uint64_t len) {
    struct timer *t = f->object;
    uint64_t now = time_us();
    if (len < 8) return -EINVAL;
    if (!t->next || now < t->next) return -EAGAIN;
    uint64_t times = 1 + (t->interval ? (now - t->next) / t->interval : 0);
    t->next = t->interval ? t->next + times * t->interval : 0;
    memcpy(buf, &times, 8);
    return 8;
}

static int timer_poll(open_file_t *f) {
    struct timer *t = f->object;
    return t->next && time_us() >= t->next ? POLLIN : 0;
}

static const file_ops_t timer_ops = {.read = timer_read, .poll = timer_poll, .close = free_object};

int64_t event_timerfd_create(int clock, int flags) {
    (void)clock;  // both clocks tick at the same rate; they differ only for absolute times
    struct timer *t = kzalloc(sizeof *t);
    int64_t fd = fs_install(&timer_ops, t, 0600, flags & (O_CLOEXEC | O_NONBLOCK));
    if (fd < 0) kfree(t);
    else fs_file((uint64_t)fd)->activity = &t->activity;
    return fd;
}

static struct timer *timer_of(uint64_t fd) {
    open_file_t *f = fs_file(fd);
    return f && f->ops == &timer_ops ? f->object : NULL;
}

// A struct itimerspec is two struct timespecs: the interval, then the time
// of (or until) the first expiry.
static void timer_report(const struct timer *t, uint64_t out) {
    uint64_t now = time_us(), left = t->next > now ? t->next - now : t->next ? 1 : 0;
    int64_t spec[4] = {(int64_t)(t->interval / 1000000), (int64_t)(t->interval % 1000000) * 1000, (int64_t)(left / 1000000),
                       (int64_t)(left % 1000000) * 1000};
    memcpy((void *)out, spec, sizeof spec);
}

int64_t event_timerfd_settime(uint64_t fd, int flags, uint64_t new_value, uint64_t old_value) {
    struct timer *t = timer_of(fd);
    if (!t) return -EBADF;
    if (!process_range_ok(current, new_value, 32, false) || (old_value && !process_range_ok(current, old_value, 32, true))) return -EFAULT;
    int64_t spec[4];
    memcpy(spec, (const void *)new_value, sizeof spec);
    if (old_value) timer_report(t, old_value);
    int64_t first = spec[2] * 1000000 + spec[3] / 1000;
    t->interval = (uint64_t)(spec[0] * 1000000 + spec[1] / 1000);
    if (!spec[2] && !spec[3]) {
        t->next = 0;  // disarmed
    } else {
        // An absolute time is taken as wall-clock time, which is how
        // programs that use this flag use it.
        if (flags & 1) first -= (int64_t)rtc_now_us();
        t->next = time_us() + (uint64_t)(first > 1 ? first : 1);
    }
    t->activity++;
    return 0;
}

int64_t event_timerfd_gettime(uint64_t fd, uint64_t value) {
    struct timer *t = timer_of(fd);
    if (!t) return -EBADF;
    if (!process_range_ok(current, value, 32, true)) return -EFAULT;
    timer_report(t, value);
    return 0;
}
