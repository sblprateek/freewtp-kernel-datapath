/*
 * wtpdp_proto.h - control IPC between freeWTP (control plane) and wtp-dp
 *
 * This header defines the private UNIX-domain socket protocol that freeWTP's
 * external-datapath backend (freewtp/src/kmod_extdp.c) uses to drive the
 * wtp-dp forwarder. It mirrors the legacy genl <-> kmod boundary 1:1 (see
 * freewtp/src/kmod.h) so freeWTP's existing call sites do not change - only
 * the implementation behind them does.
 *
 * Transport: AF_UNIX, SOCK_SEQPACKET (message boundaries preserved, so every
 * send()/recv() carries exactly one wtpdp_msghdr + payload). freeWTP is the
 * client (connect); wtp-dp is the server (listen/accept). Only one freeWTP
 * control connection is expected at a time.
 *
 * Byte order: this is same-host IPC (control plane and data plane run on the
 * same AP), so all scalar fields are in HOST byte order. The CAPWAP wire
 * fields that leave the box are handled in network order inside capwap.c.
 *
 * IMPORTANT: this file is duplicated verbatim in freewtp/src/wtpdp_proto.h.
 * The two copies MUST stay byte-compatible. Keep them in sync.
 */

#ifndef __WTPDP_PROTO_H__
#define __WTPDP_PROTO_H__

#include <stdint.h>
#include <sys/socket.h>		/* struct sockaddr_storage */

/* Bump on any incompatible change to the structs below. */
#define WTPDP_IPC_VERSION		1u

/* Default rendezvous socket; overridable via --socket / WTPDP_SOCK env. */
#define WTPDP_SOCK_PATH			"/var/run/wtp-dp.sock"

/* Upper bound for a single IPC datagram (largest payload is wtpdp_create). */
#define WTPDP_MSG_MAX			512

/* Tunnel flags - mirror WTP_KMOD_FLAGS_TUNNEL_* in freewtp/src/kmod.h. */
#define WTPDP_FLAG_TUNNEL_8023		0x00000001u

/* Station flags - mirror STA_FLAG_* in freewtp/src/kmod.h. */
#define WTPDP_STA_FLAG_AKM_ONLY		0x0001u

enum wtpdp_msg_type {
	WTPDP_MSG_HELLO		= 1,	/* C->D: handshake, payload wtpdp_hello       */
	WTPDP_MSG_CREATE	= 2,	/* C->D: create/replace data session, wtpdp_create */
	WTPDP_MSG_RESET		= 3,	/* C->D: tear down data session, no payload   */
	WTPDP_MSG_KEEPALIVE	= 4,	/* C->D: emit one CAPWAP data keepalive now   */
	WTPDP_MSG_ADD_STATION	= 5,	/* C->D: add/replace station, wtpdp_station   */
	WTPDP_MSG_DEL_STATION	= 6,	/* C->D: delete station, wtpdp_station        */
	WTPDP_MSG_ACK		= 7,	/* D->C: reply to a request, wtpdp_ack        */
	WTPDP_MSG_EV_KEEPALIVE	= 8,	/* D->C: a data keepalive arrived from the AC */
};

struct wtpdp_msghdr {
	uint16_t version;		/* WTPDP_IPC_VERSION                          */
	uint16_t type;			/* enum wtpdp_msg_type                        */
	uint32_t length;		/* bytes of payload following this header     */
};

struct wtpdp_hello {
	uint32_t pid;			/* freeWTP pid (diagnostics)                  */
	char     ifname[16];		/* VAP to bridge to the tunnel, e.g. "ath0";  */
					/* empty => wtp-dp keeps its CLI default      */
};

/*
 * Mirrors wtp_kmod_create(family, peeraddr, sessionid, mtu). 'peeraddr' is the
 * AC data-channel address (control peer with port+1), i.e. where uplink CAPWAP
 * data is sent and from where downlink data is received.
 */
struct wtpdp_create {
	uint16_t family;		/* local AF_INET / AF_INET6                   */
	uint16_t mtu;			/* tunnel MTU used for fragmentation          */
	uint32_t flags;			/* WTPDP_FLAG_TUNNEL_*                        */
	uint8_t  sessionid[16];		/* CAPWAP session id (keepalive payload)      */
	struct sockaddr_storage peeraddr;	/* AC data channel sockaddr           */
};

/* Mirrors wtp_kmod_add_station() / wtp_kmod_del_station(). */
struct wtpdp_station {
	uint8_t  radioid;
	uint8_t  wlanid;
	uint8_t  mac[6];
	uint32_t flags;
};

struct wtpdp_ack {
	int32_t  result;		/* 0 = success, negative = failure            */
};

#endif /* __WTPDP_PROTO_H__ */
