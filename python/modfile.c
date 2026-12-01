// Python's open(), and a few directory functions, on ConjureOS's filesystem:
// the same in-memory tree that Linux programs see.

#include <string.h>

#include "py/builtin.h"
#include "py/mperrno.h"
#include "py/obj.h"
#include "py/runtime.h"
#include "py/stream.h"

#include "conjure.h"
#include "linux/vfs.h"

typedef struct {
    mp_obj_base_t base;
    inode_t *inode;  // NULL once closed
    uint64_t pos;
    bool readable, writable, append;
} file_obj_t;

static const mp_obj_type_t conjure_textio_type, conjure_fileio_type;

// Python's working directory is always the root, so "x" and "/x" are the same.
static inode_t *lookup(const char *path) {
    inode_t *inode;
    int err = vfs_lookup(vfs_root(), path, true, &inode);
    if (err) mp_raise_OSError(-err);
    return inode;
}

static inode_t *lookup_parent(const char *path, char *name) {
    inode_t *dir;
    int err = vfs_lookup_parent(vfs_root(), path, &dir, name);
    if (err) mp_raise_OSError(-err);
    return dir;
}

// open(path, mode='r'): modes as in Python, 'r', 'w', 'a', with 'b' and '+'.
static mp_obj_t conjure_open(size_t n_args, const mp_obj_t *args, mp_map_t *kwargs) {
    (void)kwargs;
    const char *path = mp_obj_str_get_str(args[0]);
    const char *mode = n_args > 1 ? mp_obj_str_get_str(args[1]) : "r";
    bool reading = false, writing = false, append = false, truncate = false, binary = false;
    for (const char *m = mode; *m; m++) {
        switch (*m) {
        case 'r': reading = true; break;
        case 'w': writing = truncate = true; break;
        case 'a': writing = append = true; break;
        case '+': reading = writing = true; break;
        case 'b': binary = true; break;
        case 't': break;
        default: mp_raise_ValueError(MP_ERROR_TEXT("invalid mode"));
        }
    }

    inode_t *inode;
    int err = vfs_lookup(vfs_root(), path, true, &inode);
    if (err == -MP_ENOENT && (truncate || append)) {
        char name[256];
        inode_t *dir = lookup_parent(path, name);
        err = vfs_create(dir, name, S_IFREG | 0644, &inode);
    }
    if (err) mp_raise_OSError(-err);
    if (inode_is(inode, S_IFDIR)) mp_raise_OSError(MP_EISDIR);
    if (!inode_is(inode, S_IFREG)) mp_raise_OSError(MP_EINVAL);  // devices are for Linux programs
    if (truncate) vfs_truncate(inode, 0);

    file_obj_t *f = mp_obj_malloc(file_obj_t, binary ? &conjure_fileio_type : &conjure_textio_type);
    f->inode = inode;
    f->pos = 0;
    f->readable = reading;
    f->writable = writing;
    f->append = append;
    vfs_hold(inode);
    return MP_OBJ_FROM_PTR(f);
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 1, conjure_open);

static mp_uint_t file_read(mp_obj_t self_in, void *buf, mp_uint_t size, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    if (!f->inode || !f->readable) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    }
    int64_t n = vfs_read(f->inode, f->pos, buf, size);
    f->pos += (uint64_t)n;
    return (mp_uint_t)n;
}

static mp_uint_t file_write(mp_obj_t self_in, const void *buf, mp_uint_t size, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    if (!f->inode || !f->writable) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    }
    if (f->append) f->pos = f->inode->size;
    int64_t n = vfs_write(f->inode, f->pos, buf, size);
    f->pos += (uint64_t)n;
    return (mp_uint_t)n;
}

static mp_uint_t file_ioctl(mp_obj_t self_in, mp_uint_t request, uintptr_t arg, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    if (request == MP_STREAM_CLOSE) {
        if (f->inode) vfs_release(f->inode);
        f->inode = NULL;
        return 0;
    }
    if (!f->inode) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    }
    if (request == MP_STREAM_FLUSH) return 0;
    if (request == MP_STREAM_SEEK) {
        struct mp_stream_seek_t *s = (struct mp_stream_seek_t *)arg;
        int64_t base = s->whence == 0 ? 0 : s->whence == 1 ? (int64_t)f->pos : (int64_t)f->inode->size;
        if (base + s->offset < 0) {
            *errcode = MP_EINVAL;
            return MP_STREAM_ERROR;
        }
        f->pos = (uint64_t)(base + s->offset);
        s->offset = (mp_off_t)f->pos;
        return 0;
    }
    *errcode = MP_EINVAL;
    return MP_STREAM_ERROR;
}

static const mp_rom_map_elem_t file_locals_table[] = {
    {MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&mp_stream_readinto_obj)},
    {MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj)},
    {MP_ROM_QSTR(MP_QSTR_readlines), MP_ROM_PTR(&mp_stream_unbuffered_readlines_obj)},
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_seek), MP_ROM_PTR(&mp_stream_seek_obj)},
    {MP_ROM_QSTR(MP_QSTR_tell), MP_ROM_PTR(&mp_stream_tell_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&mp_stream_flush_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&mp_stream_close_obj)},
    {MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj)},
    {MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&mp_stream___exit___obj)},
};
static MP_DEFINE_CONST_DICT(file_locals, file_locals_table);

static const mp_stream_p_t text_stream = {.read = file_read, .write = file_write, .ioctl = file_ioctl, .is_text = true};
static const mp_stream_p_t binary_stream = {.read = file_read, .write = file_write, .ioctl = file_ioctl};

static MP_DEFINE_CONST_OBJ_TYPE(conjure_textio_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_ITER_IS_STREAM,
    protocol, &text_stream, locals_dict, &file_locals);
static MP_DEFINE_CONST_OBJ_TYPE(conjure_fileio_type, MP_QSTR_FileIO, MP_TYPE_FLAG_ITER_IS_STREAM,
    protocol, &binary_stream, locals_dict, &file_locals);

// listdir(path='/'): the names in a directory.
static mp_obj_t conjure_listdir(size_t n_args, const mp_obj_t *args) {
    inode_t *dir = lookup(n_args ? mp_obj_str_get_str(args[0]) : "/");
    if (!inode_is(dir, S_IFDIR)) mp_raise_OSError(MP_ENOTDIR);
    mp_obj_t list = mp_obj_new_list(0, NULL);
    const char *name;
    inode_t *inode;
    for (uint64_t i = 2; vfs_entry(dir, i, &name, &inode); i++)  // 0 and 1 are "." and ".."
        mp_obj_list_append(list, mp_obj_new_str_from_cstr(name));
    return list;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(conjure_listdir_obj, 0, 1, conjure_listdir);

// remove(path): delete a file, or an empty directory.
static mp_obj_t conjure_remove(mp_obj_t path_in) {
    const char *path = mp_obj_str_get_str(path_in);
    char name[256];
    inode_t *dir = lookup_parent(path, name);
    inode_t *inode = vfs_find(dir, name);
    int err = inode ? vfs_unlink(dir, name, inode_is(inode, S_IFDIR)) : -MP_ENOENT;
    if (err) mp_raise_OSError(-err);
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_1(conjure_remove_obj, conjure_remove);

// mkdir(path): make a directory.
static mp_obj_t conjure_mkdir(mp_obj_t path_in) {
    char name[256];
    inode_t *dir = lookup_parent(mp_obj_str_get_str(path_in), name);
    int err = vfs_create(dir, name, S_IFDIR | 0755, NULL);
    if (err) mp_raise_OSError(-err);
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_1(conjure_mkdir_obj, conjure_mkdir);

// Where scripts and data files are looked for when only a name is given: the
// name as a path, then among the files that came on the boot volume.
const uint8_t *conjure_find_file(const char *name, uint64_t *size) {
    static const char *const places[] = {"", "/boot/py/"};
    for (unsigned i = 0; i < 2; i++) {
        char path[512];
        if (strlen(places[i]) + strlen(name) >= sizeof path) return NULL;
        strcpy(path, places[i]);
        strcat(path, name);
        inode_t *inode;
        if (vfs_lookup(vfs_root(), path, true, &inode) == 0 && inode_is(inode, S_IFREG)) {
            *size = inode->size;
            return inode->data ? inode->data : (const uint8_t *)"";
        }
    }
    return NULL;
}
