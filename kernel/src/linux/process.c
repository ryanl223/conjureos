#include "linux/process.h"
#include "arch/apic.h"
#include "arch/gdt.h"
#include "console.h"
#include "cpu.h"
#include "heap.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "mm.h"
#include "poll.h"
#include "time.h"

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

#define CLONE_VM            0x00000100
#define CLONE_VFORK         0x00004000
#define CLONE_THREAD        0x00010000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID  0x01000000

#define SIGCHLD 17
#define TIMER_HZ 100

process_t *current;
static process_t *processes;  // every process, oldest first
static process_t *initial;    // the one linux_run started; orphans become its children
static process_t *last_run;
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
    return VM_PRESENT | VM_USER | ((prot & PROT_WRITE) ? VM_WRITE : 0) | ((prot & PROT_EXEC) ? 0 : VM_NOEXEC);
}

static int vma_find(uint64_t addr) {
    for (int i = 0; i < current->nvmas; i++)
        if (addr >= current->vmas[i].start && addr < current->vmas[i].end) return i;
    return -1;
}

static bool vma_insert(int at, vma_t v) {
    if (current->nvmas == MAX_VMAS) return false;
    memmove(&current->vmas[at + 1], &current->vmas[at], (size_t)(current->nvmas - at) * sizeof(vma_t));
    current->vmas[at] = v;
    current->nvmas++;
    return true;
}

static void vma_delete(int at) {
    memmove(&current->vmas[at], &current->vmas[at + 1], (size_t)(current->nvmas - at - 1) * sizeof(vma_t));
    current->nvmas--;
}

// If addr falls inside a mapping, cuts that mapping in two there, so that
// what follows can deal in whole mappings.
static bool vma_split(uint64_t addr) {
    int i = vma_find(addr);
    if (i < 0 || current->vmas[i].start == addr) return true;
    vma_t upper = {addr, current->vmas[i].end, current->vmas[i].prot};
    current->vmas[i].end = addr;
    return vma_insert(i + 1, upper);
}

static void release_pages(uint64_t start, uint64_t end) {
    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        uint64_t phys = vm_unmap(current->pml4, a);
        if (phys) pmm_free(phys);
    }
}

static bool vma_remove(uint64_t start, uint64_t end) {
    if (!vma_split(start) || !vma_split(end)) return false;
    for (int i = 0; i < current->nvmas;) {
        if (current->vmas[i].start >= start && current->vmas[i].end <= end) {
            release_pages(current->vmas[i].start, current->vmas[i].end);
            vma_delete(i);
        } else {
            i++;
        }
    }
    return true;
}

static bool vma_overlaps(uint64_t start, uint64_t end) {
    for (int i = 0; i < current->nvmas; i++)
        if (current->vmas[i].start < end && current->vmas[i].end > start) return true;
    return false;
}

// Adds a mapping, replacing whatever was in that range.
static bool vma_add(uint64_t start, uint64_t end, int prot) {
    if (!vma_remove(start, end)) return false;
    int at = 0;
    while (at < current->nvmas && current->vmas[at].start < start) at++;
    // Grow a neighbour instead where possible; heaps grow a page at a time.
    if (at > 0 && current->vmas[at - 1].end == start && current->vmas[at - 1].prot == prot) {
        current->vmas[at - 1].end = end;
        return true;
    }
    return vma_insert(at, (vma_t){start, end, prot});
}

static bool vma_protect(uint64_t start, uint64_t end, int prot) {
    if (!vma_split(start) || !vma_split(end)) return false;
    for (int i = 0; i < current->nvmas; i++) {
        vma_t *v = &current->vmas[i];
        if (v->start < start || v->end > end) continue;
        v->prot = prot;
        // Pages already present keep their memory but get the new permissions.
        for (uint64_t a = v->start; a < v->end; a += PAGE_SIZE) {
            if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) {
                uint64_t phys = vm_unmap(current->pml4, a);
                if (phys) pmm_free(phys);
            } else {
                vm_reprotect(current->pml4, a, pte_flags(prot));
            }
        }
    }
    return true;
}

bool linux_page_fault(uint64_t addr, uint64_t error) {
    if (!current || addr >= USER_TOP) return false;
    if (error & 1) return false;  // the page is there: this is a permission violation
    int i = vma_find(addr);
    if (i < 0) return false;
    int prot = current->vmas[i].prot;
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) return false;
    if ((error & 2) && !(prot & PROT_WRITE)) return false;
    vm_map(current->pml4, page_down(addr), pmm_alloc(), pte_flags(prot));
    return true;
}

bool linux_owns_fault(uint64_t addr, bool from_user) {
    return current && in_user && (from_user || addr < USER_TOP);
}

// Does the process have every page of this range mapped, writably if asked?
// For the places where the kernel must not find out by faulting.
bool process_range_ok(const process_t *p, uint64_t start, uint64_t len, bool write) {
    if (start >= USER_TOP || len > USER_TOP - start) return false;
    for (uint64_t a = page_down(start); a < start + len;) {
        const vma_t *v = NULL;
        for (int i = 0; i < p->nvmas; i++)
            if (a >= p->vmas[i].start && a < p->vmas[i].end) v = &p->vmas[i];
        if (!v || !(v->prot & PROT_READ) || (write && !(v->prot & PROT_WRITE))) return false;
        a = v->end;
    }
    return true;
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
        addr = current->mmap_next;
        if (len > STACK_TOP - STACK_SIZE - addr) return -ENOMEM;
        current->mmap_next += len + PAGE_SIZE;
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

int64_t linux_mremap(uint64_t old, uint64_t old_len, uint64_t new_len, int flags) {
    if ((old & (PAGE_SIZE - 1)) || !new_len || old >= USER_TOP || old_len > USER_TOP - old || new_len > USER_TOP - old) return -EINVAL;
    if (flags & ~1) return -EINVAL;  // only "may move" is understood
    old_len = page_up(old_len);
    new_len = page_up(new_len);
    int i = vma_find(old);
    if (i < 0 || current->vmas[i].end < old + old_len) return -EFAULT;
    int prot = current->vmas[i].prot;
    if (new_len <= old_len) {
        if (new_len < old_len && !vma_remove(old + new_len, old + old_len)) return -ENOMEM;
        return (int64_t)old;
    }

    // Grow it where it is if nothing is in the way.
    if (!vma_overlaps(old + old_len, old + new_len)) {
        if (!vma_add(old + old_len, old + new_len, prot)) return -ENOMEM;
        if (old >= MMAP_BASE && old + new_len + PAGE_SIZE > current->mmap_next) current->mmap_next = old + new_len + PAGE_SIZE;
        return (int64_t)old;
    }
    if (!(flags & 1)) return -ENOMEM;

    // Otherwise it goes somewhere new. The pages themselves move there;
    // nothing is copied.
    int64_t fresh = linux_mmap(0, new_len, prot, MAP_ANONYMOUS, -1, 0);
    if (fresh < 0) return fresh;
    for (uint64_t offset = 0; offset < old_len; offset += PAGE_SIZE) {
        uint64_t phys = vm_unmap(current->pml4, old + offset);
        if (phys) vm_map(current->pml4, (uint64_t)fresh + offset, phys, pte_flags(prot));
    }
    vma_remove(old, old + old_len);
    return fresh;
}

int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot) {
    if ((addr & (PAGE_SIZE - 1)) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    return vma_protect(addr, addr + page_up(len), prot) ? 0 : -ENOMEM;
}

int64_t linux_brk(uint64_t addr) {
    if (addr < current->brk_start || addr >= MMAP_BASE) return current->brk;
    uint64_t old_end = page_up(current->brk), new_end = page_up(addr);
    if (new_end > old_end) {
        if (vma_overlaps(old_end, new_end) || !vma_add(old_end, new_end, PROT_READ | PROT_WRITE)) return current->brk;
    } else if (new_end < old_end) {
        vma_remove(new_end, old_end);
    }
    current->brk = addr;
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
            kprintf("linux: %s is dynamically linked, which is not supported yet\n", current->name);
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
    current->brk_start = current->brk = top;
    return 0;
}

// Lays out the stack the way the Linux ABI promises a new program: argument
// count, argument pointers, environment pointers, the auxiliary vector, and
// above them the strings themselves. Returns the initial stack pointer.
static uint64_t build_stack(int argc, char *const argv[], int envc, char *const envp[], uint64_t entry, uint64_t phdr, uint64_t phnum) {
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
        {3, phdr}, {4, 56}, {5, phnum},                            // AT_PHDR, AT_PHENT, AT_PHNUM
        {6, PAGE_SIZE},                                            // AT_PAGESZ
        {7, 0}, {8, 0}, {9, entry},                                // AT_BASE, AT_FLAGS, AT_ENTRY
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
// and empty, and sets its registers for the first instruction.
static int load_program(inode_t *program, int argc, char *const argv[], int envc, char *const envp[], struct user_regs *regs) {
    uint64_t entry = 0, phdr = 0, phnum = 0;
    current->mmap_next = MMAP_BASE;
    int err = load_elf(program->data, program->size, &entry, &phdr, &phnum);
    if (!err && !vma_add(STACK_TOP - STACK_SIZE, STACK_TOP, PROT_READ | PROT_WRITE)) err = -ENOMEM;
    if (err) return err;
    memset(regs, 0, sizeof *regs);
    regs->rip = entry;
    regs->rsp = build_stack(argc, argv, envc, envp, entry, phdr, phnum);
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

static process_t *process_new(void) {
    process_t *p = kzalloc(sizeof *p);
    p->vmas = kmalloc(MAX_VMAS * sizeof(vma_t));
    p->pid = next_pid++;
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
    kfree(p->vmas);
    kfree(p);
}

// Gives back everything a dead process owned. What remains is the record
// its parent collects with wait(). Must not run on the process's own page
// tables.
static void process_teardown(process_t *p) {
    fs_files_close(p);
    vm_destroy(p->pml4);
    p->pml4 = 0;
    for (process_t *q = processes; q; q = q->next)
        if (q->ppid == p->pid) q->ppid = initial->pid;
    signal_send(process_find(p->ppid), SIGCHLD);
}

void process_exit(int wait_status) {
    current->exit_status = wait_status;
    current->state = PROC_ZOMBIE;
    user_leave(0);
}

void process_block(int wait, void *object) {
    current->state = PROC_BLOCKED;
    current->wait = wait;
    current->wait_object = object;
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
}

void process_sleep(uint64_t until) {
    current->state = PROC_BLOCKED;
    current->wait = WAIT_SLEEP;
    current->sleep_until = until;
}

void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip) {
    if (!in_user) panic("fault while setting up a process: %s at 0x%lx", what, addr);
    kprintf("linux: %s (%d): %s (address 0x%lx, at 0x%lx)\n", current->name, current->pid, what, addr, rip);
    process_exit(signal);
}

// ---- fork, exec, wait ----

int64_t process_fork(struct user_regs *r, uint64_t flags, uint64_t stack, uint64_t child_tid) {
    if (flags & CLONE_THREAD) return -ENOSYS;  // threads come later
    process_t *parent = current, *child = process_new();
    int pid = child->pid;
    process_t *next = child->next;
    vma_t *vmas = child->vmas;
    memcpy(child, parent, sizeof *child);
    child->next = next;
    child->vmas = vmas;
    child->pid = pid;
    child->ppid = parent->pid;
    child->pending = 0;
    child->vfork_done = false;
    child->state = PROC_RUNNABLE;
    child->regs = *r;
    child->regs.rax = 0;  // fork returns 0 in the child
    if (stack) child->regs.rsp = stack;
    __asm__ volatile("fxsave %0" : "=m"(child->fpu));

    // The child gets its own copy of every page the parent has touched. With
    // CLONE_VM a real kernel would share the memory instead; a copy behaves
    // the same for the usual case of a child that goes straight to exec.
    memcpy(child->vmas, parent->vmas, (size_t)parent->nvmas * sizeof(vma_t));
    child->pml4 = vm_create();
    for (int i = 0; i < parent->nvmas; i++)
        for (uint64_t a = parent->vmas[i].start; a < parent->vmas[i].end; a += PAGE_SIZE) {
            uint64_t entry = vm_entry(parent->pml4, a);
            if (!(entry & VM_PRESENT)) continue;
            uint64_t page = pmm_alloc();
            memcpy(phys_to_virt(page), (void *)a, PAGE_SIZE);
            vm_map(child->pml4, a, page, entry & (VM_PRESENT | VM_WRITE | VM_USER | VM_NOEXEC));
        }
    fs_files_fork(parent, child);

    if (flags & CLONE_CHILD_CLEARTID) child->clear_child_tid = child_tid;
    if ((flags & CLONE_CHILD_SETTID) && process_range_ok(child, child_tid, 4, true)) {
        // Written into the child's memory, which is not the active address space.
        uint64_t entry = vm_entry(child->pml4, child_tid);
        if (entry & VM_PRESENT) memcpy((char *)phys_to_virt(entry & 0x000ffffffffff000ULL) + (child_tid & 0xfff), &pid, 4);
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
    enum { MAX = 1024 };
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
    err = find_executable(name, current->cwd, false, &argv, &argc, &program, real_path);
    if (!err) {
        // Build the new image beside the old one, so that a program that
        // cannot be loaded leaves its caller running.
        uint64_t old_pml4 = current->pml4, old_brk_start = current->brk_start, old_brk = current->brk, old_mmap = current->mmap_next;
        vma_t *old_vmas = current->vmas;
        int old_nvmas = current->nvmas;
        current->pml4 = vm_create();
        current->vmas = kmalloc(MAX_VMAS * sizeof(vma_t));
        current->nvmas = 0;
        vm_activate(current->pml4);
        struct user_regs fresh;
        err = load_program(program, argc, argv, envc, envp, &fresh);
        if (err) {
            vm_activate(old_pml4);
            vm_destroy(current->pml4);
            kfree(current->vmas);
            current->pml4 = old_pml4, current->vmas = old_vmas, current->nvmas = old_nvmas;
            current->brk_start = old_brk_start, current->brk = old_brk, current->mmap_next = old_mmap;
        } else {
            vm_destroy(old_pml4);
            kfree(old_vmas);
            *r = fresh;
            const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
            memset(current->name, 0, sizeof current->name);
            for (size_t i = 0; i < sizeof current->name - 1 && base[i]; i++) current->name[i] = base[i];
            set_exe(current, real_path);
            vfs_set_link("/proc/self/exe", real_path);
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
        if (p->ppid != current->pid) continue;
        if (pid > 0 && p->pid != pid) continue;
        if (pid == 0 && p->pgid != current->pgid) continue;
        if (pid < -1 && p->pgid != -pid) continue;
        any = true;
        if (p->state != PROC_ZOMBIE) continue;
        if (status) {
            if (!process_range_ok(current, status, 4, true)) return -EFAULT;
            *(int *)status = p->exit_status;
        }
        int reaped = p->pid;
        process_free(p);
        return reaped;
    }
    if (!any) return -ECHILD;
    if (options & 1) return 0;  // WNOHANG
    process_block(WAIT_CHILD, NULL);
    return -ERESTARTSYS;
}

// ---- the scheduler ----

static bool has_children(const process_t *p, bool zombie_only) {
    for (process_t *q = processes; q; q = q->next)
        if (q->ppid == p->pid && (!zombie_only || q->state == PROC_ZOMBIE)) return true;
    return false;
}

// Has whatever a blocked process was waiting for happened?
static bool wait_over(process_t *p) {
    if (signal_deliverable(p)) return true;
    switch (p->wait) {
    case WAIT_CHILD: return has_children(p, true) || !has_children(p, false);
    case WAIT_PIPE: return fs_pipe_ready(p->wait_object, p->wait_write);
    case WAIT_TTY: return tty_readable();
    case WAIT_SLEEP: return time_us() >= p->sleep_until;
    case WAIT_VFORK: {
        process_t *child = process_find(p->wait_pid);
        return !child || child->vfork_done || child->state == PROC_ZOMBIE;
    }
    case WAIT_SIGNAL: return false;
    }
    return true;  // WAIT_RETRY: let it look again
}

static bool wants_cpu(process_t *p) {
    return p->state == PROC_RUNNABLE || (p->state == PROC_BLOCKED && wait_over(p));
}

// Round robin: the next process after the one that ran last.
static process_t *pick(void) {
    process_t *start = last_run && last_run->next ? last_run->next : processes;
    process_t *p = start;
    do {
        if (wants_cpu(p)) {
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
    // Step aside if anyone else can run, or a signal is waiting for this one.
    bool yield = signal_deliverable(current);
    for (process_t *p = processes; p && !yield; p = p->next)
        if (p != current && wants_cpu(p)) yield = true;
    if (yield) {
        current->regs = *r;
        user_leave(0);
    }
}

// Runs processes until the first one has exited. Returns its wait status.
static int schedule_until_exit(process_t *first) {
    uint64_t next_poll = 0;
    for (;;) {
        uint64_t now = time_us();
        if (now >= next_poll) {
            next_poll = now + 1000;
            poll_devices();
            tty_poll();
        }
        if (first->state == PROC_ZOMBIE) return first->exit_status;
        process_t *p = pick();
        if (!p) {
            cpu_pause();
            continue;
        }
        current = p;
        vm_activate(p->pml4);
        if (signal_deliver(p)) {
            if (p != last_run) vfs_set_link("/proc/self/exe", p->exe);
            wrmsr(MSR_FS_BASE, p->fs_base);
            __asm__ volatile("fxrstor %0" : : "m"(p->fpu));
            in_user = true;
            user_enter(&p->regs);
            in_user = false;
            __asm__ volatile("fxsave %0" : "=m"(p->fpu));
        }
        current = NULL;
        last_run = p;
        if (p->state == PROC_ZOMBIE && p->pml4) {
            vm_activate(vm_kernel());
            process_teardown(p);
        }
    }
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
}

int linux_run(const char *name, int argc, const char *const argv[]) {
    static const char *const env[] = {"PATH=/bin:/usr/bin", "HOME=/root", "TERM=vt100", "USER=root", "PS1=\\w # "};
    static char real_path[4096];
    if (processes) return -EBUSY;
    char **args = kzalloc((size_t)(argc + 1) * sizeof(char *));
    for (int i = 0; i < argc; i++) args[i] = kstrdup(argv[i]);
    inode_t *program;
    int err = find_executable(name, vfs_root(), true, &args, &argc, &program, real_path);
    if (err) {
        free_strings(args, argc);
        return err;
    }

    // The kernel's own floating-point state has to survive whatever the
    // programs do with the FPU; each program starts with a clean one.
    static uint8_t saved_fpu[512] __attribute__((aligned(16)));
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile("fxsave %0; fninit; ldmxcsr %1" : "=m"(saved_fpu) : "m"(mxcsr));

    process_t *p = initial = process_new();
    p->pgid = p->sid = p->pid;
    p->umask = 022;
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
    for (size_t i = 0; i < sizeof p->name - 1 && base[i]; i++) p->name[i] = base[i];
    set_exe(p, real_path);
    __asm__ volatile("fxsave %0" : "=m"(p->fpu));
    p->pml4 = vm_create();
    tty_reset(p->pgid);
    fs_files_init(p);

    current = p;
    vm_activate(p->pml4);
    err = load_program(program, argc, args, sizeof env / sizeof env[0], (char *const *)env, &p->regs);
    current = NULL;
    vfs_release(program);
    free_strings(args, argc);

    int status = err;
    if (!err) {
        console_escape_key(true);
        apic_timer_start(TIMER_HZ);
        int wait_status = schedule_until_exit(p);
        apic_timer_stop();
        console_escape_key(false);
        if ((wait_status & 0x7f) == 2) kputc('\n');  // ended by Ctrl-C: leave the "^C" on a line of its own
        status = (wait_status & 0x7f) ? 128 + (wait_status & 0x7f) : (wait_status >> 8) & 0xff;
    }

    // Whatever is left of the session goes with it.
    vm_activate(vm_kernel());
    while (processes) {
        process_t *q = processes;
        if (q->pml4) {
            q->state = PROC_ZOMBIE;
            process_teardown(q);
        }
        process_free(q);
    }
    initial = NULL;
    __asm__ volatile("fxrstor %0" : : "m"(saved_fpu));
    return status;
}
