// SPDX-License-Identifier: GPL-2.0
/*
 * genl.c - generic-netlink control plane for wtpdp_km
 *
 * freeWTP drives the in-kernel data plane over the WTPDP_GENL_NAME family.
 * Commands mirror the legacy wtp_kmod_* API 1:1 (CREATE/RESET/KEEPALIVE/
 * ADD/DEL_STATION); the received-data-keepalive event is pushed back to
 * freeWTP as a WTPDP_CMD_EV_KEEPALIVE multicast so its RUN-state liveness
 * FSM stays intact.
 *
 * NOTE: this targets the pre-5.9 genl API (family-level .policy/.maxattr),
 * matching QSDK's 5.4 kernel. On newer kernels move policy/maxattr per-op.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <net/genetlink.h>
#include <net/sock.h>
#include <net/net_namespace.h>

#include "wtpdp_km.h"
#include "wtpdp_km_genl.h"

static struct genl_family wtpdp_genl_family;

/* freeWTP's genl portid, learned from its commands. EV_KEEPALIVE is unicast
 * here rather than multicast: multicast group delivery proved unreliable
 * (genlmsg_multicast returned -ESRCH), and there is only ever one freeWTP. */
static u32 g_ctrl_portid;

static const struct nla_policy wtpdp_policy[WTPDP_ATTR_MAX + 1] = {
	[WTPDP_ATTR_IFNAME]	= { .type = NLA_NUL_STRING, .len = IFNAMSIZ - 1 },
	[WTPDP_ATTR_IFINDEX]	= { .type = NLA_U32 },
	[WTPDP_ATTR_PID]	= { .type = NLA_U32 },
	[WTPDP_ATTR_FAMILY]	= { .type = NLA_U16 },
	[WTPDP_ATTR_PEER_ADDR]	= { .type = NLA_BINARY,
				    .len = sizeof(struct sockaddr_storage) },
	[WTPDP_ATTR_LOCAL_ADDR]	= { .type = NLA_BINARY,
				    .len = sizeof(struct sockaddr_storage) },
	[WTPDP_ATTR_SESSIONID]	= { .type = NLA_BINARY, .len = 16 },
	[WTPDP_ATTR_MTU]	= { .type = NLA_U16 },
	[WTPDP_ATTR_FLAGS]	= { .type = NLA_U32 },
	[WTPDP_ATTR_STA_MAC]	= { .type = NLA_BINARY, .len = ETH_ALEN },
	[WTPDP_ATTR_STA_RADIOID] = { .type = NLA_U8 },
	[WTPDP_ATTR_STA_WLANID]	= { .type = NLA_U8 },
	[WTPDP_ATTR_STA_FLAGS]	= { .type = NLA_U32 },
	[WTPDP_ATTR_RID]	= { .type = NLA_U8 },
};

/* Resolve and attach the VAP named in IFINDEX/IFNAME, if not already bound. */
static int wtpdp_maybe_attach_vap(struct wtpdp_km *w, struct genl_info *info)
{
	struct net_device *dev = NULL;
	int err = 0;

	if (w->rx_registered)
		return 0;

	if (info->attrs[WTPDP_ATTR_IFINDEX])
		dev = dev_get_by_index(&init_net,
				       nla_get_u32(info->attrs[WTPDP_ATTR_IFINDEX]));
	else if (info->attrs[WTPDP_ATTR_IFNAME])
		dev = dev_get_by_name(&init_net,
				      nla_data(info->attrs[WTPDP_ATTR_IFNAME]));
	if (!dev)
		return 0;	/* no VAP named: control/keepalive only */

	/* NB: do NOT take rtnl_lock here. This runs inside the genl doit callback
	 * (genl_lock held); taking rtnl_lock under genl_lock is an AB-BA inversion
	 * vs paths that hold rtnl then send genl -> deadlock -> watchdog reboot.
	 * dev_add_pack()/dev_remove_pack() are self-locking (ptype_lock) and need
	 * no rtnl (same as AF_PACKET's register_prot_hook). */
	err = wtpdp_vap_attach(w, dev);		/* takes its own dev_hold */
	dev_put(dev);

	if (!err)
		pr_info("wtpdp_km: capturing on VAP %s\n", netdev_name(w->vap));
	return err;
}

static int wtpdp_cmd_hello(struct sk_buff *skb, struct genl_info *info)
{
	struct wtpdp_km *w = &g_wtpdp;
	u32 pid = info->attrs[WTPDP_ATTR_PID] ?
		  nla_get_u32(info->attrs[WTPDP_ATTR_PID]) : 0;

	g_ctrl_portid = info->snd_portid;	/* unicast EV_KEEPALIVE target */
	pr_info("wtpdp_km: HELLO from freeWTP pid %u (portid %u)\n", pid, g_ctrl_portid);
	wtpdp_maybe_attach_vap(w, info);
	return 0;
}

static int wtpdp_cmd_create(struct sk_buff *skb, struct genl_info *info)
{
	struct wtpdp_km *w = &g_wtpdp;
	struct sockaddr_storage ss;
	__be32 peer_ip = 0, local_ip = 0;
	__be16 peer_port = 0;
	u16 family = AF_INET, mtu = 0;
	u32 flags = 0;
	u8 rid = 1;
	u8 sessionid[16] = { 0 };
	int err;

	if (!info->attrs[WTPDP_ATTR_PEER_ADDR] ||
	    !info->attrs[WTPDP_ATTR_SESSIONID])
		return -EINVAL;

	if (nla_len(info->attrs[WTPDP_ATTR_PEER_ADDR]) < sizeof(struct sockaddr_in))
		return -EINVAL;
	memset(&ss, 0, sizeof(ss));
	memcpy(&ss, nla_data(info->attrs[WTPDP_ATTR_PEER_ADDR]),
	       min_t(int, nla_len(info->attrs[WTPDP_ATTR_PEER_ADDR]), sizeof(ss)));
	if (ss.ss_family != AF_INET)
		return -EAFNOSUPPORT;		/* IPv6 = TODO */
	peer_ip = ((struct sockaddr_in *)&ss)->sin_addr.s_addr;
	peer_port = ((struct sockaddr_in *)&ss)->sin_port;

	if (info->attrs[WTPDP_ATTR_LOCAL_ADDR] &&
	    nla_len(info->attrs[WTPDP_ATTR_LOCAL_ADDR]) >= sizeof(struct sockaddr_in)) {
		struct sockaddr_storage ls;

		memset(&ls, 0, sizeof(ls));
		memcpy(&ls, nla_data(info->attrs[WTPDP_ATTR_LOCAL_ADDR]),
		       min_t(int, nla_len(info->attrs[WTPDP_ATTR_LOCAL_ADDR]),
			     sizeof(ls)));
		if (ls.ss_family == AF_INET)
			local_ip = ((struct sockaddr_in *)&ls)->sin_addr.s_addr;
	}

	nla_memcpy(sessionid, info->attrs[WTPDP_ATTR_SESSIONID], sizeof(sessionid));
	if (info->attrs[WTPDP_ATTR_MTU])
		mtu = nla_get_u16(info->attrs[WTPDP_ATTR_MTU]);
	if (info->attrs[WTPDP_ATTR_FLAGS])
		flags = nla_get_u32(info->attrs[WTPDP_ATTR_FLAGS]);
	if (info->attrs[WTPDP_ATTR_RID])
		rid = nla_get_u8(info->attrs[WTPDP_ATTR_RID]);
	/* The WTPDP_ATTR_FAMILY hint comes from freeWTP's local-address family,
	 * which is not reliably AF_INET on all builds. The authoritative tunnel
	 * family is the *peer* address family (validated AF_INET above) -- mirror
	 * the userspace wtp-dp, which keys off peer->ss_family. */
	family = ss.ss_family;
	(void)info->attrs[WTPDP_ATTR_FAMILY];

	/* Bind the VAP if the control plane named one and we have none yet. */
	wtpdp_maybe_attach_vap(w, info);
	if (!w->rx_registered)
		pr_warn("wtpdp_km: CREATE with no VAP bound: data channel/keepalive only\n");

	mutex_lock(&w->ctl_lock);
	err = wtpdp_tunnel_create(w, family, peer_ip, peer_port, local_ip,
				  sessionid, mtu, flags, rid);
	mutex_unlock(&w->ctl_lock);
	return err;
}

static int wtpdp_cmd_reset(struct sk_buff *skb, struct genl_info *info)
{
	struct wtpdp_km *w = &g_wtpdp;

	mutex_lock(&w->ctl_lock);
	wtpdp_tunnel_reset(w);
	mutex_unlock(&w->ctl_lock);
	return 0;
}

static int wtpdp_cmd_keepalive(struct sk_buff *skb, struct genl_info *info)
{
	return wtpdp_tunnel_send_keepalive(&g_wtpdp);
}

static int wtpdp_cmd_station(struct sk_buff *skb, struct genl_info *info)
{
	/* First cut: station table / uplink source filtering not implemented.
	 * The AC's learn-on-miss handles the station set; accept and no-op so
	 * freeWTP's Station-Config handling still gets a success ack. */
	return 0;
}

void wtpdp_genl_notify_keepalive(struct wtpdp_km *w)
{
	struct sk_buff *msg;
	void *hdr;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_ATOMIC);
	if (!msg)
		return;
	hdr = genlmsg_put(msg, 0, 0, &wtpdp_genl_family, 0, WTPDP_CMD_EV_KEEPALIVE);
	if (!hdr) {
		nlmsg_free(msg);
		return;
	}
	genlmsg_end(msg, hdr);
	{
		int mrc;

		if (g_ctrl_portid)
			mrc = genlmsg_unicast(&init_net, msg, g_ctrl_portid);
		else
			mrc = genlmsg_multicast(&wtpdp_genl_family, msg, 0, 0,
						GFP_ATOMIC);
		pr_info_ratelimited("wtpdp_km: EV_KEEPALIVE -> portid %u rc=%d\n",
				    g_ctrl_portid, mrc);
	}
}

static const struct genl_ops wtpdp_genl_ops[] = {
	{ .cmd = WTPDP_CMD_HELLO,	.doit = wtpdp_cmd_hello },
	{ .cmd = WTPDP_CMD_CREATE,	.doit = wtpdp_cmd_create,
	  .flags = GENL_ADMIN_PERM },
	{ .cmd = WTPDP_CMD_RESET,	.doit = wtpdp_cmd_reset,
	  .flags = GENL_ADMIN_PERM },
	{ .cmd = WTPDP_CMD_KEEPALIVE,	.doit = wtpdp_cmd_keepalive },
	{ .cmd = WTPDP_CMD_ADD_STATION,	.doit = wtpdp_cmd_station },
	{ .cmd = WTPDP_CMD_DEL_STATION,	.doit = wtpdp_cmd_station },
};

static const struct genl_multicast_group wtpdp_genl_mcgrps[] = {
	{ .name = WTPDP_GENL_MCGRP },
};

static struct genl_family wtpdp_genl_family = {
	.name		= WTPDP_GENL_NAME,
	.version	= WTPDP_GENL_VERSION,
	.maxattr	= WTPDP_ATTR_MAX,
	.policy		= wtpdp_policy,
	.module		= THIS_MODULE,
	.ops		= wtpdp_genl_ops,
	.n_ops		= ARRAY_SIZE(wtpdp_genl_ops),
	.mcgrps		= wtpdp_genl_mcgrps,
	.n_mcgrps	= ARRAY_SIZE(wtpdp_genl_mcgrps),
};

int wtpdp_genl_register(void)
{
	return genl_register_family(&wtpdp_genl_family);
}

void wtpdp_genl_unregister(void)
{
	genl_unregister_family(&wtpdp_genl_family);
}
