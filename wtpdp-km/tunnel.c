// SPDX-License-Identifier: GPL-2.0
/*
 * tunnel.c - wtpdp_km data plane: 802.3 <-> CAPWAP Local-MAC tunnel (kernel)
 *
 * Uplink   (client -> AC): a per-device ptype tap (dev_add_pack, ETH_P_ALL on
 *                          the VAP's ptype_all -- the same hook AF_PACKET uses,
 *                          which is proven to work on this qca-wifi/NSS VAP; a
 *                          netdev rx_handler is NOT and crashes the NSS rx path)
 *                          copies each 802.3 frame, prepends the CAPWAP data
 *                          header, fragments to the tunnel MTU, and
 *                          udp_tunnel_xmit's it to the AC from a tasklet.
 * Downlink (AC -> client): a UDP-tunnel encap_rcv decaps CAPWAP, reassembles,
 *                          strips the header, and dev_queue_xmit's the 802.3
 *                          frame onto the VAP (qca-wifi TX, still offloaded).
 *
 * Same encap/keepalive bytes as the userspace wtp-dp (see capwap.c), so the
 * on-wire format stays compatible with the Travelping capwap-dp AC.
 *
 * FIRST-CUT NOTES (verify when building against the QSDK 5.4 kernel):
 *  - IPv4 only; IPv6 peer = -EAFNOSUPPORT for now.
 *  - per-packet route lookup (ip via udp_tunnel_xmit_skb path); a dst_cache is
 *    the obvious optimisation, as are GRO-in / GSO-out for higher throughput.
 *  - encap_rcv assumes skb->data is at the UDP header on entry (l2tp/vxlan
 *    convention) and pulls it; confirm on the target kernel.
 */
#include <linux/module.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/rtnetlink.h>
#include <linux/net.h>
#include <linux/in.h>
#include <net/ip.h>
#include <net/route.h>
#include <net/dst_cache.h>
#include <net/udp.h>
#include <net/udp_tunnel.h>
#include <net/net_namespace.h>
#include <net/inet_sock.h>

#include "wtpdp_km.h"
#include "capwap.h"
#include "frag.h"

/* Generous headroom so we can push CAPWAP + (later) UDP/IP/L2 without realloc. */
#define WTPDP_TX_HEADROOM						\
	(LL_MAX_HEADER + sizeof(struct iphdr) + sizeof(struct udphdr) +	\
	 CAPWAP_HEADER_LEN)

/* --- common egress: route + UDP/IP encap + xmit (consumes skb) ---
 *
 * Only ever called with freshly-allocated, linear skbs (keepalive and the
 * copy-based uplink below) so udp_tunnel_xmit_skb gets a clean skb.
 */
static void wtpdp_xmit(struct wtpdp_session *s, struct sk_buff *skb)
{
	struct rtable *rt;
	__be32 saddr = s->local_ip;

	if (!s->sock || !s->sock->sk) {
		atomic64_inc(&s->drops);
		kfree_skb(skb);
		return;
	}

	/* Defensive: ensure no stale routing/owner state rides along. */
	skb_dst_drop(skb);
	skb->sk = NULL;
	skb->ip_summed = CHECKSUM_NONE;

	/* Cache the route to the AC -- the tunnel is a single fixed 5-tuple, so a
	 * per-packet ip_route_output_key() is pure overhead at high pps. Both
	 * dst_cache_get_ip4() (cache hit) and ip_route_output_key() (miss) return
	 * an rtable with a ref that udp_tunnel_xmit_skb() consumes. */
	rt = dst_cache_get_ip4(&s->dst_cache, &saddr);
	if (!rt) {
		struct flowi4 fl4;

		memset(&fl4, 0, sizeof(fl4));
		fl4.flowi4_proto = IPPROTO_UDP;
		fl4.daddr = s->peer_ip;
		fl4.saddr = s->local_ip;	/* 0 => route picks source */
		fl4.fl4_dport = s->peer_port;
		fl4.fl4_sport = s->local_port;

		rt = ip_route_output_key(sock_net(s->sock->sk), &fl4);
		if (IS_ERR(rt)) {
			pr_err_ratelimited("wtpdp_km: route ->%pI4 failed: %ld\n",
					   &s->peer_ip, PTR_ERR(rt));
			atomic64_inc(&s->drops);
			kfree_skb(skb);
			return;
		}
		saddr = fl4.saddr;
		dst_cache_set_ip4(&s->dst_cache, &rt->dst, saddr);
	}

	/* udp_tunnel_xmit_skb pushes UDP+IP, scrubs, attaches rt, consumes both.
	 * Fixed TTL: ip4_dst_hoplimit() returned 1 on this route (keepalive died
	 * at the first hop); IPDEFTTL(64) is what a normal socket uses. */
	udp_tunnel_xmit_skb(rt, s->sock->sk, skb,
			    saddr, s->peer_ip,
			    0 /* tos */, IPDEFTTL,
			    0 /* df */, s->local_port, s->peer_port,
			    false /* xnet */, false /* nocheck: compute csum */);
}

/* --- uplink: VAP 802.3 -> CAPWAP ---
 *
 * Deployment-safe design: we NEVER mutate or re-transmit the rx skb (its
 * clone/headroom/GRO/frag state from the qca-wifi VAP is not ours to trust).
 * We read the 802.3 frame out of a private, linearised copy and build fresh,
 * linear CAPWAP skbs. Costs one copy; removes a whole class of skb-reuse
 * panics. Optimise to zero-copy only once the path is proven stable.
 */

/* Build a fresh CAPWAP skb for one (optionally fragmented) chunk and send it. */
static void wtpdp_tx_chunk(struct wtpdp_session *s, const u8 *frame,
			   unsigned int len, int frag, unsigned int frag_id,
			   unsigned int frag_off, int last)
{
	struct sk_buff *skb;
	u8 *hdr, *p;

	skb = alloc_skb(WTPDP_TX_HEADROOM + CAPWAP_HEADER_LEN + len, GFP_ATOMIC);
	if (!skb) {
		atomic64_inc(&s->drops);
		return;
	}
	skb_reserve(skb, WTPDP_TX_HEADROOM);
	hdr = skb_put(skb, CAPWAP_HEADER_LEN);
	capwap_build_data_header(hdr, s->rid, frag, frag_id, frag_off, last);
	p = skb_put(skb, len);
	memcpy(p, frame, len);
	wtpdp_xmit(s, skb);
}

/* Encapsulate one full linear 802.3 frame, fragmenting to the tunnel MTU. */
static void wtpdp_tx_frame(struct wtpdp_session *s, const u8 *frame,
			   unsigned int frame_len)
{
	unsigned int overhead, max_payload, frag_size, offs, frag_id;

	overhead = sizeof(struct iphdr) + sizeof(struct udphdr) + CAPWAP_HEADER_LEN;
	if (s->mtu <= overhead || frame_len < ETH_HLEN) {
		atomic64_inc(&s->drops);
		return;
	}
	max_payload = s->mtu - overhead;

	if (frame_len <= max_payload) {
		wtpdp_tx_chunk(s, frame, frame_len, 0, 0, 0, 1);
		atomic64_inc(&s->tx_pkts);
		atomic64_add(frame_len, &s->tx_bytes);
		return;
	}

	frag_size = (max_payload / 8) * 8;	/* fragment offsets are /8 */
	if (!frag_size) {
		atomic64_inc(&s->drops);
		return;
	}
	frag_id = (unsigned int)atomic_inc_return(&s->fragment_id) & 0xFFFF;
	offs = 0;
	do {
		unsigned int chunk = min(frame_len - offs, frag_size);
		int last = (offs + chunk >= frame_len);

		wtpdp_tx_chunk(s, frame + offs, chunk, 1, frag_id, offs, last);
		atomic64_inc(&s->tx_frags);
		offs += chunk;
	} while (offs < frame_len);

	atomic64_inc(&s->tx_pkts);
	atomic64_add(frame_len, &s->tx_bytes);
}

/* A queued uplink skb is an independent, linear copy of the full 802.3 frame
 * (built in the rx_handler). Just encap + tunnel it. */
static void wtpdp_uplink_one(struct wtpdp_session *s, struct sk_buff *skb)
{
	if (READ_ONCE(s->active))
		wtpdp_tx_frame(s, skb->data, skb->len);
	kfree_skb(skb);
}

static void wtpdp_uplink_tasklet_fn(unsigned long data)
{
	struct wtpdp_km *w = (struct wtpdp_km *)data;
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&w->uplink_q)))
		wtpdp_uplink_one(&w->sess, skb);
}

/* Per-device ptype tap on the VAP's ptype_all -- the exact kernel hook the
 * userspace AF_PACKET wtp-dp uses, which is proven to work on this qca-wifi/NSS
 * VAP (a netdev rx_handler is NOT: it crashes the NSS receive path). We are
 * handed a shared, read-only skb plus one reference (from deliver_skb): copy
 * the full 802.3 frame out, queue it for the tasklet to encap + tunnel, and
 * drop our reference. Never modify or hold the driver's skb. */
int wtpdp_ptype_rcv(struct sk_buff *skb, struct net_device *dev,
		    struct packet_type *pt, struct net_device *orig_dev)
{
	struct wtpdp_km *w = &g_wtpdp;
	struct sk_buff *copy;
	unsigned int mac_len, frame_len;
	u8 *dst;

	if (!READ_ONCE(w->sess.active))
		goto out;
	/* Skip our own egress (downlink injects re-appear on the TX tap) and
	 * loopback -- only tunnel ingress client traffic. */
	if (skb->pkt_type == PACKET_OUTGOING || skb->pkt_type == PACKET_LOOPBACK)
		goto out;
	if (skb_queue_len(&w->uplink_q) >= 1024) {
		atomic64_inc(&w->sess.drops);
		goto out;
	}

	/* Full 802.3 frame = L2 header (at mac_header) + payload (data..tail). */
	mac_len = skb->mac_len ? skb->mac_len : ETH_HLEN;
	if (skb_mac_header(skb) < skb->head)
		goto out;
	frame_len = mac_len + skb->len;

	copy = alloc_skb(frame_len, GFP_ATOMIC);
	if (!copy)
		goto out;
	dst = skb_put(copy, frame_len);
	memcpy(dst, skb_mac_header(skb), mac_len);		/* L2 header */
	if (skb_copy_bits(skb, 0, dst + mac_len, skb->len)) {	/* payload (frag-safe) */
		kfree_skb(copy);
		goto out;
	}

	skb_queue_tail(&w->uplink_q, copy);
	tasklet_schedule(&w->uplink_tasklet);

out:
	kfree_skb(skb);		/* release the reference deliver_skb() gave us */
	return 0;
}

void wtpdp_uplink_init(struct wtpdp_km *w)
{
	skb_queue_head_init(&w->uplink_q);
	tasklet_init(&w->uplink_tasklet, wtpdp_uplink_tasklet_fn, (unsigned long)w);
}

void wtpdp_uplink_fini(struct wtpdp_km *w)
{
	tasklet_kill(&w->uplink_tasklet);
	skb_queue_purge(&w->uplink_q);
}

/* --- downlink: CAPWAP -> VAP --- */

static void wtpdp_decap_inject(struct wtpdp_km *w, const u8 *buf, unsigned int len)
{
	struct wtpdp_session *s = &w->sess;
	struct net_device *vap = w->vap;
	unsigned int hlen, flen;
	const u8 *frame;
	struct sk_buff *skb;

	if (!vap) {
		atomic64_inc(&s->drops);
		return;
	}
	if (capwap_is_native(buf, len)) {	/* native 802.11 = not our mode */
		atomic64_inc(&s->drops);
		return;
	}
	hlen = capwap_hlen(buf, len);
	if (hlen < CAPWAP_HEADER_LEN || len < hlen) {
		atomic64_inc(&s->drops);
		return;
	}
	frame = buf + hlen;
	flen = len - hlen;
	if (flen < ETH_HLEN) {
		atomic64_inc(&s->drops);
		return;
	}

	skb = netdev_alloc_skb(vap, flen + NET_IP_ALIGN);
	if (!skb) {
		atomic64_inc(&s->drops);
		return;
	}
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, frame, flen);

	skb->dev = vap;
	skb_reset_mac_header(skb);
	/* L3 starts right after the 802.3 header. Set the network header so the TX
	 * path's tap (dev_queue_xmit_nit -- our own ptype tap is on this VAP) does
	 * not log "protocol %04x is buggy" on every injected frame. */
	skb_set_network_header(skb, ETH_HLEN);
	skb->protocol = eth_hdr(skb)->h_proto;
	skb->ip_summed = CHECKSUM_NONE;

	if (dev_queue_xmit(skb) == NET_XMIT_SUCCESS) {
		atomic64_inc(&s->rx_pkts);
		atomic64_add(flen, &s->rx_bytes);
	} else {
		atomic64_inc(&s->drops);	/* dev_queue_xmit consumed skb */
	}
}

static int wtpdp_encap_recv(struct sock *sk, struct sk_buff *skb)
{
	struct wtpdp_km *w = &g_wtpdp;
	struct wtpdp_session *s = &w->sess;
	u8 *buf;
	unsigned int n;

	if (!READ_ONCE(s->active))
		goto pass;

	/* On entry skb->data is at the UDP header (l2tp/vxlan convention). */
	if (!pskb_may_pull(skb, sizeof(struct udphdr)))
		goto pass;
	__skb_pull(skb, sizeof(struct udphdr));	/* -> CAPWAP packet */

	if (skb_linearize(skb))
		goto drop;
	buf = skb->data;
	n = skb->len;
	if (n < CAPWAP_HEADER_LEN)
		goto drop;

	if (capwap_is_keepalive(buf, n)) {
		atomic64_inc(&s->rx_keepalive);
		pr_info_ratelimited("wtpdp_km: rx data keepalive from AC -> relay EV_KEEPALIVE\n");
		wtpdp_genl_notify_keepalive(w);	/* refresh freeWTP liveness */
		goto consume;
	}

	if (capwap_is_fragment(buf, n)) {
		unsigned int outlen = 0;
		int r = -1;

		spin_lock(&s->reasm_lock);
		if (s->active && s->reasm && s->asm_buf)
			r = frag_input(s->reasm, buf, n, s->asm_buf, &outlen,
				       FRAG_MAX_SIZE + CAPWAP_HEADER_MAX);
		if (r == 1)
			wtpdp_decap_inject(w, s->asm_buf, outlen);
		spin_unlock(&s->reasm_lock);

		if (r < 0)
			atomic64_inc(&s->drops);
		goto consume;
	}

	wtpdp_decap_inject(w, buf, n);

consume:
	kfree_skb(skb);
	return 0;
drop:
	atomic64_inc(&s->drops);
	kfree_skb(skb);
	return 0;
pass:
	return 1;	/* give the datagram back to the UDP stack */
}

/* --- keepalive --- */

int wtpdp_tunnel_send_keepalive(struct wtpdp_km *w)
{
	struct wtpdp_session *s = &w->sess;
	struct sk_buff *skb;
	u8 *p;

	if (!READ_ONCE(s->active))
		return -1;

	skb = alloc_skb(WTPDP_TX_HEADROOM + CAPWAP_KEEPALIVE_LEN, GFP_ATOMIC);
	if (!skb)
		return -1;
	skb_reserve(skb, WTPDP_TX_HEADROOM);
	p = skb_put(skb, CAPWAP_KEEPALIVE_LEN);
	if (capwap_build_keepalive(s->sessionid, p, CAPWAP_KEEPALIVE_LEN) < 0) {
		kfree_skb(skb);
		return -1;
	}

	atomic64_inc(&s->tx_keepalive);
	wtpdp_xmit(s, skb);
	return 0;
}

static void wtpdp_keepalive_cb(struct timer_list *t)
{
	struct wtpdp_session *s = from_timer(s, t, keepalive_timer);

	wtpdp_tunnel_send_keepalive(&g_wtpdp);	/* re-checks active inside */
	if (READ_ONCE(s->active))
		mod_timer(&s->keepalive_timer,
			  jiffies + WTPDP_KM_KEEPALIVE_SECS * HZ);
}

/* --- VAP attach / detach (rx_handler registration) --- */

int wtpdp_vap_attach(struct wtpdp_km *w, struct net_device *vap)
{
	if (w->rx_registered)
		wtpdp_vap_detach(w);

	dev_hold(vap);
	w->vap = vap;
	w->vap_ifindex = vap->ifindex;

	/* Register the ptype tap on this VAP only (dev->ptype_all). Same hook
	 * as AF_PACKET; takes its own ptype_lock, no rtnl needed. */
	memset(&w->ptype, 0, sizeof(w->ptype));
	w->ptype.type = htons(ETH_P_ALL);
	w->ptype.dev  = vap;
	w->ptype.func = wtpdp_ptype_rcv;
	dev_add_pack(&w->ptype);

	w->rx_registered = true;
	return 0;
}

void wtpdp_vap_detach(struct wtpdp_km *w)
{
	if (!w->rx_registered)
		return;
	dev_remove_pack(&w->ptype);	/* synchronize_net() inside */
	dev_put(w->vap);
	w->vap = NULL;
	w->vap_ifindex = 0;
	w->rx_registered = false;
}

/* --- session lifecycle --- */

int wtpdp_tunnel_create(struct wtpdp_km *w, u16 family, __be32 peer_ip,
			__be16 peer_port, __be32 local_ip,
			const u8 sessionid[16], u16 mtu, u32 flags, u8 rid)
{
	struct wtpdp_session *s = &w->sess;
	struct udp_tunnel_sock_cfg tcfg;
	struct socket *sock;
	struct sockaddr_in sin;
	int err;

	if (family != AF_INET)
		return -EAFNOSUPPORT;		/* IPv6 = TODO */

	if (s->active)
		wtpdp_tunnel_reset(w);

	/* Create the data socket ourselves so we control the source port:
	 * udp_sock_create's connected socket left inet_sport=0 on this kernel,
	 * which sends from port 0 (the AC can't reply) and can't receive. */
	err = sock_create_kern(&init_net, AF_INET, SOCK_DGRAM, IPPROTO_UDP, &sock);
	if (err) {
		pr_err("wtpdp_km: sock_create_kern failed: %d\n", err);
		return err;
	}
	sock->sk->sk_reuse = SK_CAN_REUSE;	/* allow rebind on re-create */

	/* Bind to an EPHEMERAL source port (sin_port=0), NOT a fixed 5247. This
	 * mirrors the userspace wtp-dp data socket (socket()+connect(), no bind),
	 * which is the configuration that interops through CGNAT: control and data
	 * both leave from high/ephemeral ports, so the carrier-NAT maps them to the
	 * SAME public IP and the AC correlates the data channel to the control
	 * session. A fixed low port (5247) was mapped to a DIFFERENT public IP than
	 * the control channel -> AC saw "CAPWAP data from unknown WTP" -> teardown.
	 * Kept UNCONNECTED so the AC's echo demuxes to encap_rcv (a connected tunnel
	 * sock left inet_sport=0); the assigned ephemeral port is read back below
	 * and used as the udp_tunnel_xmit_skb source. */
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = local_ip;		/* INADDR_ANY ok */
	sin.sin_port = 0;			/* ephemeral, like userspace wtp-dp */
	err = kernel_bind(sock, (struct sockaddr *)&sin, sizeof(sin));
	if (err) {
		pr_err("wtpdp_km: bind ephemeral failed: %d\n", err);
		sock_release(sock);
		return err;
	}

	memset(s, 0, sizeof(*s));		/* clears stats too */
	s->sock = sock;
	s->local_ip = inet_sk(sock->sk)->inet_saddr;
	s->local_port = inet_sk(sock->sk)->inet_sport;	/* kernel-assigned ephemeral */
	pr_info("wtpdp_km: data sock bound src %pI4:%u (ephemeral) -> %pI4:%u\n",
		&s->local_ip, ntohs(s->local_port), &peer_ip, ntohs(peer_port));
	s->peer_ip = peer_ip;
	s->peer_port = peer_port;
	s->family = AF_INET;
	memcpy(s->sessionid, sessionid, 16);
	s->mtu = mtu ? mtu : WTPDP_KM_DEFAULT_MTU;
	s->flags = flags;
	s->rid = rid;
	atomic_set(&s->fragment_id, 0);
	spin_lock_init(&s->reasm_lock);

	s->reasm = frag_table_alloc();
	s->asm_buf = kvmalloc(FRAG_MAX_SIZE + CAPWAP_HEADER_MAX, GFP_KERNEL);
	if (!s->reasm || !s->asm_buf || dst_cache_init(&s->dst_cache, GFP_KERNEL)) {
		pr_err("wtpdp_km: reasm/asm_buf/dst_cache alloc failed\n");
		frag_table_free(s->reasm);
		kvfree(s->asm_buf);
		udp_tunnel_sock_release(sock);
		memset(s, 0, sizeof(*s));
		return -ENOMEM;
	}

	memset(&tcfg, 0, sizeof(tcfg));
	tcfg.sk_user_data = w;
	tcfg.encap_type = 1;
	tcfg.encap_rcv = wtpdp_encap_recv;
	setup_udp_tunnel_sock(&init_net, sock, &tcfg);

	WRITE_ONCE(s->active, true);

	timer_setup(&s->keepalive_timer, wtpdp_keepalive_cb, 0);
	mod_timer(&s->keepalive_timer, jiffies + WTPDP_KM_KEEPALIVE_SECS * HZ);

	/* Bind the data channel to the control session immediately. */
	wtpdp_tunnel_send_keepalive(w);

	pr_info("wtpdp_km: session up -> %pI4:%u (mtu %u, flags 0x%x, rid %u)\n",
		&s->peer_ip, ntohs(s->peer_port), s->mtu, s->flags, s->rid);
	return 0;
}

void wtpdp_tunnel_reset(struct wtpdp_km *w)
{
	struct wtpdp_session *s = &w->sess;

	if (!s->active)
		return;

	WRITE_ONCE(s->active, false);		/* stop datapath entry */
	skb_queue_purge(&w->uplink_q);		/* drop pending uplink frames */
	del_timer_sync(&s->keepalive_timer);

	if (s->sock) {
		udp_tunnel_sock_release(s->sock);	/* stops encap_rcv */
		s->sock = NULL;
	}
	dst_cache_destroy(&s->dst_cache);

	/* Serialise against any in-flight reassembly before freeing it. */
	spin_lock_bh(&s->reasm_lock);
	frag_table_free(s->reasm);
	s->reasm = NULL;
	kvfree(s->asm_buf);
	s->asm_buf = NULL;
	spin_unlock_bh(&s->reasm_lock);

	pr_info("wtpdp_km: session down (tx %llu pkts, rx %llu pkts)\n",
		(unsigned long long)atomic64_read(&s->tx_pkts),
		(unsigned long long)atomic64_read(&s->rx_pkts));
}
