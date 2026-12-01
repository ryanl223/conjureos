// lwIP configuration for ConjureOS: MicroPython's common settings, sized
// for a machine with memory to spare instead of a microcontroller.
#pragma once
#include <stdint.h>

#define LWIP_IPV4 1
#define LWIP_IPV6 0

#define MEM_SIZE          (4 * 1024 * 1024)
#define TCP_MSS           (1460)
#define TCP_WND           (32 * TCP_MSS)
#define TCP_SND_BUF       (16 * TCP_MSS)
#define MEMP_NUM_TCP_SEG  (256)
#define PBUF_POOL_SIZE    (256)
#define MEMP_NUM_PBUF     (64)
#define MEMP_NUM_TCP_PCB        (128)
#define MEMP_NUM_TCP_PCB_LISTEN (16)

// 127.0.0.1, and a machine's connections to its own address.
#define LWIP_HAVE_LOOPIF        1
#define LWIP_NETIF_LOOPBACK     1
#define LWIP_LOOPBACK_MAX_PBUFS 64

uint32_t conjure_rand32(void);
#define LWIP_RAND() conjure_rand32()

#include "extmod/lwip-include/lwipopts_common.h"

// The Linux socket layer needs more UDP endpoints than MicroPython allows for.
#undef MEMP_NUM_UDP_PCB
#define MEMP_NUM_UDP_PCB (48)
