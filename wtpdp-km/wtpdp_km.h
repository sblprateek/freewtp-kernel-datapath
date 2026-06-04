/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wtpdp_km.h - shared context for the wtpdp_km in-kernel CAPWAP data plane
 *
 * In-kernel equivalent of the userspace wtp-dp daemon: it captures client
 * 802.3 frames on the qca-wifi VAP via a netdev rx_handler, encapsulates them
 * as CAPWAP Local-MAC / 802.3 data, and tunnels them to the AC over a kernel
 * UDP-tunnel socket; downlink is decapped and injected back onto the VAP. It
 * is driven by freeWTP over the wtpdp_km_genl.h generic-netlink contract.
 *
 * Single WTP / single session, mirroring the userspace design. The hot paths
 * (rx_handler uplink, encap_rcv downlink, keepalive timer) all run in softirq;
 * control ops (CREATE/RESET/...) run in process context under ctl_lock and use
 * the rx_handler (un)register and socket release sync points to avoid racing
 * the datapath, so the per-packet path stays lock-light.
 */
#ifndef _WTPDP_KM_H_
#define _WTPDP_KM_H_

#include <linux/types.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/mutex.h>
#include <linux/in.h>
#include <net/sock.h>
#include <net/dst_cache.h>

#include "frag.h"

#define WTPDP_KM_KEEPALIVE_SECS		25	/* < freeWTP 60s dead interval */
#define WTPDP_KM_DEFAULT_MTU		1400

/* Active CAPWAP data session toward the AC (IPv4 first cut; IPv6 = TODO). */
struct wtpdp_session {
	bool			active;
	struct socket		*sock;		/* kernel UDP tunnel socket   */
	__be32			local_ip;
	__be32			peer_ip;
	__be16			local_port;	/* our data source port (ephemeral, CGNAT) */
	__be16			peer_port;	/* AC data port (5247)        */
	struct dst_cache	dst_cache;	/* cached route to the AC     */
	u16			family;		/* AF_INET (AF_INET6 TODO)    */

	u8			sessionid[16];
	u16			mtu;
	u32			flags;
	u8			rid;
	atomic_t		fragment_id;	/* uplink frag id counter     */

	struct frag_table	*reasm;		/* downlink reassembly        */
	spinlock_t		reasm_lock;	/* guards reasm + asm_buf     */
	u8			*asm_buf;	/* reassembly output scratch  */
	struct timer_list	keepalive_timer;

	/* stats */
	atomic64_t		tx_pkts, tx_bytes, tx_frags;
	atomic64_t		rx_pkts, rx_bytes;
	atomic64_t		tx_keepalive, rx_keepalive;
	atomic64_t		drops;
};

struct wtpdp_km {
	struct net_device	*vap;		/* VAP we capture on (ref held) */
	int			vap_ifindex;
	bool			rx_registered;	/* ptype tap installed on vap   */
	struct packet_type	ptype;		/* AF_PACKET-style ETH_P_ALL tap */

	struct wtpdp_session	sess;
	struct mutex		ctl_lock;	/* serialise control ops      */

	/* Uplink is deferred out of the rx_handler (receive softirq) to a tasklet
	 * so encap + route + udp_tunnel_xmit + bridge TX does not run nested deep
	 * inside __netif_receive_skb_core. */
	struct sk_buff_head	uplink_q;
	struct tasklet_struct	uplink_tasklet;
};

extern struct wtpdp_km g_wtpdp;

/* --- tunnel.c (data plane) --- */
int  wtpdp_tunnel_create(struct wtpdp_km *w, u16 family, __be32 peer_ip,
			 __be16 peer_port, __be32 local_ip,
			 const u8 sessionid[16], u16 mtu, u32 flags, u8 rid);
void wtpdp_tunnel_reset(struct wtpdp_km *w);
int  wtpdp_tunnel_send_keepalive(struct wtpdp_km *w);
int  wtpdp_vap_attach(struct wtpdp_km *w, struct net_device *vap);
void wtpdp_vap_detach(struct wtpdp_km *w);
void wtpdp_uplink_init(struct wtpdp_km *w);
void wtpdp_uplink_fini(struct wtpdp_km *w);
int  wtpdp_ptype_rcv(struct sk_buff *skb, struct net_device *dev,
		     struct packet_type *pt, struct net_device *orig_dev);

/* --- genl.c (control) --- */
int  wtpdp_genl_register(void);
void wtpdp_genl_unregister(void);
void wtpdp_genl_notify_keepalive(struct wtpdp_km *w);

#endif /* _WTPDP_KM_H_ */
