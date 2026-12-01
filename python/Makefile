# Builds MicroPython, with the ConjureOS port in this directory, into a static
# library, using MicroPython's own build system. The top-level Makefile runs
# this with MICROPYTHON_TOP (the MicroPython source tree) and BUILD set.

include $(MICROPYTHON_TOP)/py/mkenv.mk

QSTR_DEFS = qstrdefsport.h
MICROPY_ROM_TEXT_COMPRESSION ?= 0

# Networking: lwIP and Mbed TLS, through MicroPython's integration of them.
MICROPY_PY_LWIP = 1
MICROPY_PY_SSL = 1
MICROPY_SSL_MBEDTLS = 1

include $(TOP)/py/py.mk
include $(TOP)/extmod/extmod.mk

REPO := $(abspath ..)
GCC_INCLUDE := $(shell $(CC) -print-file-name=include)

# Kernel headers are reachable only through "quoted" includes, so that names
# like time.h can never be mistaken for a C library header.
INC += -I. -Ilwip_inc -I$(TOP) -I$(BUILD) -iquote $(REPO)/kernel/src -I$(REPO)/third_party/limine

# Same machine model as the kernel, except that floating point (SSE) is
# allowed here, and the only C library is the small one in libc/.
CFLAGS += $(INC) -std=gnu11 -O2 -g -DNDEBUG -Wall \
    -ffreestanding -nostdinc -isystem $(GCC_INCLUDE) -isystem $(REPO)/libc/include \
    -fno-stack-protector -fno-stack-check -fno-PIC -fno-asynchronous-unwind-tables \
    -fcf-protection=none -fno-strict-aliasing -fno-common -fno-math-errno \
    -m64 -march=x86-64 -mno-red-zone -mcmodel=kernel

SRC_C = \
    port.c \
    mbedtls_port.c \
    modconjure.c \
    modfile.c \
    net.c \
    ksock.c \
    shared/libc/printf.c \
    shared/readline/readline.c \
    shared/runtime/gchelper_generic.c \
    shared/runtime/interrupt_char.c \
    shared/runtime/pyexec.c \
    shared/runtime/stdout_helpers.c \
    shared/runtime/sys_stdio_mphal.c

# Maths library: everything in libm_dbl except the pieces replaced by
# compiler builtins or by an instruction (see math.h and port.c).
SRC_LIBM = $(addprefix lib/libm_dbl/, \
    __cos.c __expo2.c __rem_pio2.c __rem_pio2_large.c __sin.c __tan.c \
    acos.c acosh.c asin.c asinh.c atan.c atan2.c atanh.c ceil.c \
    cos.c cosh.c erf.c exp.c expm1.c floor.c fmod.c frexp.c ldexp.c lgamma.c \
    log.c log10.c log1p.c modf.c nearbyint.c pow.c rint.c round.c scalbn.c \
    sin.c sinh.c tan.c tanh.c tgamma.c trunc.c)

# A maths function must not be compiled into a call to itself.
$(BUILD)/lib/libm_dbl/%.o: CFLAGS += -fno-builtin

SRC_QSTR += port.c modconjure.c modfile.c net.c shared/readline/readline.c shared/runtime/pyexec.c shared/runtime/sys_stdio_mphal.c

OBJ = $(PY_O)
OBJ += $(addprefix $(BUILD)/, $(SRC_C:.c=.o) $(SRC_LIBM:.c=.o))

all: lib

include $(TOP)/py/mkrules.mk
