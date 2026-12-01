#pragma once
#include <stdbool.h>
#include <stdint.h>

// TCP and UDP endpoints for the kernel, on top of the lwIP stack. This is
// what the Linux socket calls are built on (linux/socket.c). Nothing here
// waits: a call that cannot make progress returns -EAGAIN.
//
// Addresses are IPv4, as 32-bit values in network byte order; ports are in
// host byte order. Errors are negative Linux errno values.
//
// The implementation is built with the network stack, which uses SSE, so a
// caller running on behalf of a program must save and restore that
// program's floating-point state around these calls.

typedef struct ksock ksock_t;

enum { KSOCK_STREAM = 1, KSOCK_DGRAM = 2 };
enum { KSOCK_REUSEADDR = 1, KSOCK_NODELAY, KSOCK_KEEPALIVE, KSOCK_BROADCAST };

bool ksock_available(void);  // is there a network at all?
ksock_t *ksock_new(int type);
void ksock_close(ksock_t *s);
int ksock_bind(ksock_t *s, uint32_t ip, uint16_t port);
int ksock_connect(ksock_t *s, uint32_t ip, uint16_t port);  // TCP: only starts it; see ksock_connecting
bool ksock_connecting(const ksock_t *s);
int ksock_listen(ksock_t *s, int backlog);
ksock_t *ksock_accept(ksock_t *s);  // NULL if nobody is waiting
// to_ip of 0 means the connected peer. from_ip and from_port may be NULL.
int64_t ksock_send(ksock_t *s, const void *buf, uint64_t len, uint32_t to_ip, uint16_t to_port);
int64_t ksock_recv(ksock_t *s, void *buf, uint64_t len, bool peek, uint32_t *from_ip, uint16_t *from_port);
uint32_t ksock_pending(const ksock_t *s);  // bytes that could be read now (UDP: in the next datagram)
int ksock_poll(ksock_t *s);                // POLLIN (1), POLLOUT (4), POLLERR (8), POLLHUP (16)
int ksock_take_error(ksock_t *s);          // the error waiting to be reported, as a positive errno; clears it
void ksock_shutdown(ksock_t *s, bool reading, bool writing);
void ksock_option(ksock_t *s, int option, bool on);
void ksock_names(const ksock_t *s, uint32_t *local_ip, uint16_t *local_port, uint32_t *peer_ip, uint16_t *peer_port);
uint32_t *ksock_activity(ksock_t *s);      // goes up whenever something arrives or changes
uint32_t ksock_dns_server(void);           // 0 if none is known
uint32_t ksock_address(void);              // this machine's address, or 0 while it has none
uint32_t ksock_gateway(void);              // and the way out of its network
