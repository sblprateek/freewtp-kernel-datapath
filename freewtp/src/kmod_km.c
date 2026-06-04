/*
 * kmod_km.c - in-kernel (wtpdp_km) data-plane backend for freeWTP
 *
 * Third wtp_kmod_* backend, alongside src/kmod.c (legacy mac80211 genl kmod)
 * and src/kmod_extdp.c (userspace wtp-dp over AF_UNIX). This one drives the
 * wtpdp_km kernel module over its generic-netlink family (wtpdp_km_genl.h),
 * mirroring the same wtp_kmod_* API 1:1 so freeWTP's call sites do not change.
 *
 * Selected at build time by --enable-kernel-datapath (compiled instead of
 * kmod.c / kmod_extdp.c). Uses libnl-genl (freeWTP already links it for kmod.c).
 *
 * Mapping:
 *   wtp_kmod_create        -> WTPDP_CMD_CREATE
 *   wtp_kmod_resetsession  -> WTPDP_CMD_RESET
 *   wtp_kmod_send_keepalive-> WTPDP_CMD_KEEPALIVE   (kmod also self-times)
 *   wtp_kmod_add_station   -> WTPDP_CMD_ADD_STATION
 *   wtp_kmod_del_station   -> WTPDP_CMD_DEL_STATION
 *   (kmod -> here) WTPDP_CMD_EV_KEEPALIVE mcast -> wtp_recv_data_keepalive()
 *
 * Per-packet data is NOT carried here: wtpdp_km moves frames directly between
 * the VAP and the tunnel, so wtp_kmod_send_data and the radio hooks are no-ops.
 */

#include "wtp.h"
#include "dfa.h"
#include "wtpdp_km_genl.h"

#include <netlink/netlink.h>
#include <netlink/genl/genl.h>
#include <netlink/genl/ctrl.h>
#include <netlink/msg.h>
#include <netlink/attr.h>

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

/* IPC state (the netlink fields of g_wtp.kmodhandle are unused in this mode). */
static struct nl_sock* g_km_sk = NULL;
static int g_km_family = -1;
static int g_km_connected = 0;
static ev_io g_km_io;

static const char* km_ifname(void)
{
	const char* p = getenv("WTPDP_IFNAME");
	return p ? p : "";
}

/* libnl valid-message callback: the only K->C message is EV_KEEPALIVE. */
static int km_recv_cb(struct nl_msg* msg, void* arg)
{
	struct nlmsghdr* nlh = nlmsg_hdr(msg);
	struct genlmsghdr* gnlh;

	(void)arg;

	/* Ignore anything that is not a well-formed genl message for our family. */
	if (!nlh || !genlmsg_valid_hdr(nlh, 0))
		return NL_OK;

	gnlh = nlmsg_data(nlh);
	log_printf(LOG_DEBUG, "wtpdp_km: rx genl cmd %u", gnlh->cmd);
	if (gnlh->cmd == WTPDP_CMD_EV_KEEPALIVE) {
		/* Data channel is alive: refresh RUN-state liveness. */
		wtp_recv_data_keepalive();
	}

	return NL_OK;
}

/* libev: drain the netlink socket (acks/errors + EV_KEEPALIVE multicasts). */
static void km_event_receive(EV_P_ ev_io* w, int revents)
{
	int ret;

	(void)w;
	(void)revents;

	ret = nl_recvmsgs_default(g_km_sk);
	log_printf(LOG_DEBUG, "wtpdp_km: event_receive ret=%d", ret);
	if (ret < 0 && ret != -NLE_AGAIN)
		log_printf(LOG_DEBUG, "wtpdp_km netlink recv: %s", nl_geterror(ret));
}

/* Allocate a CREATE/RESET/... command message addressed to the family. */
static struct nl_msg* km_msg(uint8_t cmd)
{
	struct nl_msg* msg = nlmsg_alloc();

	if (!msg)
		return NULL;
	if (!genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, g_km_family, 0, 0,
			 cmd, WTPDP_GENL_VERSION)) {
		nlmsg_free(msg);
		return NULL;
	}
	return msg;
}

static int km_send(struct nl_msg* msg)
{
	int ret;

	if (!msg)
		return -1;
	ret = nl_send_auto(g_km_sk, msg);
	nlmsg_free(msg);
	if (ret < 0) {
		log_printf(LOG_WARNING, "wtpdp_km netlink send: %s", nl_geterror(ret));
		return -1;
	}
	return 0;
}

/* */
int wtp_kmod_init(void)
{
	int grp;

	g_km_sk = nl_socket_alloc();
	if (!g_km_sk) {
		log_printf(LOG_ERR, "wtpdp_km: nl_socket_alloc failed");
		return -1;
	}

	/* Multicast events carry seq 0; allow them, and route valid msgs to us.
	 * We fire commands and-forget (no ACK wait), so don't request acks -- that
	 * keeps stray NLMSG_ERROR(0)/control traffic off the event socket. */
	nl_socket_disable_seq_check(g_km_sk);
	nl_socket_disable_auto_ack(g_km_sk);
	nl_socket_modify_cb(g_km_sk, NL_CB_VALID, NL_CB_CUSTOM, km_recv_cb, NULL);

	if (genl_connect(g_km_sk)) {
		log_printf(LOG_ERR, "wtpdp_km: genl_connect failed");
		goto err;
	}

	g_km_family = genl_ctrl_resolve(g_km_sk, WTPDP_GENL_NAME);
	if (g_km_family < 0) {
		log_printf(LOG_ERR, "wtpdp_km: family '%s' not found (module loaded?)",
			   WTPDP_GENL_NAME);
		goto err;
	}

	grp = genl_ctrl_resolve_grp(g_km_sk, WTPDP_GENL_NAME, WTPDP_GENL_MCGRP);
	if (grp >= 0) {
		int merr = nl_socket_add_membership(g_km_sk, grp);

		log_printf(LOG_INFO, "wtpdp_km: subscribe mcast '%s' grp=%d rc=%d",
			   WTPDP_GENL_MCGRP, grp, merr);
	} else {
		log_printf(LOG_WARNING, "wtpdp_km: mcast group '%s' not found: %d",
			   WTPDP_GENL_MCGRP, grp);
	}

	nl_socket_set_nonblocking(g_km_sk);

	/* Greet the module and optionally tell it which VAP to bind. */
	{
		struct nl_msg* msg = km_msg(WTPDP_CMD_HELLO);
		const char* ifname = km_ifname();

		if (msg) {
			nla_put_u32(msg, WTPDP_ATTR_PID, (uint32_t)getpid());
			if (ifname[0])
				nla_put_string(msg, WTPDP_ATTR_IFNAME, ifname);
			km_send(msg);
		}
	}

	g_km_connected = 1;
	ev_io_init(&g_km_io, km_event_receive, nl_socket_get_fd(g_km_sk), EV_READ);
	ev_io_start(EV_DEFAULT_UC_ &g_km_io);

	log_printf(LOG_INFO, "Connected to wtpdp_km (genl family %d)", g_km_family);
	return 0;

err:
	nl_socket_free(g_km_sk);
	g_km_sk = NULL;
	return -1;
}

/* */
void wtp_kmod_free(void)
{
	if (g_km_connected) {
		km_send(km_msg(WTPDP_CMD_RESET));
		ev_io_stop(EV_DEFAULT_UC_ &g_km_io);
	}
	if (g_km_sk) {
		nl_socket_free(g_km_sk);
		g_km_sk = NULL;
	}
	g_km_connected = 0;

	memset(&g_wtp.kmodhandle, 0, sizeof(struct wtp_kmod_handle));
}

/* */
int wtp_kmod_isconnected(void)
{
	return g_km_connected;
}

/* */
int wtp_kmod_create(uint16_t family, struct sockaddr_storage* peeraddr,
		    struct capwap_sessionid_element* sessionid, uint16_t mtu)
{
	struct nl_msg* msg;
	const char* ifname = km_ifname();

	ASSERT((family == AF_INET) || (family == AF_INET6));
	ASSERT(peeraddr != NULL);
	ASSERT(sessionid != NULL);

	if (!g_km_connected)
		return -1;

	msg = km_msg(WTPDP_CMD_CREATE);
	if (!msg)
		return -1;

	nla_put_u16(msg, WTPDP_ATTR_FAMILY, family);
	nla_put(msg, WTPDP_ATTR_PEER_ADDR, sizeof(struct sockaddr_storage), peeraddr);
	nla_put(msg, WTPDP_ATTR_SESSIONID, sizeof(sessionid->id), sessionid->id);
	nla_put_u16(msg, WTPDP_ATTR_MTU, mtu);
	nla_put_u32(msg, WTPDP_ATTR_FLAGS, WTPDP_FLAG_TUNNEL_8023);
	if (ifname[0])
		nla_put_string(msg, WTPDP_ATTR_IFNAME, ifname);

	return km_send(msg);
}

/* */
int wtp_kmod_resetsession(void)
{
	if (!g_km_connected)
		return -1;
	return km_send(km_msg(WTPDP_CMD_RESET));
}

/* */
int wtp_kmod_send_keepalive(void)
{
	if (!g_km_connected)
		return -1;

	/* The wtpdp_km module fully owns the data keepalive: it emits them on its
	 * own 25s cadence and consumes the AC's echoes. freeWTP's RUN-state data
	 * dead-timer is therefore the wrong authority here -- and the kernel->user
	 * EV_KEEPALIVE genl push proved unreliable. Refresh liveness on freeWTP's
	 * own 30s keepalive tick (< the 60s dead interval); the control Echo timer
	 * remains the real backstop that tears the session down if the AC path
	 * actually dies. */
	wtp_recv_data_keepalive();

	return km_send(km_msg(WTPDP_CMD_KEEPALIVE));
}

/* */
int wtp_kmod_send_data(uint8_t radioid, const uint8_t* frame, int length,
		       uint8_t rssi, uint8_t snr, uint16_t rate)
{
	/* Unused: wtpdp_km moves data directly between the VAP and the tunnel. */
	(void)radioid; (void)frame; (void)length;
	(void)rssi; (void)snr; (void)rate;
	return 0;
}

/* */
int wtp_kmod_join_mac80211_device(struct wifi_wlan* wlan, uint32_t flags)
{
	(void)wlan; (void)flags;
	return 0;
}

/* */
int wtp_kmod_leave_mac80211_device(struct wifi_wlan* wlan)
{
	(void)wlan;
	return 0;
}

/* */
int wtp_kmod_add_station(uint8_t radioid, const uint8_t* mac, uint8_t wlanid, uint32_t flags)
{
	struct nl_msg* msg;

	if (!g_km_connected)
		return -1;

	msg = km_msg(WTPDP_CMD_ADD_STATION);
	if (!msg)
		return -1;

	nla_put_u8(msg, WTPDP_ATTR_STA_RADIOID, radioid);
	nla_put_u8(msg, WTPDP_ATTR_STA_WLANID, wlanid);
	nla_put(msg, WTPDP_ATTR_STA_MAC, 6, mac);
	nla_put_u32(msg, WTPDP_ATTR_STA_FLAGS, flags);

	return km_send(msg);
}

/* */
int wtp_kmod_del_station(uint8_t radioid, const uint8_t* mac)
{
	struct nl_msg* msg;

	if (!g_km_connected)
		return -1;

	msg = km_msg(WTPDP_CMD_DEL_STATION);
	if (!msg)
		return -1;

	nla_put_u8(msg, WTPDP_ATTR_STA_RADIOID, radioid);
	nla_put(msg, WTPDP_ATTR_STA_MAC, 6, mac);

	return km_send(msg);
}
