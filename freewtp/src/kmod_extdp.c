/*
 * kmod_extdp.c - external (userspace) data-plane backend for freeWTP
 *
 * Drop-in replacement for src/kmod.c (the genl/kernel-module datapath) on
 * platforms where freeWTP's mac80211 kmod cannot run - e.g. Qualcomm qca-wifi
 * full-offload radios. It implements the exact same wtp_kmod_* API declared in
 * kmod.h, but instead of netlink to a kernel module it speaks the wtpdp_proto.h
 * UNIX-socket protocol to the wtp-dp userspace forwarder.
 *
 * Selected at build time by --enable-external-datapath (compiled instead of
 * kmod.c). See freewtp/docs/IPQ6018-USERSPACE-LOCALMAC-CAPWAP-DESIGN.md.
 *
 * Mapping (mirrors the old genl commands 1:1):
 *   wtp_kmod_create        -> WTPDP_MSG_CREATE     (open the data tunnel)
 *   wtp_kmod_resetsession  -> WTPDP_MSG_RESET
 *   wtp_kmod_send_keepalive-> WTPDP_MSG_KEEPALIVE  (nudge; wtp-dp also self-times)
 *   wtp_kmod_add_station   -> WTPDP_MSG_ADD_STATION
 *   wtp_kmod_del_station   -> WTPDP_MSG_DEL_STATION
 *   (wtp-dp -> here)        WTPDP_MSG_EV_KEEPALIVE -> wtp_recv_data_keepalive()
 *
 * The per-packet data path is NOT carried over this socket: wtp-dp moves frames
 * directly between the VAP and the tunnel, so wtp_kmod_send_data is a no-op and
 * the join/leave/radio hooks (only reached when freeWTP drives a real nl80211
 * radio) are no-ops here.
 */

#include "wtp.h"
#include "dfa.h"
#include "wtpdp_proto.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

/* IPC state (the netlink fields of g_wtp.kmodhandle are unused in this mode). */
static int g_extdp_sock = -1;
static int g_extdp_connected = 0;
static ev_io g_extdp_io;

static const char* extdp_sockpath(void)
{
	const char* p = getenv("WTPDP_SOCK");
	return (p && *p) ? p : WTPDP_SOCK_PATH;
}

static const char* extdp_ifname(void)
{
	/* Optional: name the VAP for wtp-dp via HELLO. WTPDP_IFNAME overrides;
	 * otherwise leave empty and rely on wtp-dp's own -i option. */
	const char* p = getenv("WTPDP_IFNAME");
	return p ? p : "";
}

static int extdp_send(uint16_t type, const void* payload, uint32_t len)
{
	uint8_t buf[WTPDP_MSG_MAX];
	struct wtpdp_msghdr* h = (struct wtpdp_msghdr*)buf;

	if (g_extdp_sock < 0)
		return -1;
	if (sizeof(*h) + len > sizeof(buf))
		return -1;

	h->version = WTPDP_IPC_VERSION;
	h->type = type;
	h->length = len;
	if (len)
		memcpy(buf + sizeof(*h), payload, len);

	if (send(g_extdp_sock, buf, sizeof(*h) + len, MSG_NOSIGNAL) < 0) {
		log_printf(LOG_WARNING, "wtp-dp IPC send (type %u) failed: %s",
			   type, strerror(errno));
		return -1;
	}
	return 0;
}

/* libev: async events from wtp-dp (a received data keepalive). */
static void extdp_event_receive(EV_P_ ev_io* w, int revents)
{
	uint8_t buf[WTPDP_MSG_MAX];
	ssize_t n;

	while ((n = recv(g_extdp_sock, buf, sizeof(buf), 0)) > 0) {
		struct wtpdp_msghdr* h = (struct wtpdp_msghdr*)buf;

		if ((size_t)n < sizeof(*h))
			continue;

		switch (h->type) {
		case WTPDP_MSG_EV_KEEPALIVE:
			/* Data channel is alive: refresh RUN-state liveness. */
			wtp_recv_data_keepalive();
			break;
		case WTPDP_MSG_ACK:
			break;	/* fire-and-forget requests: ack ignored */
		default:
			break;
		}
	}

	if (n == 0) {
		log_printf(LOG_WARNING, "wtp-dp closed the data-plane connection");
		ev_io_stop(EV_DEFAULT_UC_ &g_extdp_io);
		close(g_extdp_sock);
		g_extdp_sock = -1;
		g_extdp_connected = 0;
	}
}

/* */
int wtp_kmod_init(void)
{
	struct sockaddr_un un;
	struct wtpdp_hello hello;
	const char* path = extdp_sockpath();
	const char* ifname = extdp_ifname();
	int fl;

	g_extdp_sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	if (g_extdp_sock < 0) {
		log_printf(LOG_ERR, "wtp-dp socket: %s", strerror(errno));
		return -1;
	}

	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	strncpy(un.sun_path, path, sizeof(un.sun_path) - 1);

	if (connect(g_extdp_sock, (struct sockaddr*)&un, sizeof(un)) < 0) {
		log_printf(LOG_ERR, "Unable to connect to wtp-dp at %s: %s",
			   path, strerror(errno));
		close(g_extdp_sock);
		g_extdp_sock = -1;
		return -1;
	}

	fl = fcntl(g_extdp_sock, F_GETFL, 0);
	if (fl >= 0)
		fcntl(g_extdp_sock, F_SETFL, fl | O_NONBLOCK);

	/* Greet wtp-dp and optionally tell it which VAP to bind. */
	memset(&hello, 0, sizeof(hello));
	hello.pid = (uint32_t)getpid();
	strncpy(hello.ifname, ifname, sizeof(hello.ifname) - 1);
	extdp_send(WTPDP_MSG_HELLO, &hello, sizeof(hello));

	g_extdp_connected = 1;
	ev_io_init(&g_extdp_io, extdp_event_receive, g_extdp_sock, EV_READ);
	ev_io_start(EV_DEFAULT_UC_ &g_extdp_io);

	log_printf(LOG_INFO, "Connected to wtp-dp data plane at %s", path);
	return 0;
}

/* */
void wtp_kmod_free(void)
{
	if (g_extdp_connected)
		extdp_send(WTPDP_MSG_RESET, NULL, 0);

	if (g_extdp_sock >= 0) {
		ev_io_stop(EV_DEFAULT_UC_ &g_extdp_io);
		close(g_extdp_sock);
	}
	g_extdp_sock = -1;
	g_extdp_connected = 0;

	memset(&g_wtp.kmodhandle, 0, sizeof(struct wtp_kmod_handle));
}

/* */
int wtp_kmod_isconnected(void)
{
	return g_extdp_connected;
}

/* */
int wtp_kmod_create(uint16_t family, struct sockaddr_storage* peeraddr,
		    struct capwap_sessionid_element* sessionid, uint16_t mtu)
{
	struct wtpdp_create cr;

	ASSERT((family == AF_INET) || (family == AF_INET6));
	ASSERT(peeraddr != NULL);
	ASSERT(sessionid != NULL);

	if (!g_extdp_connected)
		return -1;

	memset(&cr, 0, sizeof(cr));
	cr.family = family;
	cr.mtu = mtu;
	cr.flags = WTPDP_FLAG_TUNNEL_8023;	/* Local-MAC / 802.3 data tunnel */
	memcpy(cr.sessionid, sessionid->id, sizeof(cr.sessionid));
	memcpy(&cr.peeraddr, peeraddr, sizeof(struct sockaddr_storage));

	return extdp_send(WTPDP_MSG_CREATE, &cr, sizeof(cr));
}

/* */
int wtp_kmod_resetsession(void)
{
	if (!g_extdp_connected)
		return -1;
	return extdp_send(WTPDP_MSG_RESET, NULL, 0);
}

/* */
int wtp_kmod_send_keepalive(void)
{
	if (!g_extdp_connected)
		return -1;
	return extdp_send(WTPDP_MSG_KEEPALIVE, NULL, 0);
}

/* */
int wtp_kmod_send_data(uint8_t radioid, const uint8_t* frame, int length,
		       uint8_t rssi, uint8_t snr, uint16_t rate)
{
	/* Unused: wtp-dp moves data directly between the VAP and the tunnel. */
	(void)radioid; (void)frame; (void)length;
	(void)rssi; (void)snr; (void)rate;
	return 0;
}

/* */
int wtp_kmod_join_mac80211_device(struct wifi_wlan* wlan, uint32_t flags)
{
	/* No-op: only reached when freeWTP drives a real nl80211 radio. */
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
	struct wtpdp_station st;

	if (!g_extdp_connected)
		return -1;

	memset(&st, 0, sizeof(st));
	st.radioid = radioid;
	st.wlanid = wlanid;
	st.flags = flags;
	memcpy(st.mac, mac, sizeof(st.mac));

	return extdp_send(WTPDP_MSG_ADD_STATION, &st, sizeof(st));
}

/* */
int wtp_kmod_del_station(uint8_t radioid, const uint8_t* mac)
{
	struct wtpdp_station st;

	if (!g_extdp_connected)
		return -1;

	memset(&st, 0, sizeof(st));
	st.radioid = radioid;
	memcpy(st.mac, mac, sizeof(st.mac));

	return extdp_send(WTPDP_MSG_DEL_STATION, &st, sizeof(st));
}
