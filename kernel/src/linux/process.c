#include "linux/process.h"
#include "arch/apic.h"
#include "arch/gdt.h"
#include "console.h"
#include "fbcon.h"
#include "cpu.h"
#include "heap.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/consoles.h"
#include "rtc.h"
#include "linux/fs.h"
#include "linux/store.h"
#include "mm.h"
#include "poll.h"
#include "time.h"

#define STACK_TOP   0x00007ffffffff000ULL
#define STACK_SIZE  (8ULL << 20)
#define MMAP_BASE   0x0000100000000000ULL  // mappings are handed out upwards from here
#define PIE_BASE    0x0000555555554000ULL  // where position-independent executables go
#define LINKER_BASE 0x00007f0000000000ULL  // where the dynamic linker goes

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_FIXED_NOREPLACE 0x100000

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_VFORK          0x00004000
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000

#define SIGCHLD 17
#define TIMER_HZ 100

process_t *current;
static process_t *processes;  // every thread, oldest first
static process_t *last_run;
static bool reap_needed;      // some thread has ended and its remains are still about
static int exe_tgid;          // whose program /proc/self/exe names at the moment
static int next_pid = 1;
static bool in_user;          // between entering user mode and coming back from it

// The stack used while handling a system call, interrupt or exception that
// came from user mode. The assembly entry code reads user_entry_stack.
static uint8_t entry_stack[256 * 1024] __attribute__((aligned(16)));
uint64_t user_entry_stack;

int user_enter(const struct user_regs *regs);
_Noreturn void user_leave(int status);
void syscall_entry(void);

// ---- the list of mappings ----

static uint64_t page_down(uint64_t v) { return v & ~(PAGE_SIZE - 1); }
static uint64_t page_up(uint64_t v) { return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }

static uint64_t pte_flags(int prot) {
    // A mapping with no access keeps its pages, out of the program's reach.
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return VM_PRESENT | VM_NOEXEC;
    return VM_PRESENT | VM_USER | ((prot & PROT_WRITE) ? VM_WRITE : 0) | ((prot & PROT_EXEC) ? 0 : VM_NOEXEC);
}

// The mapping an address is in, or -1.
static int vma_find_in(const process_t *p, uint64_t addr) {
    int low = 0, high = p->mm->nvmas - 1;
    while (low <= high) {
        int mid = (low + high) / 2;
        if (addr < p->mm->vmas[mid].start) high = mid - 1;
        else if (addr >= p->mm->vmas[mid].end) low = mid + 1;
        else return mid;
    }
    return -1;
}

static int vma_find(uint64_t addr) {
    return vma_find_in(current, addr);
}

// Where a mapping starting at addr belongs in the list.
static int vma_position(uint64_t addr) {
    int low = 0, high = current->mm->nvmas;
    while (low < high) {
        int mid = (low + high) / 2;
        if (current->mm->vmas[mid].start < addr) low = mid + 1;
        else high = mid;
    }
    return low;
}

static bool vma_insert(int at, vma_t v) {
    if (current->mm->nvmas == current->mm->vma_capacity) {
        int capacity = current->mm->vma_capacity ? current->mm->vma_capacity * 2 : 64;
        if (capacity > MAX_VMAS) return false;
        current->mm->vmas = krealloc(current->mm->vmas, (size_t)capacity * sizeof(vma_t));
        current->mm->vma_capacity = capacity;
    }
    memmove(&current->mm->vmas[at + 1], &current->mm->vmas[at], (size_t)(current->mm->nvmas - at) * sizeof(vma_t));
    current->mm->vmas[at] = v;
    current->mm->nvmas++;
    return true;
}

static void vma_delete(int at) {
    if (current->mm->vmas[at].file) vfs_release(current->mm->vmas[at].file);
    memmove(&current->mm->vmas[at], &current->mm->vmas[at + 1], (size_t)(current->mm->nvmas - at - 1) * sizeof(vma_t));
    current->mm->nvmas--;
}

// Lets go of the files a list of mappings refers to.
static void vmas_release(vma_t *vmas, int count) {
    for (int i = 0; i < count; i++)
        if (vmas[i].file) vfs_release(vmas[i].file);
}

// If addr falls inside a mapping, cuts that mapping in two there, so that
// what follows can deal in whole mappings.
static bool vma_split(uint64_t addr) {
    int i = vma_find(addr);
    if (i < 0 || current->mm->vmas[i].start == addr) return true;
    vma_t upper = current->mm->vmas[i];
    uint64_t cut = addr - upper.start;
    upper.start = addr;
    if (upper.file) {
        upper.offset += cut;
        upper.file_len = upper.file_len > cut ? upper.file_len - cut : 0;
    }
    if (!vma_insert(i + 1, upper)) return false;
    if (upper.file) vfs_hold(upper.file);
    current->mm->vmas[i].end = addr;
    if (current->mm->vmas[i].file_len > cut) current->mm->vmas[i].file_len = cut;
    return true;
}

static void release_pages(uint64_t start, uint64_t end) {
    uint64_t space = current->mm->pml4;
    for (uint64_t a = vm_next_present(space, start, end); a < end; a = vm_next_present(space, a + PAGE_SIZE, end)) {
        uint64_t phys = vm_unmap(space, a);
        if (phys) pmm_free(phys);
    }
}

static bool vma_remove(uint64_t start, uint64_t end) {
    if (!vma_split(start) || !vma_split(end)) return false;
    int i = vma_position(start);
    while (i < current->mm->nvmas && current->mm->vmas[i].end <= end) {
        release_pages(current->mm->vmas[i].start, current->mm->vmas[i].end);
        vma_delete(i);
    }
    return true;
}

static bool vma_overlaps(uint64_t start, uint64_t end) {
    int i = vma_position(start);
    if (i > 0 && current->mm->vmas[i - 1].end > start) return true;
    return i < current->mm->nvmas && current->mm->vmas[i].start < end;
}

// Adds a mapping, replacing whatever was in that range. With a file, the
// first file_len bytes are that file's contents from offset on.
static bool vma_map(uint64_t start, uint64_t end, int prot, inode_t *file, uint64_t offset, uint64_t file_len) {
    if (!vma_remove(start, end)) return false;
    int at = vma_position(start);
    // Grow a neighbour instead where possible; heaps grow a page at a time.
    if (!file && at > 0 && current->mm->vmas[at - 1].end == start && current->mm->vmas[at - 1].prot == prot && !current->mm->vmas[at - 1].file) {
        current->mm->vmas[at - 1].end = end;
        return true;
    }
    if (!vma_insert(at, (vma_t){start, end, prot, file, offset, file_len})) return false;
    if (file) vfs_hold(file);
    return true;
}

static bool vma_add(uint64_t start, uint64_t end, int prot) {
    return vma_map(start, end, prot, NULL, 0, 0);
}

static bool vma_protect(uint64_t start, uint64_t end, int prot) {
    if (!vma_split(start) || !vma_split(end)) return false;
    uint64_t space = current->mm->pml4;
    for (int i = vma_position(start); i < current->mm->nvmas && current->mm->vmas[i].end <= end; i++) {
        vma_t *v = &current->mm->vmas[i];
        v->prot = prot;
        // Pages already present keep their memory but get the new permissions.
        for (uint64_t a = vm_next_present(space, v->start, v->end); a < v->end; a = vm_next_present(space, a + PAGE_SIZE, v->end))
            vm_reprotect(space, a, pte_flags(prot));
    }
    return true;
}

bool linux_page_fault(uint64_t addr, uint64_t error) {
    if (!current || addr >= USER_TOP) return false;
    if (error & 1) return false;  // the page is there: this is a permission violation
    int i = vma_find(addr);
    if (i < 0) return false;
    const vma_t *v = &current->mm->vmas[i];
    if (!(v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return false;
    if ((error & 2) && !(v->prot & PROT_WRITE)) return false;
    uint64_t page = page_down(addr), phys = pmm_alloc(), within = page - v->start;
    if (v->file && within < v->file_len) {
        // The part of the file this page shows; whatever the file does not
        // reach stays zero.
        uint64_t n = v->file_len - within < PAGE_SIZE ? v->file_len - within : PAGE_SIZE, pos = v->offset + within;
        if (pos < v->file->size) {
            if (n > v->file->size - pos) n = v->file->size - pos;
            memcpy(phys_to_virt(phys), v->file->data + pos, n);
        }
    }
    vm_map(current->mm->pml4, page, phys, pte_flags(v->prot));
    return true;
}

bool linux_owns_fault(uint64_t addr, bool from_user) {
    return current && in_user && (from_user || addr < USER_TOP);
}

// Does the process have every page of this range mapped, writably if asked?
// For the places where the kernel must not find out by faulting.
bool process_range_ok(const process_t *p, uint64_t start, uint64_t len, bool write) {
    if (start >= USER_TOP || len > USER_TOP - start) return false;
    for (uint64_t a = start; a < start + len;) {
        int i = vma_find_in(p, a);
        if (i < 0 || !(p->mm->vmas[i].prot & PROT_READ) || (write && !(p->mm->vmas[i].prot & PROT_WRITE))) return false;
        a = p->mm->vmas[i].end;
    }
    return true;
}

int64_t linux_mmap(uint64_t addr, uint64_t len, int prot, int flags, int64_t fd, uint64_t offset) {
    if (!len || len > USER_TOP) return -EINVAL;
    len = page_up(len);
    inode_t *file = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        file = fs_regular_file((uint64_t)fd);
        if (!file) return -ENODEV;
        if (offset & (PAGE_SIZE - 1)) return -EINVAL;
    }
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if ((addr & (PAGE_SIZE - 1)) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
        if ((flags & MAP_FIXED_NOREPLACE) && vma_overlaps(addr, addr + len)) return -EEXIST;
    } else {
        // Any hint is ignored. A page is left unmapped after each mapping, so
        // that running off the end of one faults.
        addr = current->mm->mmap_next;
        if (len > STACK_TOP - STACK_SIZE - addr) return -ENOMEM;
        current->mm->mmap_next += len + PAGE_SIZE;
    }
    if (!file) return vma_add(addr, addr + len, prot) ? (int64_t)addr : -ENOMEM;

    // A file mapping shows a private copy of the file, made page by page as
    // it is touched. Changes are therefore never written back, even for a
    // shared mapping.
    return vma_map(addr, addr + len, prot, file, offset, len) ? (int64_t)addr : -ENOMEM;
}

int64_t linux_munmap(uint64_t addr, uint64_t len) {
    if ((addr & (PAGE_SIZE - 1)) || !len || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    return vma_remove(addr, addr + page_up(len)) ? 0 : -ENOMEM;
}

int64_t linux_mremap(uint64_t old, uint64_t old_len, uint64_t new_len, int flags) {
    if ((old & (PAGE_SIZE - 1)) || !new_len || old >= USER_TOP || old_len > USER_TOP - old || new_len > USER_TOP - old) return -EINVAL;
    if (flags & ~1) return -EINVAL;  // only "may move" is understood
    old_len = page_up(old_len);
    new_len = page_up(new_len);
    int i = vma_find(old);
    if (i < 0 || current->mm->vmas[i].end < old + old_len) return -EFAULT;
    if (current->mm->vmas[i].file) return -EINVAL;  // only anonymous memory can be resized
    int prot = current->mm->vmas[i].prot;
    if (new_len <= old_len) {
        if (new_len < old_len && !vma_remove(old + new_len, old + old_len)) return -ENOMEM;
        return (int64_t)old;
    }

    // Grow it where it is if nothing is in the way.
    if (!vma_overlaps(old + old_len, old + new_len)) {
        if (!vma_add(old + old_len, old + new_len, prot)) return -ENOMEM;
        if (old >= MMAP_BASE && old + new_len + PAGE_SIZE > current->mm->mmap_next) current->mm->mmap_next = old + new_len + PAGE_SIZE;
        return (int64_t)old;
    }
    if (!(flags & 1)) return -ENOMEM;

    // Otherwise it goes somewhere new. The pages themselves move there;
    // nothing is copied.
    int64_t fresh = linux_mmap(0, new_len, prot, MAP_ANONYMOUS, -1, 0);
    if (fresh < 0) return fresh;
    for (uint64_t offset = 0; offset < old_len; offset += PAGE_SIZE) {
        uint64_t phys = vm_unmap(current->mm->pml4, old + offset);
        if (phys) vm_map(current->mm->pml4, (uint64_t)fresh + offset, phys, pte_flags(prot));
    }
    vma_remove(old, old + old_len);
    return fresh;
}

// Advice about memory use. The kinds that say "I no longer need what is in
// here" are acted on, because programs count on reading zeroes afterwards.
int64_t linux_madvise(uint64_t addr, uint64_t len, int advice) {
    if ((addr & (PAGE_SIZE - 1)) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    if (advice == 4 || advice == 8) release_pages(addr, addr + page_up(len));  // MADV_DONTNEED, MADV_FREE
    return 0;
}

void process_write_maps(inode_t *out) {
    char line[128];
    uint64_t pos = 0;
    const mm_t *mm = current->mm;
    for (int i = 0; i < mm->nvmas; i++) {
        const vma_t *v = &mm->vmas[i];
        const char *what = v->end == STACK_TOP ? "[stack]" : v->start >= mm->brk_start && v->end <= mm->brk && mm->brk > mm->brk_start ? "[heap]" : "";
        int n = ksnprintf(line, sizeof line, "%lx-%lx %c%c%cp %08lx 00:00 %lu %s\n", v->start, v->end, (v->prot & PROT_READ) ? 'r' : '-',
                          (v->prot & PROT_WRITE) ? 'w' : '-', (v->prot & PROT_EXEC) ? 'x' : '-', v->file ? v->offset : 0,
                          v->file ? v->file->ino : 0, what);
        vfs_write(out, pos, line, (uint64_t)n);
        pos += (uint64_t)n;
    }
}

uint64_t process_memory_size(const process_t *p) {
    uint64_t total = 0;
    for (int i = 0; p->mm && i < p->mm->nvmas; i++)
        if (p->mm->vmas[i].prot) total += p->mm->vmas[i].end - p->mm->vmas[i].start;
    return total;
}

int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot) {
    if ((addr & (PAGE_SIZE - 1)) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    return vma_protect(addr, addr + page_up(len), prot) ? 0 : -ENOMEM;
}

int64_t linux_brk(uint64_t addr) {
    if (addr < current->mm->brk_start || addr >= MMAP_BASE) return current->mm->brk;
    uint64_t old_end = page_up(current->mm->brk), new_end = page_up(addr);
    if (new_end > old_end) {
        if (vma_overlaps(old_end, new_end) || !vma_add(old_end, new_end, PROT_READ | PROT_WRITE)) return current->mm->brk;
    } else if (new_end < old_end) {
        vma_remove(new_end, old_end);
    }
    current->mm->brk = addr;
    return addr;
}

// ---- loading ----

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf_segment {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

enum { PT_LOAD = 1, PT_INTERP = 3, PT_PHDR = 6 };
enum { ET_EXEC = 2, ET_DYN = 3 };

static int segment_prot(uint32_t flags) {
    return ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
}

struct image {
    uint64_t base, entry, phdr, phnum, top;
    const char *interpreter;  // the dynamic linker it asks for, if any
};

// Maps an ELF file into the (already active) address space: an executable,
// or the dynamic linker. Nothing is read yet; pages come in from the file as
// they are touched. Position-independent files go at dyn_base.
static int map_image(inode_t *file, uint64_t dyn_base, struct image *out) {
    const uint8_t *image = file->data;
    uint64_t size = file->size;
    const struct elf_header *h = (const void *)image;
    if (size < sizeof *h || memcmp(h->ident, "\x7f" "ELF", 4) != 0 || h->ident[4] != 2 || h->machine != 62) return -ENOEXEC;
    if (h->type != ET_EXEC && h->type != ET_DYN) return -ENOEXEC;
    if (h->phentsize != sizeof(struct elf_segment) || h->phoff > size || h->phnum > (size - h->phoff) / sizeof(struct elf_segment))
        return -ENOEXEC;
    const struct elf_segment *seg = (const void *)(image + h->phoff);
    uint64_t base = h->type == ET_DYN ? dyn_base : 0;
    memset(out, 0, sizeof *out);

    for (int i = 0; i < h->phnum; i++) {
        if (seg[i].offset > size || seg[i].filesz > size - seg[i].offset) return -ENOEXEC;
        if (seg[i].type == PT_INTERP) {
            if (!seg[i].filesz || image[seg[i].offset + seg[i].filesz - 1] != '\0') return -ENOEXEC;
            out->interpreter = (const char *)image + seg[i].offset;
        }
        if (seg[i].type != PT_LOAD) continue;
        uint64_t start = base + seg[i].vaddr, end = start + seg[i].memsz;
        if (seg[i].filesz > seg[i].memsz || end < start || end > STACK_TOP - STACK_SIZE) return -ENOEXEC;
        if ((seg[i].offset ^ seg[i].vaddr) & (PAGE_SIZE - 1)) return -ENOEXEC;
    }

    uint64_t top = 0;
    int last_prot = 0;
    for (int i = 0; i < h->phnum; i++) {
        if (seg[i].type == PT_PHDR) out->phdr = base + seg[i].vaddr;
        if (seg[i].type != PT_LOAD || !seg[i].memsz) continue;
        uint64_t vaddr = base + seg[i].vaddr, first = page_down(vaddr);
        uint64_t start = first, end = page_up(vaddr + seg[i].memsz);
        int prot = segment_prot(seg[i].flags);
        if (start < top) {
            // It begins in the last page of the segment before. That page
            // gets both sets of permissions, and this segment's part of it
            // is put in place now.
            uint64_t shared_end = top < end ? top : end, data_end = vaddr + seg[i].filesz, mem_end = vaddr + seg[i].memsz;
            vma_protect(start, shared_end, PROT_READ | PROT_WRITE);
            memcpy((void *)vaddr, image + seg[i].offset, data_end < shared_end ? seg[i].filesz : shared_end - vaddr);
            if (data_end < shared_end) memset((void *)data_end, 0, (mem_end < shared_end ? mem_end : shared_end) - data_end);
            vma_protect(start, shared_end, prot | last_prot);
            start = shared_end;
        }
        if (start < end) {
            // The file's bytes run from the start of the segment's first
            // page to the end of what the file holds for it.
            uint64_t skipped = start - first, file_bytes = (vaddr - first) + seg[i].filesz;
            uint64_t file_len = file_bytes > skipped ? file_bytes - skipped : 0;
            if (!vma_map(start, end, prot, file_len ? file : NULL, seg[i].offset - (vaddr - first) + skipped, file_len)) return -ENOMEM;
        }
        if (!out->phdr && h->phoff >= seg[i].offset && h->phoff < seg[i].offset + seg[i].filesz)
            out->phdr = vaddr + (h->phoff - seg[i].offset);
        if (end > top) top = end;
        last_prot = prot;
    }

    out->base = base;
    out->entry = base + h->entry;
    out->phnum = h->phnum;
    out->top = top;
    return 0;
}

// Lays out the stack the way the Linux ABI promises a new program: argument
// count, argument pointers, environment pointers, the auxiliary vector, and
// above them the strings themselves. Returns the initial stack pointer.
static uint64_t build_stack(int argc, char *const argv[], int envc, char *const envp[], const struct image *program, uint64_t linker_base) {
    uint64_t sp = STACK_TOP;
    uint64_t *arg_ptr = kmalloc((size_t)(argc + envc + 2) * 8), *env_ptr = arg_ptr + argc + 1;

    #define PUSH_BYTES(data, len) (sp -= (len), memcpy((void *)sp, (data), (len)), sp)
    for (int i = argc - 1; i >= 0; i--) arg_ptr[i] = PUSH_BYTES(argv[i], strlen(argv[i]) + 1);
    for (int i = envc - 1; i >= 0; i--) env_ptr[i] = PUSH_BYTES(envp[i], strlen(envp[i]) + 1);
    uint64_t platform = PUSH_BYTES("x86_64", 7);
    uint64_t random[2] = {0, 0};
    cpu_random(&random[0]);
    cpu_random(&random[1]);
    uint64_t random_ptr = PUSH_BYTES(random, sizeof random);
    #undef PUSH_BYTES

    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    const uint64_t auxv[][2] = {
        {3, program->phdr}, {4, 56}, {5, program->phnum},          // AT_PHDR, AT_PHENT, AT_PHNUM
        {6, PAGE_SIZE},                                            // AT_PAGESZ
        {7, linker_base}, {8, 0}, {9, program->entry},             // AT_BASE, AT_FLAGS, AT_ENTRY
        {11, 0}, {12, 0}, {13, 0}, {14, 0},                        // AT_UID, AT_EUID, AT_GID, AT_EGID
        {15, platform}, {16, d}, {17, 100},                        // AT_PLATFORM, AT_HWCAP, AT_CLKTCK
        {23, 0}, {25, random_ptr},                                 // AT_SECURE, AT_RANDOM
        {31, argc ? arg_ptr[0] : platform},                        // AT_EXECFN
        {0, 0},                                                    // AT_NULL
    };
    unsigned words = 1 + (unsigned)argc + 1 + (unsigned)envc + 1 + 2 * (sizeof auxv / sizeof auxv[0]);
    sp = (sp - words * 8) & ~0xfULL;  // the ABI wants it 16-byte aligned on entry

    uint64_t *out = (uint64_t *)sp;
    *out++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++) *out++ = arg_ptr[i];
    *out++ = 0;
    for (int i = 0; i < envc; i++) *out++ = env_ptr[i];
    *out++ = 0;
    memcpy(out, auxv, sizeof auxv);
    kfree(arg_ptr);
    return sp;
}

// Loads a program into the current process, whose address space must be new
// and empty, and sets its registers for the first instruction. A program
// that names a dynamic linker gets that loaded as well, and it is the
// linker that runs first: it loads the shared libraries and then jumps to
// the program.
static int load_program(inode_t *program, int argc, char *const argv[], int envc, char *const envp[], struct user_regs *regs) {
    struct image main_image, linker_image = {0};
    current->mm->mmap_next = MMAP_BASE;
    int err = map_image(program, PIE_BASE, &main_image);
    if (err) return err;
    current->mm->brk_start = current->mm->brk = main_image.top;
    if (main_image.interpreter) {
        inode_t *linker;
        if (vfs_lookup(vfs_root(), main_image.interpreter, true, &linker) != 0 || !inode_is(linker, S_IFREG)) {
            kprintf("linux: %s needs %s, which is not installed\n", current->name, main_image.interpreter);
            return -ENOENT;
        }
        err = map_image(linker, LINKER_BASE, &linker_image);
        if (err) return err;
    }
    if (!vma_add(STACK_TOP - STACK_SIZE, STACK_TOP, PROT_READ | PROT_WRITE)) return -ENOMEM;
    memset(regs, 0, sizeof *regs);
    regs->rip = main_image.interpreter ? linker_image.entry : main_image.entry;
    regs->rsp = build_stack(argc, argv, envc, envp, &main_image, linker_image.base);
    regs->cs = USER_CS;
    regs->ss = USER_DS;
    regs->rflags = 0x202;  // interrupts on: the timer must be able to take the CPU back
    return 0;
}

// ---- the process table ----

process_t *process_first(void) {
    return processes;
}

process_t *process_find(int pid) {
    for (process_t *p = processes; p; p = p->next)
        if (p->pid == pid) return p;
    return NULL;
}

bool process_alive(const process_t *p) {
    return p->state == PROC_RUNNABLE || p->state == PROC_BLOCKED;
}

// ---- stopping and continuing ----

bool process_stopped(const process_t *p) {
    const process_t *leader = process_find(p->tgid);
    return leader && leader->stopped;
}

// A stopped process keeps everything but its turns at the processor. Its
// parent hears of it, as it does when the process goes on again.
void process_stop(process_t *p, int sig) {
    process_t *leader = process_find(p->tgid);
    if (!leader || leader->stopped) return;
    leader->stopped = true;
    leader->stop_signal = sig;
    leader->stop_reported = leader->continued = false;
    signal_send(process_find(leader->ppid), 17);  // SIGCHLD
}

void process_continue(process_t *p, bool tell) {
    process_t *leader = process_find(p->tgid);
    if (!leader || !leader->stopped) return;
    leader->stopped = false;
    leader->continued = tell;
    if (tell) signal_send(process_find(leader->ppid), 17);
}

static int live_threads(int tgid) {
    int count = 0;
    for (process_t *p = processes; p; p = p->next)
        if (p->tgid == tgid && process_alive(p)) count++;
    return count;
}

static process_t *process_new(void) {
    process_t *p = kzalloc(sizeof *p);
    p->pid = next_pid++;
    p->started_us = time_us();
    process_t **tail = &processes;
    while (*tail) tail = &(*tail)->next;
    *tail = p;
    return p;
}

static void process_free(process_t *p) {
    for (process_t **link = &processes; *link; link = &(*link)->next)
        if (*link == p) {
            *link = p->next;
            break;
        }
    if (last_run == p) last_run = NULL;
    if (p->pid == p->tgid) proc_remove(p->pid);
    kfree(p);
}

// ---- address spaces ----

static mm_t *mm_new(void) {
    mm_t *mm = kzalloc(sizeof *mm);
    mm->refs = 1;
    mm->pml4 = vm_create();
    return mm;
}

// Must not be called on the address space the CPU is using.
static void mm_drop(mm_t *mm) {
    if (--mm->refs) return;
    vm_destroy(mm->pml4);
    vmas_release(mm->vmas, mm->nvmas);
    kfree(mm->vmas);
    kfree(mm);
}

// For fork: the same mappings, with its own copy of every page that has
// been touched so far.
static mm_t *mm_copy(const mm_t *from) {
    mm_t *mm = mm_new();
    mm->brk_start = from->brk_start, mm->brk = from->brk, mm->mmap_next = from->mmap_next;
    mm->vma_capacity = from->vma_capacity ? from->vma_capacity : 1;
    mm->vmas = kmalloc((size_t)mm->vma_capacity * sizeof(vma_t));
    mm->nvmas = from->nvmas;
    memcpy(mm->vmas, from->vmas, (size_t)from->nvmas * sizeof(vma_t));
    for (int i = 0; i < from->nvmas; i++) {
        const vma_t *v = &from->vmas[i];
        if (v->file) vfs_hold(v->file);
        for (uint64_t a = vm_next_present(from->pml4, v->start, v->end); a < v->end; a = vm_next_present(from->pml4, a + PAGE_SIZE, v->end)) {
            uint64_t entry = vm_entry(from->pml4, a);
            uint64_t page = pmm_alloc();
            memcpy(phys_to_virt(page), phys_to_virt(entry & 0x000ffffffffff000ULL), PAGE_SIZE);
            vm_map(mm->pml4, a, page, entry & (VM_PRESENT | VM_WRITE | VM_USER | VM_NOEXEC));
        }
    }
    return mm;
}

// ---- ending ----

// Lets go of what a thread that has ended was using. For the last thread of
// a process, that frees its memory and closes its files.
static void thread_release(process_t *p) {
    if (p->mm) mm_drop(p->mm);
    if (p->files) fs_files_drop(p->files);
    if (p->sighand && !--p->sighand->refs) kfree(p->sighand);
    p->mm = NULL, p->files = NULL, p->sighand = NULL;
}

// Clears away threads that have ended. A process that has ended keeps its
// leader's record until the parent collects it with wait().
static void reap(void) {
    reap_needed = false;
    vm_activate(vm_kernel());
    for (process_t *p = processes, *next; p; p = next) {
        next = p->next;
        if (p->state == PROC_DEAD) {
            int tgid = p->tgid;
            thread_release(p);
            process_free(p);
            // A process whose first thread ended before the others is over
            // once the others are.
            process_t *leader = process_find(tgid);
            if (leader && leader->state == PROC_LEADER_GONE && live_threads(tgid) == 0) {
                leader->state = PROC_ZOMBIE;
                reap_needed = true;
            }
        } else if (p->state == PROC_ZOMBIE && p->sighand) {
            thread_release(p);
            for (process_t *q = processes; q; q = q->next)
                if (q->ppid == p->pid) q->ppid = 0;  // its children have no parent now
            signal_send(process_find(p->ppid), SIGCHLD);
        }
    }
    // The record of a process that has ended is kept for its parent to
    // collect. One with no parent left to ask is cleared away here.
    for (process_t *p = processes; p;) {
        process_t *parent = p->ppid ? process_find(p->ppid) : NULL;
        if (p->state == PROC_ZOMBIE && !p->sighand && !p->watched && (!parent || parent->state == PROC_ZOMBIE)) {
            process_free(p);
            p = processes;
        } else {
            p = p->next;
        }
    }
    if (reap_needed) reap();
}

void process_end(process_t *p, int wait_status) {
    process_t *leader = process_find(p->tgid);
    for (process_t *q = processes; q; q = q->next)
        if (q->tgid == p->tgid && q != leader && q->state != PROC_DEAD) q->state = PROC_DEAD;
    leader->exit_status = wait_status;
    leader->state = PROC_ZOMBIE;
    reap_needed = true;
}

void process_exit(int wait_status) {
    process_end(current, wait_status);
    user_leave(0);
}

void thread_exit(int status) {
    process_t *t = current;
    // The word a thread asked to have cleared when it ends is what
    // pthread_join waits on.
    if (t->clear_child_tid && process_range_ok(t, t->clear_child_tid, 4, true)) {
        *(uint32_t *)t->clear_child_tid = 0;
        futex_wake(t->mm, t->clear_child_tid, 1, ~0u);
    }
    if (live_threads(t->tgid) <= 1) process_exit((status & 0xff) << 8);
    if (t->pid == t->tgid) {
        t->exit_status = (status & 0xff) << 8;
        t->state = PROC_LEADER_GONE;
    } else {
        t->state = PROC_DEAD;
    }
    reap_needed = true;
    user_leave(0);
}

void process_block(int wait) {
    current->state = PROC_BLOCKED;
    current->wait = wait;
}

int64_t process_wait_retry(int64_t timeout_us) {
    uint64_t now = time_us();
    if (timeout_us >= 0) {
        if (!current->timeout_at) current->timeout_at = now + (uint64_t)timeout_us;
        else if (now >= current->timeout_at) {
            current->timeout_at = 0;
            return 0;
        }
    }
    process_block(WAIT_RETRY);
    return -ERESTARTSYS;
}

// Some drivers are built to use SSE, and a program's floating-point
// registers must come through a system call or interrupt untouched.
void process_poll(void) {
    static uint8_t saved[512] __attribute__((aligned(16)));
    __asm__ volatile("fxsave %0" : "=m"(saved));
    poll_devices();
    __asm__ volatile("fxrstor %0" : : "m"(saved));
    tty_poll();
}

static void set_exe(process_t *p, const char *path) {
    memset(p->exe, 0, sizeof p->exe);
    for (size_t i = 0; i < sizeof p->exe - 1 && path[i]; i++) p->exe[i] = path[i];
    if (p->pid == p->tgid) proc_set_exe(p->pid, p->exe);
}

// Keeps the arguments a program was started with, for /proc/PID/cmdline.
static void set_cmdline(process_t *p, int argc, char *const argv[]) {
    size_t n = 0;
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]) + 1;
        if (n + len > sizeof p->cmdline) break;
        memcpy(p->cmdline + n, argv[i], len);
        n += len;
    }
    p->cmdline_len = (uint16_t)n;
}

void process_sleep(uint64_t until) {
    current->state = PROC_BLOCKED;
    current->wait = WAIT_SLEEP;
    current->sleep_until = until;
}

void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip) {
    if (!in_user) panic("fault while setting up a process: %s at 0x%lx", what, addr);
    linux_note("linux: %s (%d): %s (address 0x%lx, at 0x%lx)\n", current->name, current->pid, what, addr, rip);
    process_exit(signal);
}

// ---- clone, exec, wait ----

// Makes a new thread or process: fork, vfork and pthread_create all come
// here, differing in the flags that say what the new one shares with its
// maker.
int64_t process_clone(struct user_regs *r, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
    if ((flags & CLONE_THREAD) && (flags & (CLONE_VM | CLONE_SIGHAND)) != (CLONE_VM | CLONE_SIGHAND)) return -EINVAL;
    process_t *parent = current, *child = process_new();
    int pid = child->pid;
    process_t *next = child->next;
    memcpy(child, parent, sizeof *child);
    child->next = next;
    child->pid = pid;
    if (!(flags & CLONE_THREAD)) {
        child->tgid = pid;
        child->ppid = parent->tgid;
        proc_add(pid);
        proc_set_exe(pid, child->exe);
    }
    child->stopped = child->stop_reported = child->continued = false;
    child->cpu_us = 0;
    child->started_us = time_us();
    child->state = PROC_RUNNABLE;
    child->watched = false;
    child->pending = 0;
    child->vfork_done = child->restarting = child->in_sigsuspend = false;
    child->timeout_at = 0;
    child->clear_child_tid = 0;
    child->alarm_at = child->alarm_every = 0;  // timers are not inherited, and belong to a process's first thread
    memset(child->timers, 0, sizeof child->timers);
    child->regs = *r;
    child->regs.rax = 0;  // the new one sees the call return 0
    if (stack) child->regs.rsp = stack;
    if (flags & CLONE_SETTLS) child->fs_base = tls;
    __asm__ volatile("fxsave %0" : "=m"(child->fpu));

    if (flags & CLONE_VM) child->mm->refs++;
    else child->mm = mm_copy(parent->mm);
    if (flags & CLONE_FILES) child->files->refs++;
    else child->files = fs_files_copy(parent->files);
    if (flags & CLONE_SIGHAND) {
        child->sighand->refs++;
    } else {
        child->sighand = kmalloc(sizeof *child->sighand);
        memcpy(child->sighand, parent->sighand, sizeof *child->sighand);
        child->sighand->refs = 1;
    }

    if ((flags & CLONE_PARENT_SETTID) && process_range_ok(parent, parent_tid, 4, true)) *(int *)parent_tid = pid;
    if (flags & CLONE_CHILD_CLEARTID) child->clear_child_tid = child_tid;
    if ((flags & CLONE_CHILD_SETTID) && process_range_ok(child, child_tid, 4, true)) {
        if (flags & CLONE_VM) {
            *(int *)child_tid = pid;
        } else {
            // Into the child's own memory, which is not the active address space.
            uint64_t entry = vm_entry(child->mm->pml4, child_tid);
            if (entry & VM_PRESENT) memcpy((char *)phys_to_virt(entry & 0x000ffffffffff000ULL) + (child_tid & 0xfff), &pid, 4);
        }
    }
    if (flags & CLONE_VFORK) {  // the parent rests until the child has called exec or exited
        parent->state = PROC_BLOCKED;
        parent->wait = WAIT_VFORK;
        parent->wait_pid = pid;
    }
    return pid;
}

// Copies a NULL-terminated array of strings in from the program.
static int copy_strings(uint64_t user_array, char ***out, int *count) {
    enum { MAX = 4096 };
    char **list = kzalloc((MAX + 4) * sizeof(char *));
    int n = 0, err = 0;
    for (; user_array && !err; n++) {
        if (!process_range_ok(current, user_array + (uint64_t)n * 8, 8, false)) { err = -EFAULT; break; }
        uint64_t s = ((const uint64_t *)user_array)[n];
        if (!s) break;
        if (n == MAX) { err = -E2BIG; break; }
        uint64_t len = 0;
        while (process_range_ok(current, s + len, 1, false) && ((const char *)s)[len]) len++;
        if (!process_range_ok(current, s + len, 1, false)) { err = -EFAULT; break; }
        list[n] = memcpy(kmalloc(len + 1), (const char *)s, len + 1);
    }
    if (err) {
        for (int i = 0; i < n; i++) kfree(list[i]);
        kfree(list);
        return err;
    }
    *out = list;
    *count = n;
    return 0;
}

static void free_strings(char **list, int count) {
    for (int i = 0; i < count; i++) kfree(list[i]);
    kfree(list);
}

// Finds the file to load for a program. For a script that starts with "#!"
// that is the interpreter its first line names, and the arguments (a list
// of allocated strings, which may be replaced) get the interpreter and the
// script's path put in front, as the interpreter expects.
static int find_executable(const char *name, inode_t *dir, bool search, char ***argv, int *argc, inode_t **program, char *real_path) {
    static char interpreter[256];
    for (int depth = 0; depth < 5; depth++) {
        int err = fs_find_program(name, dir, search, program, real_path);
        if (err) return err;
        const char *text = (const char *)(*program)->data;
        uint64_t size = (*program)->size;
        if (size < 3 || text[0] != '#' || text[1] != '!') return 0;

        // "#!interpreter", optionally followed by one argument for it.
        char line[256];
        uint64_t n = 0;
        for (; n < sizeof line - 1 && 2 + n < size && text[2 + n] != '\n'; n++) line[n] = text[2 + n];
        line[n] = '\0';
        vfs_release(*program);
        while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r')) line[--n] = '\0';
        char *start = line;
        while (*start == ' ' || *start == '\t') start++;
        if (!*start) return -ENOEXEC;
        char *arg = start;
        while (*arg && *arg != ' ' && *arg != '\t') arg++;
        if (*arg) {
            *arg++ = '\0';
            while (*arg == ' ' || *arg == '\t') arg++;
        }

        char **list = kzalloc((size_t)(*argc + 4) * sizeof(char *));
        int count = 0;
        list[count++] = kstrdup(start);
        if (*arg) list[count++] = kstrdup(arg);
        list[count++] = kstrdup(search ? real_path : name);
        for (int i = 1; i < *argc; i++) list[count++] = (*argv)[i];
        if (*argc > 0) kfree((*argv)[0]);
        kfree(*argv);
        *argv = list;
        *argc = count;
        ksnprintf(interpreter, sizeof interpreter, "%s", start);
        name = interpreter;
        search = false;
    }
    return -ELOOP;
}

int64_t process_exec(struct user_regs *r, uint64_t path, uint64_t argv_ptr, uint64_t envp_ptr) {
    static char name[4096], real_path[4096];
    uint64_t len = 0;
    while (len < sizeof name - 1 && process_range_ok(current, path + len, 1, false) && ((const char *)path)[len]) len++;
    if (!process_range_ok(current, path + len, 1, false)) return -EFAULT;
    memcpy(name, (const char *)path, len);
    name[len] = '\0';

    char **argv, **envp;
    int argc, envc;
    int err = copy_strings(argv_ptr, &argv, &argc);
    if (err) return err;
    err = copy_strings(envp_ptr, &envp, &envc);
    if (err) {
        free_strings(argv, argc);
        return err;
    }

    inode_t *program;
    err = find_executable(name, current->files->cwd, false, &argv, &argc, &program, real_path);
    if (!err) {
        // Build the new image in an address space of its own, so that a
        // program that cannot be loaded leaves its caller running, and so
        // that one sharing its memory (after vfork) leaves the other's alone.
        mm_t *old = current->mm;
        current->mm = mm_new();
        vm_activate(current->mm->pml4);
        struct user_regs fresh;
        err = load_program(program, argc, argv, envc, envp, &fresh);
        if (err) {
            mm_t *failed = current->mm;
            current->mm = old;
            vm_activate(old->pml4);
            mm_drop(failed);
        } else {
            mm_drop(old);
            // Of a process with several threads only this one carries on,
            // as the process itself.
            process_t *leader = process_find(current->tgid);
            for (process_t *q = processes; q; q = q->next)
                if (q->tgid == current->tgid && q != current && q->state != PROC_DEAD) {
                    q->state = PROC_DEAD;
                    reap_needed = true;
                }
            if (leader != current) {
                leader->pid = current->pid;
                current->pid = current->tgid;
                current->watched = leader->watched;
                leader->watched = false;
            }
            if (current->sighand->refs > 1) {
                sighand_t *own = kmalloc(sizeof *own);
                memcpy(own, current->sighand, sizeof *own);
                own->refs = 1;
                current->sighand->refs--;
                current->sighand = own;
            }
            *r = fresh;
            const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
            memset(current->name, 0, sizeof current->name);
            for (size_t i = 0; i < sizeof current->name - 1 && base[i]; i++) current->name[i] = base[i];
            set_exe(current, real_path);
            set_cmdline(current, argc, argv);
            memset(current->timers, 0, sizeof current->timers);  // (timers do not outlast the program that made them)
            vfs_set_link("/proc/self/exe", real_path);
            exe_tgid = current->tgid;
            fs_files_exec(current);
            signal_reset_for_exec(current);
            current->fs_base = 0;
            current->clear_child_tid = 0;
            current->vfork_done = true;
            wrmsr(MSR_FS_BASE, 0);
            uint32_t mxcsr = 0x1f80;
            __asm__ volatile("fninit; ldmxcsr %0" : : "m"(mxcsr));
        }
        vfs_release(program);
    }
    free_strings(argv, argc);
    free_strings(envp, envc);
    return err ? err : -EKEEPREGS;
}

int64_t process_wait(int64_t pid, uint64_t status, int options) {
    bool any = false;
    for (process_t *p = processes; p; p = p->next) {
        if (p->pid != p->tgid || p->ppid != current->tgid) continue;  // processes, not their threads
        if (pid > 0 && p->pid != pid) continue;
        if (pid == 0 && p->pgid != current->pgid) continue;
        if (pid < -1 && p->pgid != -pid) continue;
        any = true;
        if (status && !process_range_ok(current, status, 4, true)) return -EFAULT;
        if (p->state != PROC_ZOMBIE) {
            // A child that has stopped, or gone on again, is news to a
            // caller that asked for such (WUNTRACED, WCONTINUED).
            if ((options & 2) && p->stopped && !p->stop_reported) {
                p->stop_reported = true;
                if (status) *(int *)status = 0x7f | p->stop_signal << 8;
                return p->pid;
            }
            if ((options & 8) && p->continued) {
                p->continued = false;
                if (status) *(int *)status = 0xffff;
                return p->pid;
            }
            continue;
        }
        if (status) *(int *)status = p->exit_status;
        int reaped = p->pid;
        process_free(p);
        return reaped;
    }
    if (!any) return -ECHILD;
    if (options & 1) return 0;  // WNOHANG
    current->wait_options = options;
    process_block(WAIT_CHILD);
    return -ERESTARTSYS;
}

// ---- alarms ----

uint64_t process_set_alarm(uint64_t first_us, uint64_t every_us, uint64_t *was_every) {
    process_t *leader = process_find(current->tgid);
    uint64_t now = time_us(), left = leader->alarm_at > now ? leader->alarm_at - now : leader->alarm_at ? 1 : 0;
    if (was_every) *was_every = leader->alarm_every;
    leader->alarm_at = first_us ? now + first_us : 0;
    leader->alarm_every = first_us ? every_us : 0;
    return left;
}

// ---- timers made with timer_create ----

static struct process_timer *timer_of(int id) {
    process_t *leader = process_find(current->tgid);
    if (id < 0 || id >= (int)(sizeof leader->timers / sizeof leader->timers[0]) || !leader->timers[id].used) return NULL;
    return &leader->timers[id];
}

// How far the clock a timer runs on is ahead of the one that starts at
// boot: a time given "absolutely" is on the timer's clock.
static int64_t clock_ahead_us(int clock) {
    return clock == 0 || clock == 8 ? (int64_t)rtc_now_us() - (int64_t)time_us() : 0;  // CLOCK_REALTIME and its alarm twin
}

int64_t process_timer_create(int clock, uint64_t event, uint64_t id_out) {
    // A sigevent: a value (8 bytes), the signal, how to notify, and for
    // notifying one thread, which.
    enum { SIGEV_SIGNAL, SIGEV_NONE, SIGEV_THREAD, SIGEV_THREAD_ID = 4 };
    int signo = 14, notify = SIGEV_SIGNAL, tid = 0;  // by default: SIGALRM to the process
    if (event) {
        if (!process_range_ok(current, event, 24, false)) return -EFAULT;
        signo = ((const int *)event)[2], notify = ((const int *)event)[3], tid = ((const int *)event)[4];
    }
    if (!process_range_ok(current, id_out, 4, true)) return -EFAULT;
    if (notify != SIGEV_SIGNAL && notify != SIGEV_NONE && notify != SIGEV_THREAD_ID) return -EINVAL;
    if (notify != SIGEV_NONE && (signo < 1 || signo > 64)) return -EINVAL;
    process_t *leader = process_find(current->tgid);
    for (int id = 0; id < (int)(sizeof leader->timers / sizeof leader->timers[0]); id++) {
        struct process_timer *timer = &leader->timers[id];
        if (timer->used) continue;
        *timer = (struct process_timer){.used = true, .signo = notify == SIGEV_NONE ? 0 : signo, .tid = notify == SIGEV_THREAD_ID ? tid : 0, .clock = clock};
        *(int *)id_out = id;
        return 0;
    }
    return -EAGAIN;
}

// An itimerspec is the interval and then the time to the first expiry,
// each as seconds and nanoseconds.
static void timer_report(const struct process_timer *timer, uint64_t value) {
    uint64_t now = time_us(), left = timer->at > now ? timer->at - now : timer->at ? 1 : 0;
    int64_t *v = (int64_t *)value;
    v[0] = (int64_t)(timer->every / 1000000), v[1] = (int64_t)(timer->every % 1000000 * 1000);
    v[2] = (int64_t)(left / 1000000), v[3] = (int64_t)(left % 1000000 * 1000);
}

int64_t process_timer_gettime(int id, uint64_t value) {
    struct process_timer *timer = timer_of(id);
    if (!timer) return -EINVAL;
    if (!process_range_ok(current, value, 32, true)) return -EFAULT;
    timer_report(timer, value);
    return 0;
}

int64_t process_timer_settime(int id, int flags, uint64_t new_value, uint64_t old_value) {
    struct process_timer *timer = timer_of(id);
    if (!timer) return -EINVAL;
    if (!process_range_ok(current, new_value, 32, false) || (old_value && !process_range_ok(current, old_value, 32, true))) return -EFAULT;
    const int64_t *v = (const int64_t *)new_value;
    int64_t every = v[0] * 1000000 + v[1] / 1000, first = v[2] * 1000000 + (v[3] + 999) / 1000;
    if (old_value) timer_report(timer, old_value);
    if (first <= 0 && !(v[2] || v[3])) {
        timer->at = timer->every = 0;  // all zero: the timer is stopped
        return 0;
    }
    int64_t now = (int64_t)time_us(), at = (flags & 1) ? first - clock_ahead_us(timer->clock) : now + first;  // 1: TIMER_ABSTIME
    timer->at = at > now ? (uint64_t)at : (uint64_t)now;
    if (!timer->at) timer->at = 1;
    timer->every = every > 0 ? (uint64_t)every : 0;
    return 0;
}

int64_t process_timer_delete(int id) {
    struct process_timer *timer = timer_of(id);
    if (!timer) return -EINVAL;
    timer->used = false;
    timer->at = 0;
    return 0;
}

static void check_alarms(void) {
    uint64_t now = time_us();
    for (process_t *p = processes; p; p = p->next) {
        if (p->pid != p->tgid || p->state == PROC_ZOMBIE) continue;
        if (p->alarm_at && now >= p->alarm_at) {
            p->alarm_at = p->alarm_every ? now + p->alarm_every : 0;
            signal_send(p, 14);  // SIGALRM
        }
        for (unsigned i = 0; i < sizeof p->timers / sizeof p->timers[0]; i++) {
            struct process_timer *timer = &p->timers[i];
            if (!timer->used || !timer->at || now < timer->at) continue;
            timer->at = timer->every ? now + timer->every : 0;
            process_t *thread = timer->tid ? process_find(timer->tid) : NULL;
            if (timer->signo) signal_send(thread && thread->tgid == p->tgid ? thread : p, timer->signo);
        }
    }
}

// ---- the scheduler ----

static bool has_children(const process_t *p, bool zombie_only) {
    for (process_t *q = processes; q; q = q->next)
        if (q->ppid == p->tgid && q->pid == q->tgid && (!zombie_only || q->state == PROC_ZOMBIE)) return true;
    return false;
}

// Has a child news of the kind a waiting parent asked for, besides ending?
static bool child_news(const process_t *p) {
    for (process_t *q = processes; q; q = q->next) {
        if (q->ppid != p->tgid || q->pid != q->tgid) continue;
        if ((p->wait_options & 2) && q->stopped && !q->stop_reported) return true;
        if ((p->wait_options & 8) && q->continued) return true;
    }
    return false;
}

// Has whatever a blocked thread was waiting for happened?
static bool wait_over(process_t *p) {
    if (signal_deliverable(p)) return true;
    switch (p->wait) {
    case WAIT_CHILD: return has_children(p, true) || !has_children(p, false) || child_news(p);
    case WAIT_TTY: return tty_readable(p->console);
    case WAIT_SLEEP: return time_us() >= p->sleep_until;
    case WAIT_VFORK: {
        process_t *child = process_find(p->wait_pid);
        return !child || child->vfork_done || !process_alive(child);
    }
    case WAIT_FUTEX:
        if (p->futex_woken) return true;
        if (p->sleep_until && time_us() >= p->sleep_until) {
            p->regs.rax = (uint64_t)-ETIMEDOUT;
            return true;
        }
        return false;
    case WAIT_SIGNAL: return false;
    }
    return true;  // WAIT_RETRY: let it look again
}

static bool wants_cpu(process_t *p) {
    if (p->state != PROC_RUNNABLE && p->state != PROC_BLOCKED) return false;
    if (process_stopped(p)) return false;
    return p->state == PROC_RUNNABLE || wait_over(p);
}

// Round robin: the next thread after the one that ran last.
static bool picked_from_waiting;  // the thread pick() last returned was blocked until then

static process_t *pick(void) {
    process_t *start = last_run && last_run->next ? last_run->next : processes;
    process_t *p = start;
    do {
        if (wants_cpu(p)) {
            picked_from_waiting = p->state == PROC_BLOCKED;
            p->state = PROC_RUNNABLE;
            return p;
        }
        p = p->next ? p->next : processes;
    } while (p != start);
    return NULL;
}

void timer_interrupt(struct user_regs *r) {
    apic_end_of_interrupt();
    process_poll();
    check_alarms();
    // Step aside if anyone else can run, or a signal is waiting for this one.
    bool yield = signal_deliverable(current);
    for (process_t *p = processes; p && !yield; p = p->next)
        if (p != current && wants_cpu(p)) yield = true;
    if (yield) {
        current->regs = *r;
        user_leave(0);
    }
}

bool linux_step(void) {
    static uint8_t kernel_fpu[512] __attribute__((aligned(16)));
    static bool stepping;
    if (stepping || !processes) return false;
    stepping = true;
    if (reap_needed) reap();
    check_alarms();
    // One turn each for however many threads there are at this moment.
    int turns = 0;
    for (process_t *p = processes; p; p = p->next) turns++;
    bool ran = false;
    for (; turns > 0; turns--) {
        process_t *p = pick();
        if (!p) break;
        // Whoever called has floating-point state of its own (the built-in
        // Python does), which the programs must not disturb.
        if (!ran) __asm__ volatile("fxsave %0" : "=m"(kernel_fpu));
        ran = true;
        current = p;
        vm_activate(p->mm->pml4);
        if (signal_deliver(p)) {
            if (p->tgid != exe_tgid) {
                vfs_set_link("/proc/self/exe", p->exe);
                exe_tgid = p->tgid;
            }
            wrmsr(MSR_FS_BASE, p->fs_base);
            __asm__ volatile("fxrstor %0" : : "m"(p->fpu));
            in_user = true;
            uint64_t began = time_us();
            user_enter(&p->regs);
            p->cpu_us += time_us() - began;
            in_user = false;
            __asm__ volatile("fxsave %0" : "=m"(p->fpu));
        } else if (picked_from_waiting && process_alive(p) && process_stopped(p)) {
            // Stopped by the signal that woke it: whatever it was waiting
            // for, it is still waiting for when it is continued.
            p->state = PROC_BLOCKED;
        }
        current = NULL;
        last_run = p;
        if (reap_needed) reap();
    }
    if (ran) {
        vm_activate(vm_kernel());
        __asm__ volatile("fxrstor %0" : : "m"(kernel_fpu));
    }
    stepping = false;
    return ran;
}

void linux_init(void) {
    user_entry_stack = (uint64_t)entry_stack + sizeof entry_stack;
    gdt_set_interrupt_stack(user_entry_stack);
    apic_init();

    // Turn the syscall instruction on, and say where it goes. On the way in
    // the CPU clears the flags named in the mask: interrupts, direction, trap.
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SYSCALL | EFER_NOEXEC);
    wrmsr(MSR_STAR, ((uint64_t)KERNEL_CS << 32) | ((uint64_t)KERNEL_DS << 48));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, 0x700);

    // The timer runs from now on. It only ever interrupts a program in user
    // mode: the kernel itself keeps interrupts off.
    apic_timer_start(TIMER_HZ);
}

int linux_spawn(int console, int argc, const char *const argv[], const char *directory) {
    // The environment programs start with. SHELL names bash if there is
    // one: some programs insist on it.
    static const char *env[] = {"PATH=/usr/local/bin:/usr/bin:/bin", "HOME=/root",  "USER=root",    "LOGNAME=root",
                                "TERM=xterm-256color", "COLORTERM=truecolor", "LANG=C.UTF-8", "SHELL=/bin/sh"};
    static char real_path[4096];
    if (argc < 1) return -EINVAL;
    inode_t *bash, *dir;
    env[sizeof env / sizeof env[0] - 1] = vfs_lookup(vfs_root(), "/bin/bash", true, &bash) == 0 ? "SHELL=/bin/bash" : "SHELL=/bin/sh";

    char **args = kzalloc((size_t)(argc + 1) * sizeof(char *));
    for (int i = 0; i < argc; i++) args[i] = kstrdup(argv[i]);
    inode_t *program;
    int err = find_executable(argv[0], vfs_root(), true, &args, &argc, &program, real_path);
    if (err) {
        free_strings(args, argc);
        return err;
    }

    process_t *p = process_new();
    p->tgid = p->pgid = p->sid = p->pid;
    p->console = console;
    p->watched = true;
    const char *base = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    for (size_t i = 0; i < sizeof p->name - 1 && base[i]; i++) p->name[i] = base[i];
    proc_add(p->pid);
    set_exe(p, real_path);
    set_cmdline(p, argc, args);
    // A clean floating-point state for it, without losing the caller's.
    static uint8_t caller_fpu[512] __attribute__((aligned(16)));
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile("fxsave %0; fninit; ldmxcsr %1" : "=m"(caller_fpu) : "m"(mxcsr));
    __asm__ volatile("fxsave %0" : "=m"(p->fpu));
    __asm__ volatile("fxrstor %0" : : "m"(caller_fpu));
    p->mm = mm_new();
    p->sighand = kzalloc(sizeof *p->sighand);
    p->sighand->refs = 1;
    tty_reset(console, p->pgid);
    fs_files_init(p);
    if (directory && vfs_lookup(vfs_root(), directory, true, &dir) == 0 && inode_is(dir, S_IFDIR)) {
        vfs_release(p->files->cwd);
        p->files->cwd = dir;
        vfs_hold(dir);
    }

    current = p;
    vm_activate(p->mm->pml4);
    err = load_program(program, argc, args, sizeof env / sizeof env[0], (char *const *)env, &p->regs);
    current = NULL;
    vm_activate(vm_kernel());
    vfs_release(program);
    free_strings(args, argc);
    if (err) {
        tty_reset(console, 0);
        thread_release(p);
        process_free(p);
        return err;
    }
    return p->pid;
}

bool linux_collect(int pid, int *status) {
    process_t *p = process_find(pid);
    if (p && (p->state != PROC_ZOMBIE || p->sighand)) return false;  // still going, or not cleared away yet
    if (p) {
        int wait_status = p->exit_status;
        *status = (wait_status & 0x7f) ? 128 + (wait_status & 0x7f) : (wait_status >> 8) & 0xff;
        process_free(p);
    } else {
        *status = 255;  // gone without trace
    }
    return true;
}

void linux_end_session(int session) {
    for (process_t *p = processes; p; p = p->next)
        if (p->sid == session && p->pid == p->tgid && p->state != PROC_ZOMBIE && p->state != PROC_DEAD) process_end(p, 9);
    if (reap_needed) reap();
}

int linux_run(const char *name, int argc, const char *const argv[]) {
    (void)name;
    int pid = linux_spawn(CONSOLE_PYTHON, argc, argv, NULL), status = 0;
    if (pid < 0) return pid;
    for (;;) {
        poll_devices();
        tty_poll();
        consoles_tick();
        bool busy = linux_step();
        if (linux_collect(pid, &status)) break;
        if (!busy) cpu_pause();
    }
    linux_end_session(pid);
    store_flush();
    tty_reset(CONSOLE_PYTHON, 0);
    fbcon_reset_modes(CONSOLE_PYTHON);
    if (status == 128 + 2) kputc('\n');  // ended by Ctrl-C: leave the "^C" on a line of its own
    return status;
}
