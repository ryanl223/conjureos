#include "linux/store.h"
#include "block/block.h"
#include "heap.h"
#include "lib.h"
#include "poll.h"
#include "time.h"

#define RECORD_MAGIC 0x4c4a4e43u  // "CNJL"
#define LOG_START    8            // the first sector after the superblock's
#define CHUNK        (256 * 1024) // the most file data in one record
#define FLUSH_AFTER  1000000      // microseconds a change may wait before it is written

enum { CREATE = 1, WRITE, TRUNCATE, UNLINK, RENAME, LINK, ATTR };

// Sector 0 of the disk.
struct super {
    char magic[8];  // "CONJDATA"
    uint32_t version, active, generation, crc;
};

// What every record starts with. The payload follows, padded to a multiple
// of eight bytes.
struct record {
    uint32_t magic, generation, sequence, length;
    uint8_t type, unused[3];
    uint32_t crc;  // of this header (with this field zero) and the payload
};

static blockdev_t *disk;
static uint64_t half_sectors;
static uint32_t active, generation, sequence;
static bool replaying, compacting, full;

// The end of the log that is not on the disk yet. It always starts at a
// sector boundary of the log, so its first bytes may be the beginning of a
// sector that has been written already.
static uint8_t *pending;
static uint64_t pending_pos, pending_len, pending_cap, written;
static uint64_t waiting_since, checked_at;

// Things on the disk are known by number: 1 and 2 are /root and /home.
static inode_t **known;
static uint64_t known_size, next_id = 3;
static uint32_t mark;

// ---- checksums ----

static uint32_t crc_table[256];

static uint32_t crc_add(uint32_t crc, const void *data, uint64_t len) {
    const uint8_t *p = data;
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
    for (uint64_t i = 0; i < len; i++) crc = crc_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return crc;
}

// ---- writing the log ----

static uint64_t log_first_sector(void) {
    return LOG_START + (uint64_t)active * half_sectors;
}

static void write_pending(void) {
    if (!disk || pending_len <= written) return;
    uint64_t sectors = (pending_len + SECTOR_SIZE - 1) / SECTOR_SIZE;
    memset(pending + pending_len, 0, sectors * SECTOR_SIZE - pending_len);
    if (!disk->write(disk, log_first_sector() + pending_pos / SECTOR_SIZE, (uint32_t)sectors, pending)) {
        kprintf("store: writing to %s failed; changes are no longer being saved\n", disk->name);
        full = true;
        return;
    }
    // Keep the last, partly filled sector to carry on from.
    uint64_t keep = pending_len % SECTOR_SIZE, done = pending_len - keep;
    memmove(pending, pending + done, keep);
    pending_pos += done;
    pending_len = written = keep;
    waiting_since = 0;
}

static void compact(void);

static void append(uint8_t type, const void *a, uint64_t a_len, const void *b, uint64_t b_len) {
    if (!disk || replaying || full) return;
    uint64_t length = a_len + b_len, total = sizeof(struct record) + ((length + 7) & ~7ULL);
    if (pending_pos + pending_len + total > half_sectors * SECTOR_SIZE) {
        // No room. Rewriting the log without its history may make some; and
        // since changes are noted after they are made, the rewritten log
        // already includes this one.
        if (!compacting) {
            compact();
            return;
        }
        if (!full) kprintf("store: %s is full; changes are no longer being saved\n", disk->name);
        full = true;
        return;
    }
    if (pending_len + total + SECTOR_SIZE > pending_cap) {
        pending_cap = (pending_len + total + SECTOR_SIZE) * 2;
        pending = krealloc(pending, pending_cap);
    }
    struct record header = {RECORD_MAGIC, generation, sequence++, (uint32_t)length, type, {0}, 0};
    uint32_t crc = crc_add(~0u, &header, sizeof header);
    crc = crc_add(crc, a, a_len);
    header.crc = ~crc_add(crc, b, b_len);
    uint8_t *out = pending + pending_len;
    memcpy(out, &header, sizeof header);
    memcpy(out + sizeof header, a, a_len);
    memcpy(out + sizeof header + a_len, b, b_len);
    memset(out + sizeof header + length, 0, total - sizeof header - length);
    pending_len += total;
    if (!waiting_since) waiting_since = time_us();
    if (pending_len - written > 4 * 1024 * 1024) write_pending();
}

static void write_super(void) {
    uint8_t sector[SECTOR_SIZE] = {0};
    struct super s = {{0}, 1, active, generation, 0};
    memcpy(s.magic, "CONJDATA", 8);
    s.crc = ~crc_add(~0u, &s, sizeof s - 4);
    memcpy(sector, &s, sizeof s);
    disk->write(disk, 0, 1, sector);
    if (disk->flush) disk->flush(disk);
}

// ---- what is kept ----

static void know(inode_t *inode, uint64_t id) {
    if (id >= known_size) {
        uint64_t size = known_size ? known_size : 1024;
        while (size <= id) size *= 2;
        known = krealloc(known, size * sizeof *known);
        memset(known + known_size, 0, (size - known_size) * sizeof *known);
        known_size = size;
    }
    known[id] = inode;
    inode->store_id = id;
    if (id >= next_id) next_id = id + 1;
}

static inode_t *lookup(uint64_t id) {
    return id < known_size ? known[id] : NULL;
}

void store_forget(inode_t *inode) {
    if (inode->store_id < known_size && known[inode->store_id] == inode) known[inode->store_id] = NULL;
    inode->store_id = 0;
}

struct create_record { uint64_t id, parent; int64_t mtime; uint32_t mode, unused; };
struct write_record { uint64_t id, offset; int64_t mtime; };
struct size_record { uint64_t id, size; int64_t mtime; };
struct link_record { uint64_t id, parent; };
struct rename_record { uint64_t from_parent, to_parent; };
struct attr_record { uint64_t id; int64_t mtime; uint32_t mode, unused; };

static void log_contents(inode_t *file) {
    for (uint64_t at = 0; at < file->size; at += CHUNK) {
        struct write_record w = {file->store_id, at, file->mtime};
        append(WRITE, &w, sizeof w, file->data + at, file->size - at < CHUNK ? file->size - at : CHUNK);
    }
}

// Starts keeping something that was not kept before, with all it contains.
static void adopt(inode_t *dir, const char *name, inode_t *inode) {
    if (inode->store_id && inode->store_mark == mark) {  // another name for something already recorded
        struct link_record l = {inode->store_id, dir->store_id};
        append(LINK, &l, sizeof l, name, strlen(name) + 1);
        return;
    }
    know(inode, next_id);
    inode->store_mark = mark;
    struct create_record c = {inode->store_id, dir->store_id, inode->mtime, inode->mode, 0};
    append(CREATE, &c, sizeof c, name, strlen(name) + 1);
    if (inode_is(inode, S_IFDIR)) {
        void *cursor = NULL;
        const char *child_name;
        inode_t *child;
        while (vfs_next(inode, &cursor, &child_name, &child)) adopt(inode, child_name, child);
    } else {
        log_contents(inode);
    }
}

// Stops keeping something that has left the kept directories.
static void disown(inode_t *inode) {
    if (inode_is(inode, S_IFDIR)) {
        void *cursor = NULL;
        const char *name;
        inode_t *child;
        while (vfs_next(inode, &cursor, &name, &child)) disown(child);
    } else if (inode->nlink > 1) {
        return;  // it may still have a name inside
    }
    store_forget(inode);
}

// ---- the hooks ----

void store_note_create(inode_t *dir, const char *name, inode_t *inode) {
    if (!dir->store_id || replaying || !disk) return;
    know(inode, next_id);
    inode->store_mark = mark;
    struct create_record c = {inode->store_id, dir->store_id, inode->mtime, inode->mode, 0};
    append(CREATE, &c, sizeof c, name, strlen(name) + 1);
}

void store_note_write(inode_t *file, uint64_t pos, const void *buf, uint64_t len) {
    if (!file->store_id || replaying) return;
    for (uint64_t done = 0; done < len; done += CHUNK) {
        struct write_record w = {file->store_id, pos + done, file->mtime};
        append(WRITE, &w, sizeof w, (const uint8_t *)buf + done, len - done < CHUNK ? len - done : CHUNK);
    }
}

void store_note_truncate(inode_t *file) {
    if (!file->store_id || replaying) return;
    struct size_record s = {file->store_id, file->size, file->mtime};
    append(TRUNCATE, &s, sizeof s, NULL, 0);
}

void store_note_unlink(inode_t *dir, const char *name) {
    if (!dir->store_id || replaying) return;
    append(UNLINK, &dir->store_id, 8, name, strlen(name) + 1);
}

void store_note_link(inode_t *dir, const char *name, inode_t *inode) {
    if (!dir->store_id || replaying || !disk) return;
    if (!inode->store_id) {  // a new name, inside, for something outside
        mark++;
        adopt(dir, name, inode);
        return;
    }
    struct link_record l = {inode->store_id, dir->store_id};
    append(LINK, &l, sizeof l, name, strlen(name) + 1);
}

void store_note_rename(inode_t *from_dir, const char *from, inode_t *to_dir, const char *to, inode_t *inode) {
    if (replaying || !disk) return;
    if (from_dir->store_id && to_dir->store_id) {
        char names[520];
        size_t from_len = strlen(from) + 1, to_len = strlen(to) + 1;
        memcpy(names, from, from_len);
        memcpy(names + from_len, to, to_len);
        struct rename_record r = {from_dir->store_id, to_dir->store_id};
        append(RENAME, &r, sizeof r, names, from_len + to_len);
    } else if (to_dir->store_id) {  // moved in
        mark++;
        adopt(to_dir, to, inode);
    } else if (from_dir->store_id) {  // moved out
        append(UNLINK, &from_dir->store_id, 8, from, strlen(from) + 1);
        disown(inode);
    }
}

void store_note_attr(inode_t *inode) {
    if (!inode->store_id || replaying) return;
    struct attr_record a = {inode->store_id, inode->mtime, inode->mode, 0};
    append(ATTR, &a, sizeof a, NULL, 0);
}

bool store_active(void) {
    return disk != NULL;
}

uint64_t store_used_kib(void) {
    return (pending_pos + pending_len) >> 10;
}

uint64_t store_size_kib(void) {
    return half_sectors * SECTOR_SIZE >> 10;
}

void store_flush(void) {
    if (!disk) return;
    write_pending();
    if (disk->flush) disk->flush(disk);
    // Once in a while, see whether the log has become mostly history.
    uint64_t size = pending_pos + pending_len;
    if (compacting || size < 16 * 1024 * 1024 || size < checked_at + 8 * 1024 * 1024) return;
    checked_at = size;
    uint64_t live = 0;
    for (uint64_t id = 1; id < known_size; id++)
        if (known[id]) live += 64 + (inode_is(known[id], S_IFDIR) ? 0 : known[id]->size);
    if (size > 3 * live + 8 * 1024 * 1024) compact();
}

static void tick(void) {
    if (waiting_since && time_us() - waiting_since > FLUSH_AFTER) store_flush();
}

// ---- starting over in the other half ----

static void compact(void) {
    inode_t *top[2] = {lookup(1), lookup(2)};
    if (!top[0] || !top[1]) return;
    write_pending();
    uint64_t before = pending_pos + pending_len;
    compacting = true;
    active ^= 1;
    generation++;
    sequence = 0;
    pending_pos = pending_len = written = 0;
    // Everything gets a new, small number, in the order it is written out.
    // (What has lost its last name but is still open is no longer kept.)
    mark++;
    for (uint64_t id = 0; id < known_size; id++)
        if (known[id]) known[id]->store_id = 0;
    memset(known, 0, known_size * sizeof *known);
    next_id = 3;
    for (int i = 0; i < 2; i++) {
        know(top[i], (uint64_t)i + 1);
        void *cursor = NULL;
        const char *name;
        inode_t *child;
        while (vfs_next(top[i], &cursor, &name, &child)) adopt(top[i], name, child);
    }
    write_pending();
    if (disk->flush) disk->flush(disk);
    if (!full) write_super();  // from this moment the new half is the log
    compacting = false;
    checked_at = pending_pos + pending_len;
    kprintf("store: log rewritten, %lu KiB down to %lu KiB\n", before >> 10, checked_at >> 10);
    if (!full && checked_at > half_sectors * SECTOR_SIZE / 10 * 9) {
        kprintf("store: %s is full; changes are no longer being saved\n", disk->name);
        full = true;
    }
}

// ---- reading the log back ----

static void remove_tree(inode_t *dir, const char *name) {
    inode_t *inode = vfs_find(dir, name);
    if (!inode) return;
    if (inode_is(inode, S_IFDIR)) {
        const char *child;
        inode_t *unused;
        while (vfs_entry(inode, 2, &child, &unused)) remove_tree(inode, child);
    }
    vfs_unlink(dir, name, inode_is(inode, S_IFDIR));
}

// Is this a string that ends within the payload?
static bool is_name(const uint8_t *p, const uint8_t *end) {
    for (; p < end; p++)
        if (!*p) return true;
    return false;
}

static void apply(uint8_t type, const uint8_t *p, uint32_t length) {
    const uint8_t *end = p + length;
    switch (type) {
    case CREATE: {
        struct create_record c;
        if (length <= sizeof c || !is_name(p + sizeof c, end)) return;
        memcpy(&c, p, sizeof c);
        const char *name = (const char *)p + sizeof c;
        inode_t *dir = lookup(c.parent), *inode;
        if (!dir || !inode_is(dir, S_IFDIR)) return;
        if (vfs_find(dir, name)) remove_tree(dir, name);
        if (vfs_create(dir, name, c.mode, &inode) != 0) return;
        inode->mtime = c.mtime;
        know(inode, c.id);
        break;
    }
    case WRITE: {
        struct write_record w;
        if (length < sizeof w) return;
        memcpy(&w, p, sizeof w);
        inode_t *file = lookup(w.id);
        if (!file || inode_is(file, S_IFDIR)) return;
        vfs_write(file, w.offset, p + sizeof w, length - sizeof w);
        file->mtime = w.mtime;
        break;
    }
    case TRUNCATE: {
        struct size_record s;
        if (length < sizeof s) return;
        memcpy(&s, p, sizeof s);
        inode_t *file = lookup(s.id);
        if (!file || inode_is(file, S_IFDIR)) return;
        vfs_truncate(file, s.size);
        file->mtime = s.mtime;
        break;
    }
    case UNLINK: {
        uint64_t parent;
        if (length <= 8 || !is_name(p + 8, end)) return;
        memcpy(&parent, p, 8);
        inode_t *dir = lookup(parent);
        if (dir && inode_is(dir, S_IFDIR)) remove_tree(dir, (const char *)p + 8);
        break;
    }
    case RENAME: {
        struct rename_record r;
        if (length <= sizeof r || !is_name(p + sizeof r, end)) return;
        memcpy(&r, p, sizeof r);
        const char *from = (const char *)p + sizeof r, *to = from + strlen(from) + 1;
        if (!is_name((const uint8_t *)to, end)) return;
        inode_t *from_dir = lookup(r.from_parent), *to_dir = lookup(r.to_parent);
        if (from_dir && to_dir && inode_is(from_dir, S_IFDIR) && inode_is(to_dir, S_IFDIR)) vfs_rename(from_dir, from, to_dir, to);
        break;
    }
    case LINK: {
        struct link_record l;
        if (length <= sizeof l || !is_name(p + sizeof l, end)) return;
        memcpy(&l, p, sizeof l);
        inode_t *inode = lookup(l.id), *dir = lookup(l.parent);
        if (inode && dir && inode_is(dir, S_IFDIR)) vfs_link(dir, (const char *)p + sizeof l, inode);
        break;
    }
    case ATTR: {
        struct attr_record a;
        if (length < sizeof a) return;
        memcpy(&a, p, sizeof a);
        inode_t *inode = lookup(a.id);
        if (!inode) return;
        inode->mode = (inode->mode & S_IFMT) | (a.mode & 07777);
        inode->mtime = a.mtime;
        break;
    }
    }
}

// Goes through the log from its start, applying each record, until one is
// missing, damaged or out of order: that is where the log ends.
static void replay(void) {
    const uint64_t capacity = 1024 * 1024, limit = half_sectors * SECTOR_SIZE;
    uint8_t *buf = kmalloc(capacity);
    uint64_t buf_pos = 0, buf_len = 0, pos = 0;
    uint32_t count = 0;
    replaying = true;
    for (;;) {
        // Make sure the record at pos is in the buffer: first its header,
        // then (the second time round) all of it.
        struct record header = {0};
        bool whole = false;
        for (int pass = 0; pass < 2; pass++) {
            uint64_t need = pass ? sizeof header + header.length : sizeof header;
            if (pos + need > limit) break;
            if (pos < buf_pos || pos + need > buf_pos + buf_len) {
                buf_pos = pos & ~(uint64_t)(SECTOR_SIZE - 1);
                buf_len = limit - buf_pos < capacity ? limit - buf_pos : capacity;
                if (!disk->read(disk, log_first_sector() + buf_pos / SECTOR_SIZE, (uint32_t)(buf_len / SECTOR_SIZE), buf)) break;
            }
            memcpy(&header, buf + (pos - buf_pos), sizeof header);
            if (header.magic != RECORD_MAGIC || header.generation != generation || header.sequence != count || header.length > CHUNK + 4096) break;
            whole = pass == 1;
        }
        if (!whole) break;
        const uint8_t *payload = buf + (pos - buf_pos) + sizeof header;
        uint32_t claimed = header.crc;
        header.crc = 0;
        if (~crc_add(crc_add(~0u, &header, sizeof header), payload, header.length) != claimed) break;
        apply(header.type, payload, header.length);
        pos += sizeof header + ((header.length + 7) & ~7ULL);
        count++;
    }
    replaying = false;
    sequence = count;

    // New records go on from here; the sector they start in comes along.
    pending_cap = 64 * 1024;
    pending = kmalloc(pending_cap);
    pending_pos = pos & ~(uint64_t)(SECTOR_SIZE - 1);
    pending_len = written = pos - pending_pos;
    if (pending_len && !disk->read(disk, log_first_sector() + pending_pos / SECTOR_SIZE, 1, pending)) full = true;
    checked_at = pos;
    kfree(buf);
    kprintf("store: %s holds /root and /home: %u changes replayed, %lu KiB of %lu MiB used\n", disk->name, count, pos >> 10,
            (half_sectors * SECTOR_SIZE) >> 20);
}

void store_init(void) {
    uint8_t sector[SECTOR_SIZE];
    for (int i = 0; i < block_count() && !disk; i++) {
        blockdev_t *dev = block_get(i);
        struct super s;
        if (dev->read_only || dev->sectors < LOG_START + 2 * 2048 || !dev->read(dev, 0, 1, sector)) continue;
        memcpy(&s, sector, sizeof s);
        if (memcmp(s.magic, "CONJDATA", 8) != 0 || s.version != 1 || s.active > 1) continue;
        if (~crc_add(~0u, &s, sizeof s - 4) != s.crc) continue;
        disk = dev;
        active = s.active;
        generation = s.generation;
        half_sectors = (dev->sectors - LOG_START) / 2;
    }
    if (!disk) {
        kprintf("store: no data disk; files will not outlast a power-off\n");
        return;
    }
    inode_t *top;
    if (vfs_lookup(vfs_root(), "/root", true, &top) == 0) know(top, 1);
    if (vfs_lookup(vfs_root(), "/home", true, &top) == 0) know(top, 2);
    replay();
    poll_add(tick);
}
