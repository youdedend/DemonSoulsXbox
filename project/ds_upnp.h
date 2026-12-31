/* Demon's Souls co-op: ask the host's router to open the co-op ports (docs/COOP_DEV.md, "Host / Join").
 *
 * The host's game serves matchmaking on TCP+UDP 36100 and plays on UDP 3658 (PS3_NET_P2P_PORT); a friend outside
 * the house can only reach them if the router forwards them. Most home routers let a program on the LAN ask for
 * that itself: UPnP IGD (WANIPConnection / WANPPPConnection), or on Apple-style routers NAT-PMP. This asks, keeps
 * the leases renewed while the game runs, and removes what it added on the way out, so nobody has to find their
 * router's port forwarding page.
 *
 * Every call blocks on the network (bounded by timeouts, a few seconds at most): run them off the UI and game
 * threads. All are thread-safe. No dependencies beyond the system's sockets (Winsock2 + iphlpapi on Windows). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* The router's public (WAN side) IPv4 address, dotted, into out. 1 = found (from the IGD, else NAT-PMP), 0 = no
 * router answered. Classify the result before showing it: a private or shared address means the router is itself
 * behind another NAT, and opening ports on it will not let a friend in. */
int ds_upnp_external_ip(char* out, unsigned cap, unsigned timeout_ms);

/* Forward each port to this machine, the same number outside and in. lease_s is how long the router keeps them
 * (0 = until removed); a background thread renews them at half the lease until ds_upnp_close. A router that only
 * takes permanent forwardings (UPnP error 725) gets permanent ones, and why says so. 1 = every port is open to this
 * machine, 0 = at least one is not. why (may be null) gets one or two plain sentences for the player: what was
 * opened, or why not (no router answered, a port already forwarded to another device, ...). A port already
 * forwarded to another device on the LAN is reported and left alone, never taken over; one forwarded to this
 * machine under our description (left by a run that was killed) is adopted: renewed, and removed on close. Returns
 * 0 early, without opening the rest, once ds_upnp_close has been called. */
int ds_upnp_open(const unsigned short* tcp_ports, int ntcp, const unsigned short* udp_ports, int nudp,
                 unsigned lease_s, char* why, unsigned why_cap);

/* Stop renewing and remove the mappings ds_upnp_open added, and only those (a forwarding the player had set up by
 * hand before is kept), each only once the router confirms it still points here. Bounded to under 3 s in all,
 * even with a router that stopped answering (what it cannot remove then runs out with its lease) and even while a
 * ds_upnp_open on another thread is still talking to the router: that one gives up. Safe to call when nothing is
 * open, and from atexit. */
void ds_upnp_close(void);

/* What kind of IPv4 address ip is, so a launcher can warn instead of showing an address that cannot work. */
enum {
    DS_UPNP_ADDR_INVALID = 0,   /* not a dotted IPv4 address, or 0.0.0.0 */
    DS_UPNP_ADDR_PUBLIC  = 1,   /* reachable from the internet once the ports are open */
    DS_UPNP_ADDR_PRIVATE = 2,   /* 10/8, 172.16/12, 192.168/16, loopback, link-local: a router behind another router */
    DS_UPNP_ADDR_SHARED  = 3,   /* 100.64/10, carrier-grade NAT: the provider shares the address, opening ports
                                   cannot work (use Tailscale or similar) */
};
int ds_upnp_classify(const char* ip);

#ifdef __cplusplus
}
#endif
