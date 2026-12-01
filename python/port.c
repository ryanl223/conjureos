// Runs MicroPython on ConjureOS: memory, console, timing and module loading.

#include <math.h>
#include <string.h>

#include "py/builtin.h"
#include "py/compile.h"
#include "py/cstack.h"
#include "py/gc.h"
#include "py/lexer.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "py/stream.h"
#include "shared/runtime/gchelper.h"
#include "shared/runtime/interrupt_char.h"
#include "shared/runtime/pyexec.h"

#include "boot.h"
#include "conjure.h"
#include "console.h"
#include "cpu.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "python.h"
#include "time.h"
#include "poll.h"

extern const mp_obj_module_t conjure_module;

// All Python objects live here.
static char heap[32 * 1024 * 1024];

const char conjure_help_text[] =
    "Welcome to ConjureOS. This prompt is MicroPython.\n"
    "\n"
    "  conjure.scripts()      list the Python scripts on the boot volume\n"
    "  conjure.run('rain')    run one of them\n"
    "  conjure.ember()        play Ember, the built-in game\n"
    "  conjure.exec('hello')  run a Linux program from the boot volume\n"
    "  conjure.run('claude')  chat with Claude; it can write programs to run here\n"
    "  help(conjure)          what the conjure module offers\n"
    "  help('modules')        everything that can be imported\n"
    "\n"
    "Ctrl-C stops a running script. Ctrl-D resets the interpreter.\n"
    "Up and Down recall earlier lines; Tab completes names.\n";

// ---- console ----

static void poll_if_due(void);

int mp_hal_stdin_rx_chr(void) {
    conjure_text_mode();
    return console_getc();
}

// For sys.stdin and sys.stdout as stream objects: the console can always be
// written to; whether a key is waiting is not something it can tell yet.
uintptr_t mp_hal_stdio_poll(uintptr_t poll_flags) {
    return poll_flags & MP_STREAM_POLL_WR;
}

mp_uint_t mp_hal_stdout_tx_strn(const char *str, size_t len) {
    for (size_t i = 0; i < len; i++) kputc(str[i]);
    // Long output would otherwise starve the keyboard: keys typed meanwhile
    // would be lost, and Ctrl-C would not get through.
    poll_if_due();
    return len;
}

// ---- time ----

mp_uint_t mp_hal_ticks_ms(void) { return time_us() / 1000; }
mp_uint_t mp_hal_ticks_us(void) { return time_us(); }
mp_uint_t mp_hal_ticks_cpu(void) { return rdtsc(); }

void mp_hal_delay_ms(mp_uint_t ms) {
    uint64_t end = time_us() + (uint64_t)ms * 1000;
    while (time_us() < end) {
        conjure_poll();
        mp_handle_pending(true);
        cpu_pause();
    }
}

void mp_hal_delay_us(mp_uint_t us) {
    udelay(us);
}

// What blocking operations (a socket waiting for data, say) call between
// checks: keep the devices serviced, and do not spin flat out.
void conjure_wait(void) {
    conjure_poll();
    cpu_pause();
}

uint32_t conjure_random_seed(void) {
    return (uint32_t)rdtsc();
}

void mp_hal_get_random(size_t n, uint8_t *buf) {
    static bool warned;
    for (size_t done = 0; done < n;) {
        uint64_t r;
        if (!cpu_random(&r)) {
            // Better than nothing, but not what keys should be made from.
            if (!warned) kprintf("random: this CPU has no RDRAND; falling back to weak randomness\n");
            warned = true;
            r = rdtsc() * 0x9e3779b97f4a7c15ULL;
        }
        for (int i = 0; i < 8 && done < n; i++) buf[done++] = r >> (8 * i);
    }
}

// ---- keeping the machine alive while Python runs ----

static bool ctrl_c_was_down;

static bool ctrl_c_down(void) {
    return (input_key_down(KEY_LCTRL) || input_key_down(KEY_RCTRL)) && input_key_down(KEY_A + 2);
}

// A Ctrl-C that something else has already acted on (a Linux program it
// ended, say) should not go on to interrupt Python as well.
void conjure_ctrl_c_handled(void) {
    ctrl_c_was_down = ctrl_c_down();
}

void conjure_poll(void) {
    poll_devices();
    bool down = ctrl_c_down();
    if (down && !ctrl_c_was_down && mp_interrupt_char == 3) {
        input_flush();  // the keystroke itself should not reach the prompt as well
        mp_sched_keyboard_interrupt();
    }
    ctrl_c_was_down = down;
}

// Polls, but no more often than every 2 ms.
static void poll_if_due(void) {
    static uint64_t next;
    uint64_t now = time_us();
    if (now < next) return;
    next = now + 2000;
    conjure_poll();
}

void conjure_vm_hook(void) {
    static unsigned calls;
    if ((++calls & 0xff) == 0) poll_if_due();
}

// ---- importing: scripts are files the bootloader loaded for us ----

static const char *find_script(const char *path, uint64_t *size) {
    while (*path == '.' || *path == '/') path++;
    for (unsigned i = 0; i < boot_file_count(); i++)
        if (strcmp(boot_file_name(i), path) == 0) return boot_file_data(i, size);
    return NULL;
}

mp_import_stat_t mp_import_stat(const char *path) {
    uint64_t size;
    return find_script(path, &size) ? MP_IMPORT_STAT_FILE : MP_IMPORT_STAT_NO_EXIST;
}

mp_lexer_t *mp_lexer_new_from_file(qstr filename) {
    uint64_t size;
    const char *data = find_script(qstr_str(filename), &size);
    if (!data) mp_raise_OSError(MP_ENOENT);
    return mp_lexer_new_from_str_len(filename, data, size, 0);
}

// ---- memory ----

void gc_collect(void) {
    gc_collect_start();
    gc_helper_collect_regs_and_stack();
    gc_collect_end();
}

// ---- things the C library would normally provide ----

void nlr_jump_fail(void *val) {
    (void)val;
    panic("python: exception raised with nothing to catch it");
}

void abort(void) {
    panic("python: abort() called");
}

double sqrt(double x) {
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

double fabs(double x) {
    return __builtin_fabs(x);
}

double copysign(double x, double y) {
    return __builtin_copysign(x, y);
}

double log2(double x) {
    return log(x) * 1.44269504088896340736;  // 1 / ln 2
}

// open() exists as a name because the io module refers to it, but there is
// no filesystem behind it yet.
static mp_obj_t conjure_open(size_t n_args, const mp_obj_t *args, mp_map_t *kwargs) {
    (void)n_args, (void)args, (void)kwargs;
    mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("there is no filesystem yet"));
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 1, conjure_open);

// ---- entry ----

void python_main(void) {
    conjure_net_init();
    for (;;) {
        // The stack was handed over by the bootloader; leave a margin for
        // what kmain already used and for the kernel functions Python calls.
        mp_cstack_init_with_sp_here(boot_stack_size() - 64 * 1024);
        gc_init(heap, heap + sizeof heap);
        mp_init();
        // The conjure module is there without an import, like a shell builtin.
        mp_store_global(MP_QSTR_conjure, MP_OBJ_FROM_PTR(&conjure_module));
        pyexec_friendly_repl();  // returns on Ctrl-D
        mp_deinit();
        conjure_text_mode();
        kprintf("Interpreter reset.\n");
    }
}
