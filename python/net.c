// Connects lwIP, the TCP/IP stack, to the network card driver in the kernel.

#include <string.h>

#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"
#include "py/mphal.h"
#include "py/obj.h"
#include "py/runtime.h"

#include "conjure.h"
#include "cpu.h"
#include "io.h"
#include "lib.h"
#include "net/nic.h"
#include "poll.h"
#include "time.h"

static struct netif netif;
static bool started, in_poll, announced;

// lwIP's clock, in milliseconds.
u32_t sys_now(void) {
    return time_us() / 1000;
}

uint32_t conjure_rand32(void) {
    uint64_t r;
    if (!cpu_random(&r)) r = rdtsc() * 0x9e3779b97f4a7c15ULL;
    return r >> 32;
}

static err_t link_output(struct netif *n, struct pbuf *p) {
    (void)n;
    static uint8_t frame[1600];
    if (p->tot_len > sizeof frame) return ERR_BUF;
    pbuf_copy_partial(p, frame, p->tot_len, 0);
    nic_send(frame, p->tot_len);
    return ERR_OK;
}

static err_t netif_setup(struct netif *n) {
    n->name[0] = 'e';
    n->name[1] = 'n';
    n->hostname = "conjureos";
    n->mtu = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, nic_mac(), 6);
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_IGMP;
    n->output = etharp_output;
    n->linkoutput = link_output;
    return ERR_OK;
}

// Feeds received frames to lwIP and runs its timers. Registered with
// poll_devices(), so it runs wherever the system waits.
static void net_poll(void) {
    if (in_poll) return;  // lwIP is not reentrant
    in_poll = true;
    static uint8_t frame[2048];
    size_t len;
    for (int budget = 32; budget && (len = nic_receive(frame, sizeof frame)); budget--) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, len, PBUF_POOL);
        if (!p) break;
        pbuf_take(p, frame, len);
        if (netif.input(p, &netif) != ERR_OK) pbuf_free(p);
    }
    netif_poll_all();  // delivers what the machine sent to itself
    sys_check_timeouts();
    if (!announced && dhcp_supplied_address(&netif)) {
        announced = true;
        kprintf("net: address %s", ip4addr_ntoa(netif_ip4_addr(&netif)));
        kprintf(", gateway %s", ip4addr_ntoa(netif_ip4_gw(&netif)));
        kprintf(", DNS %s\n", ipaddr_ntoa(dns_getserver(0)));
    }
    in_poll = false;
}

bool conjure_net_started(void) {
    return started;
}

void conjure_net_init(void) {
    if (started || !nic_present()) return;
    started = true;
    lwip_init();
    netif_add(&netif, NULL, NULL, NULL, NULL, netif_setup, ethernet_input);
    netif_set_default(&netif);
    netif_set_up(&netif);
    netif_set_link_up(&netif);
    dhcp_start(&netif);
    poll_add(net_poll);

    // Usually answered within a few milliseconds; do not hold the boot up
    // for long if there is no DHCP server.
    for (uint64_t end = time_us() + 1500000; !announced && time_us() < end;) poll_devices();
}

// net(): (address, gateway, dns) once the network is configured, else None.
static mp_obj_t conjure_net(void) {
    if (!started || !dhcp_supplied_address(&netif)) return mp_const_none;
    mp_obj_t items[3] = {
        mp_obj_new_str_from_cstr(ip4addr_ntoa(netif_ip4_addr(&netif))),
        mp_obj_new_str_from_cstr(ip4addr_ntoa(netif_ip4_gw(&netif))),
        mp_obj_new_str_from_cstr(ipaddr_ntoa(dns_getserver(0))),
    };
    return mp_obj_new_tuple(3, items);
}
MP_DEFINE_CONST_FUN_OBJ_0(conjure_net_obj, conjure_net);
