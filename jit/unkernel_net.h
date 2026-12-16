/* A user-mode network for a sandbox's kwnet device: the guest's Ethernet frames end here, and its
 * TCP connections, UDP flows and DNS queries go on through ordinary sockets of this process. It
 * needs no privileges and nobody outside can connect to the guest.
 *
 *   10.0.2.0/24   the virtual subnet       10.0.2.3    DNS, answered by the host's resolver
 *   10.0.2.2      the gateway              10.0.2.15   the guest, by DHCP
 *
 * The addresses and behaviour are those of unkernel's own host (js/core/net.ts). */
#ifndef CW_UNKERNEL_NET_H
#define CW_UNKERNEL_NET_H
#include <stddef.h>
#include <stdint.h>

typedef struct UsNet UsNet;

typedef struct {
    uint64_t tx_frames, rx_frames, tcp, udp, dns, dropped;
} UsNetStats;

/* Starts the network's thread. `ready` is called on it when frames wait for the guest. With
 * `host_loopback` the gateway's ports are those of the host's 127.0.0.1; otherwise the host's
 * loopback is out of the guest's reach. NULL: no memory or no thread. */
UsNet *us_net_create(int host_loopback, void (*ready)(void *), void *arg);
/* Ends every connection. `ready` is not called any more once this returns. */
void us_net_destroy(UsNet *net, UsNetStats *stats);
void us_net_mac(uint8_t mac[6]);
/* A frame from the guest; it is copied. */
void us_net_send(UsNet *net, const uint8_t *frame, size_t len);
/* The next frame for the guest: its length (0: none), and taking it (buf NULL: drop it). */
size_t us_net_rx_len(UsNet *net);
size_t us_net_recv(UsNet *net, uint8_t *buf, size_t max);
#endif
