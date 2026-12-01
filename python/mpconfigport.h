// MicroPython configuration for ConjureOS.
#include <alloca.h>
#include <stdint.h>

// Start from the feature set of a well-equipped microcontroller board, then
// turn off what needs operating system services ConjureOS does not have yet
// (files, sockets, an event loop).
#define MICROPY_CONFIG_ROM_LEVEL (MICROPY_CONFIG_ROM_LEVEL_EXTRA_FEATURES)
#define MICROPY_PY_OS               (0)
#define MICROPY_PY_SELECT           (0)
#define MICROPY_PY_ASYNCIO          (0)
#define MICROPY_PY_SYS_STDIO_BUFFER (0)

#define MICROPY_ENABLE_GC           (1)
#define MICROPY_HELPER_REPL         (1)
#define MICROPY_FLOAT_IMPL          (MICROPY_FLOAT_IMPL_DOUBLE)
#define MICROPY_LONGINT_IMPL        (MICROPY_LONGINT_IMPL_MPZ)
#define MICROPY_ERROR_REPORTING     (MICROPY_ERROR_REPORTING_DETAILED)
#define MICROPY_USE_INTERNAL_ERRNO  (1)
#define MICROPY_STACK_CHECK_MARGIN  (16 * 1024)

// Convert half-precision floats in software; the compiler's native type
// would need its runtime library.
#define MICROPY_FLOAT_USE_NATIVE_FLT16 (0)

// time: ticks and sleeps only; there is no clock to read the date from yet.
#define MICROPY_PY_TIME                             (1)
#define MICROPY_PY_TIME_GMTIME_LOCALTIME_MKTIME     (0)
#define MICROPY_PY_TIME_TIME_TIME_NS                (0)

uint32_t conjure_random_seed(void);
#define MICROPY_PY_RANDOM_SEED_INIT_FUNC (conjure_random_seed())

// Loops in Python code call this now and then, which keeps USB serviced and
// lets Ctrl-C stop a script that never returns to the prompt.
void conjure_vm_hook(void);
#define MICROPY_VM_HOOK_LOOP conjure_vm_hook();

void conjure_wait(void);
#define MICROPY_INTERNAL_WFE(timeout_ms) conjure_wait()

// Networking: the lwIP stack gives Python its socket module.
#define MICROPY_PY_NETWORK                  (1)
#define MICROPY_PY_NETWORK_HOSTNAME_DEFAULT "conjureos"
#define MICROPY_PY_SOCKET                   (1)

// TLS: Mbed TLS allocates from the Python heap, in blocks the collector
// must not move or free behind its back.
#define MICROPY_TRACKED_ALLOC               (1)

extern const char conjure_help_text[];
#define MICROPY_PY_BUILTINS_HELP_TEXT conjure_help_text

#define MICROPY_PY_SYS_PLATFORM          "conjureos"
#define MICROPY_HW_BOARD_NAME            "ConjureOS"
#define MICROPY_HW_MCU_NAME              "x86_64"
#define MICROPY_BANNER_NAME_AND_VERSION  "MicroPython " MICROPY_VERSION_STRING

typedef long mp_off_t;

#define MP_STATE_PORT MP_STATE_VM
