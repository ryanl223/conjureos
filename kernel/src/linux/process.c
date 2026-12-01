#include "linux/process.h"
#include "arch/gdt.h"
#include "cpu.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "mm.h"

// The user half of the address space: the lower 128 TiB.
#define USER_TOP    0x0000800000000000ULL
#define STACK_TOP   0x00007ffffffff000ULL
#define STACK_SIZE  (8ULL << 20)
#define MMAP_BASE   0x0000100000000000ULL  // mappings are handed out upwards from here
#define PIE_BASE    0x0000555555554000ULL  // where position-independent executables go

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_FIXED_NOREPLACE 0x100000

#define MAX_VMAS 1024

// A stretch of the address space the process may use. Pages inside one are
// given real memory the first time they are touched.
typedef struct {
    uint64_t start, end;
    int prot;
} vma_t;

static struct {
    bool active;
    char name[64];
    uint64_t pml4;
    vma_t vmas[MAX_VMAS];  // sorted by address, never overlapping
    int nvmas;
    uint64_t brk_start, brk;
    uint64_t mmap_next;
} proc;

// The stack used while handling a system call or an exception that came from
// user mode. The assembly entry code reads user_entry_stack.
static uint8_t entry_stack[256 * 1024] __attribute__((aligned(16)));
uint64_t user_entry_stack;

int user_enter(const struct user_regs *regs);
_Noreturn void user_leave(int status);
void syscall_entry(void);

// ---- the list of mappings ----

static uint64_t page_down(uint64_t v) { return v & ~(PAGE_SIZE - 1); }
static uint64_t page_up(uint64_t v) { return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }

static uint64_t pte_flags(int prot) {
    return VM_PRESENT | VM_USER | ((prot & PROT_WRITE) ? VM_WRITE : 0) | ((prot & PROT_EXEC) ? 0 : VM_NOEXEC);
}

static int vma_find(uint64_t addr) {
    for (int i = 0; i < proc.nvmas; i++)
        if (addr >= proc.vmas[i].start && addr < proc.vmas[i].end) return i;
    return -1;
}

static bool vma_insert(int at, vma_t v) {
    if (proc.nvmas == MAX_VMAS) return false;
    memmove(&proc.vmas[at + 1], &proc.vmas[at], (size_t)(proc.nvmas - at) * sizeof(vma_t));
    proc.vmas[at] = v;
    proc.nvmas++;
    return true;
}

static void vma_delete(int at) {
    memmove(&proc.vmas[at], &proc.vmas[at + 1], (size_t)(proc.nvmas - at - 1) * sizeof(vma_t));
    proc.nvmas--;
}

// If addr falls inside a mapping, cuts that mapping in two there, so that
// what follows can deal in whole mappings.
static bool vma_split(uint64_t addr) {
    int i = vma_find(addr);
    if (i < 0 || proc.vmas[i].start == addr) return true;
    vma_t upper = {addr, proc.vmas[i].end, proc.vmas[i].prot};
    proc.vmas[i].end = addr;
    return vma_insert(i + 1, upper);
}

static void release_pages(uint64_t start, uint64_t end) {
    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        uint64_t phys = vm_unmap(proc.pml4, a);
        if (phys) pmm_free(phys);
    }
}

static bool vma_remove(uint64_t start, uint64_t end) {
    if (!vma_split(start) || !vma_split(end)) return false;
    for (int i = 0; i < proc.nvmas;) {
        if (proc.vmas[i].start >= start && proc.vmas[i].end <= end) {
            release_pages(proc.vmas[i].start, proc.vmas[i].end);
            vma_delete(i);
        } else {
            i++;
        }
    }
    return true;
}

static bool vma_overlaps(uint64_t start, uint64_t end) {
    for (int i = 0; i < proc.nvmas; i++)
        if (proc.vmas[i].start < end && proc.vmas[i].end > start) return true;
    return false;
}

// Adds a mapping, replacing whatever was in that range.
static bool vma_add(uint64_t start, uint64_t end, int prot) {
    if (!vma_remove(start, end)) return false;
    int at = 0;
    while (at < proc.nvmas && proc.vmas[at].start < start) at++;
    // Grow a neighbour instead where possible; heaps grow a page at a time.
    if (at > 0 && proc.vmas[at - 1].end == start && proc.vmas[at - 1].prot == prot) {
        proc.vmas[at - 1].end = end;
        return true;
    }
    return vma_insert(at, (vma_t){start, end, prot});
}

static bool vma_protect(uint64_t start, uint64_t end, int prot) {
    if (!vma_split(start) || !vma_split(end)) return false;
    for (int i = 0; i < proc.nvmas; i++) {
        vma_t *v = &proc.vmas[i];
        if (v->start < start || v->end > end) continue;
        v->prot = prot;
        // Pages already present keep their memory but get the new permissions.
        for (uint64_t a = v->start; a < v->end; a += PAGE_SIZE) {
            if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) {
                uint64_t phys = vm_unmap(proc.pml4, a);
                if (phys) pmm_free(phys);
            } else {
                vm_reprotect(proc.pml4, a, pte_flags(prot));
            }
        }
    }
    return true;
}

bool linux_page_fault(uint64_t addr, uint64_t error) {
    if (!proc.active || addr >= USER_TOP) return false;
    if (error & 1) return false;  // the page is there: this is a permission violation
    int i = vma_find(addr);
    if (i < 0) return false;
    int prot = proc.vmas[i].prot;
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return false;
    if ((error & 2) && !(prot & PROT_WRITE)) return false;
    vm_map(proc.pml4, page_down(addr), pmm_alloc(), pte_flags(prot));
    return true;
}

bool linux_owns_fault(uint64_t addr, bool from_user) {
    return proc.active && (from_user || addr < USER_TOP);
}

// ---- memory system calls ----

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
        addr = proc.mmap_next;
        if (len > STACK_TOP - STACK_SIZE - addr) return -ENOMEM;
        proc.mmap_next += len + PAGE_SIZE;
    }
    if (!file) return vma_add(addr, addr + len, prot) ? (int64_t)addr : -ENOMEM;

    // A file mapping gets its own copy of that part of the file, made now.
    // Changes are therefore never written back, even for a shared mapping.
    if (!vma_add(addr, addr + len, PROT_READ | PROT_WRITE)) return -ENOMEM;
    if (offset < file->size) {
        uint64_t n = file->size - offset < len ? file->size - offset : len;
        memcpy((void *)addr, file->data + offset, n);
    }
    if (prot != (PROT_READ | PROT_WRITE)) vma_protect(addr, addr + len, prot);
    return (int64_t)addr;
}

int64_t linux_munmap(uint64_t addr, uint64_t len) {
    if ((addr & (PAGE_SIZE - 1)) || !len || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    return vma_remove(addr, addr + page_up(len)) ? 0 : -ENOMEM;
}

int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot) {
    if ((addr & (PAGE_SIZE - 1)) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    return vma_protect(addr, addr + page_up(len), prot) ? 0 : -ENOMEM;
}

int64_t linux_brk(uint64_t addr) {
    if (addr < proc.brk_start || addr >= MMAP_BASE) return proc.brk;
    uint64_t old_end = page_up(proc.brk), new_end = page_up(addr);
    if (new_end > old_end) {
        if (vma_overlaps(old_end, new_end) || !vma_add(old_end, new_end, PROT_READ | PROT_WRITE)) return proc.brk;
    } else if (new_end < old_end) {
        vma_remove(new_end, old_end);
    }
    proc.brk = addr;
    return addr;
}

const char *linux_name(void) {
    return proc.name;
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

// Maps the executable into the (already active) address space. On success
// fills in where it starts and where its program headers ended up.
static int load_elf(const uint8_t *image, uint64_t size, uint64_t *entry, uint64_t *phdr, uint64_t *phnum) {
    const struct elf_header *h = (const void *)image;
    if (size < sizeof *h || memcmp(h->ident, "\x7f" "ELF", 4) != 0 || h->ident[4] != 2 || h->machine != 62) return -ENOEXEC;
    if (h->type != ET_EXEC && h->type != ET_DYN) return -ENOEXEC;
    if (h->phentsize != sizeof(struct elf_segment) || h->phoff > size || h->phnum > (size - h->phoff) / sizeof(struct elf_segment))
        return -ENOEXEC;
    const struct elf_segment *seg = (const void *)(image + h->phoff);
    uint64_t base = h->type == ET_DYN ? PIE_BASE : 0;

    for (int i = 0; i < h->phnum; i++) {
        if (seg[i].type == PT_INTERP) {
            kprintf("linux: %s is dynamically linked, which is not supported yet\n", proc.name);
            return -ENOEXEC;
        }
        if (seg[i].type != PT_LOAD) continue;
        if (seg[i].offset > size || seg[i].filesz > size - seg[i].offset || seg[i].filesz > seg[i].memsz) return -ENOEXEC;
        uint64_t start = base + seg[i].vaddr, end = start + seg[i].memsz;
        if (end < start || end > MMAP_BASE) return -ENOEXEC;
    }

    // First everything writable, so that the contents can be copied in...
    *phdr = 0;
    uint64_t top = 0;
    for (int i = 0; i < h->phnum; i++) {
        if (seg[i].type == PT_PHDR) *phdr = base + seg[i].vaddr;
        if (seg[i].type != PT_LOAD || !seg[i].memsz) continue;
        uint64_t start = page_down(base + seg[i].vaddr), end = page_up(base + seg[i].vaddr + seg[i].memsz);
        if (start < top) start = top;  // shares its first page with the segment before
        if (start < end && !vma_add(start, end, PROT_READ | PROT_WRITE)) return -ENOMEM;
        memcpy((void *)(base + seg[i].vaddr), image + seg[i].offset, seg[i].filesz);
        if (!*phdr && h->phoff >= seg[i].offset && h->phoff < seg[i].offset + seg[i].filesz)
            *phdr = base + seg[i].vaddr + (h->phoff - seg[i].offset);
        if (end > top) top = end;
    }
    // ...then the permissions each segment asks for. A page shared by two
    // segments gets both sets.
    uint64_t done = 0;
    int last_prot = 0;
    for (int i = 0; i < h->phnum; i++) {
        if (seg[i].type != PT_LOAD || !seg[i].memsz) continue;
        uint64_t start = page_down(base + seg[i].vaddr), end = page_up(base + seg[i].vaddr + seg[i].memsz);
        int prot = segment_prot(seg[i].flags);
        if (start < done) {
            vma_protect(start, done, prot | last_prot);
            start = done;
        }
        if (start < end) vma_protect(start, end, prot);
        done = end;
        last_prot = prot;
    }

    *entry = base + h->entry;
    *phnum = h->phnum;
    proc.brk_start = proc.brk = top;
    return 0;
}

// Lays out the stack the way the Linux ABI promises a new program: argument
// count, argument pointers, environment pointers, the auxiliary vector, and
// above them the strings themselves. Returns the initial stack pointer.
static uint64_t build_stack(int argc, const char *const argv[], uint64_t entry, uint64_t phdr, uint64_t phnum) {
    static const char *const env[] = {"PATH=/bin:/usr/bin", "HOME=/", "TERM=dumb", "USER=root"};
    enum { NENV = sizeof env / sizeof env[0] };
    uint64_t sp = STACK_TOP;
    uint64_t arg_ptr[64], env_ptr[NENV];
    if (argc > 64) argc = 64;

    #define PUSH_BYTES(data, len) (sp -= (len), memcpy((void *)sp, (data), (len)), sp)
    for (int i = argc - 1; i >= 0; i--) arg_ptr[i] = PUSH_BYTES(argv[i], strlen(argv[i]) + 1);
    for (int i = NENV - 1; i >= 0; i--) env_ptr[i] = PUSH_BYTES(env[i], strlen(env[i]) + 1);
    uint64_t platform = PUSH_BYTES("x86_64", 7);
    uint64_t random[2] = {0, 0};
    cpu_random(&random[0]);
    cpu_random(&random[1]);
    uint64_t random_ptr = PUSH_BYTES(random, sizeof random);
    #undef PUSH_BYTES

    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    const uint64_t auxv[][2] = {
        {3, phdr}, {4, sizeof(struct elf_segment)}, {5, phnum},  // AT_PHDR, AT_PHENT, AT_PHNUM
        {6, PAGE_SIZE},                                            // AT_PAGESZ
        {7, 0}, {8, 0}, {9, entry},                                // AT_BASE, AT_FLAGS, AT_ENTRY
        {11, 0}, {12, 0}, {13, 0}, {14, 0},                        // AT_UID, AT_EUID, AT_GID, AT_EGID
        {15, platform}, {16, d}, {17, 100},                        // AT_PLATFORM, AT_HWCAP, AT_CLKTCK
        {23, 0}, {25, random_ptr},                                 // AT_SECURE, AT_RANDOM
        {31, argc ? arg_ptr[0] : platform},                        // AT_EXECFN
        {0, 0},                                                    // AT_NULL
    };
    unsigned words = 1 + (unsigned)argc + 1 + NENV + 1 + 2 * (sizeof auxv / sizeof auxv[0]);
    sp = (sp - words * 8) & ~0xfULL;  // the ABI wants it 16-byte aligned on entry

    uint64_t *out = (uint64_t *)sp;
    *out++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++) *out++ = arg_ptr[i];
    *out++ = 0;
    for (int i = 0; i < NENV; i++) *out++ = env_ptr[i];
    *out++ = 0;
    memcpy(out, auxv, sizeof auxv);
    return sp;
}

// ---- running ----

void linux_init(void) {
    user_entry_stack = (uint64_t)entry_stack + sizeof entry_stack;
    gdt_set_interrupt_stack(user_entry_stack);

    // Turn the syscall instruction on, and say where it goes. On the way in
    // the CPU clears the flags named in the mask: interrupts, direction, trap.
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SYSCALL | EFER_NOEXEC);
    wrmsr(MSR_STAR, ((uint64_t)KERNEL_CS << 32) | ((uint64_t)KERNEL_DS << 48));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, 0x700);
}

int linux_run(const char *name, int argc, const char *const argv[]) {
    if (proc.active) return -EBUSY;
    inode_t *program;
    static char real_path[4096];
    int found = fs_find_program(name, &program, real_path);
    if (found) return found;
    vfs_set_link("/proc/self/exe", real_path);
    const uint8_t *image = program->data;
    uint64_t size = program->size;

    memset(&proc, 0, sizeof proc);
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
    for (size_t i = 0; i < sizeof proc.name - 1 && base[i]; i++) proc.name[i] = base[i];
    fs_process_start();
    proc.mmap_next = MMAP_BASE;
    proc.pml4 = vm_create();
    proc.active = true;
    vm_activate(proc.pml4);

    uint64_t entry = 0, phdr = 0, phnum = 0;
    int status = load_elf(image, size, &entry, &phdr, &phnum);
    if (status == 0 && !vma_add(STACK_TOP - STACK_SIZE, STACK_TOP, PROT_READ | PROT_WRITE)) status = -ENOMEM;
    if (status == 0) {
        struct user_regs regs = {0};
        regs.rip = entry;
        regs.rsp = build_stack(argc, argv, entry, phdr, phnum);
        regs.cs = USER_CS;
        regs.ss = USER_DS;
        regs.rflags = 0x2;  // interrupts stay off in user mode until the kernel has any to deliver

        // The kernel's own floating-point state has to survive whatever the
        // program does with the FPU; the program starts with a clean one.
        static uint8_t saved_fpu[512] __attribute__((aligned(16)));
        uint32_t mxcsr = 0x1f80;
        __asm__ volatile("fxsave %0; fninit; ldmxcsr %1" : "=m"(saved_fpu) : "m"(mxcsr));
        wrmsr(MSR_FS_BASE, 0);
        status = user_enter(&regs);
        __asm__ volatile("fxrstor %0" : : "m"(saved_fpu));
    }

    vm_activate(vm_kernel());
    vm_destroy(proc.pml4);
    fs_process_end();
    vfs_release(program);
    proc.active = false;
    return status;
}

void linux_exit(int status) {
    user_leave(status);
}

void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip) {
    kprintf("linux: %s: %s (address 0x%lx, at 0x%lx)\n", proc.name, what, addr, rip);
    user_leave(128 + signal);
}
