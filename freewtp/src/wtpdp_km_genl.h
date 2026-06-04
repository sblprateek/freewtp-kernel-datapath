/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wtpdp_km_genl.h - generic-netlink control contract between freeWTP
 * (userspace control plane) and wtpdp_km (in-kernel Local-MAC CAPWAP data
 * plane). This replaces the AF_UNIX wtpdp_proto.h boundary used by the
 * userspace wtp-dp: same command semantics (mirroring the legacy
 * wtp_kmod_* API), now over genl so freeWTP can drive an in-kernel forwarder.
 *
 * Field meanings mirror wtp-dp/src/wtpdp_proto.h 1:1. Scalars are host byte
 * order (same-host IPC); the CAPWAP wire fields that leave the box are built
 * in network order inside capwap.c.
 *
 * This header is shared verbatim with the freeWTP genl backend
 * (freewtp/src/kmod_km.c). Keep the two copies byte-compatible.
 */
#ifndef _WTPDP_KM_GENL_H_
#define _WTPDP_KM_GENL_H_

#define WTPDP_GENL_NAME		"wtpdp"
#define WTPDP_GENL_VERSION	1
/* multicast group on which K->C events (EV_KEEPALIVE) are delivered */
#define WTPDP_GENL_MCGRP	"events"

/* Tunnel flags - mirror WTPDP_FLAG_TUNNEL_* / WTP_KMOD_FLAGS_TUNNEL_*. */
#define WTPDP_FLAG_TUNNEL_8023	0x00000001u

/* Station flags - mirror WTPDP_STA_FLAG_* / STA_FLAG_*. */
#define WTPDP_STA_FLAG_AKM_ONLY	0x0001u

enum wtpdp_genl_cmd {
	WTPDP_CMD_UNSPEC = 0,
	WTPDP_CMD_HELLO,	/* C->K: handshake; PID, optional IFNAME       */
	WTPDP_CMD_CREATE,	/* C->K: create/replace data session           */
	WTPDP_CMD_RESET,	/* C->K: tear down data session                */
	WTPDP_CMD_KEEPALIVE,	/* C->K: emit one CAPWAP data keepalive now    */
	WTPDP_CMD_ADD_STATION,	/* C->K: add/replace station                   */
	WTPDP_CMD_DEL_STATION,	/* C->K: delete station                        */
	WTPDP_CMD_EV_KEEPALIVE,	/* K->C: a data keepalive arrived from the AC  */
	__WTPDP_CMD_MAX,
};
#define WTPDP_CMD_MAX (__WTPDP_CMD_MAX - 1)

enum wtpdp_genl_attr {
	WTPDP_ATTR_UNSPEC = 0,
	WTPDP_ATTR_IFNAME,	/* NLA_NUL_STRING: VAP to bridge, e.g. "ath0"  */
	WTPDP_ATTR_IFINDEX,	/* NLA_U32: alternative to IFNAME              */
	WTPDP_ATTR_PID,		/* NLA_U32: freeWTP pid (diagnostics)          */
	WTPDP_ATTR_FAMILY,	/* NLA_U16: AF_INET / AF_INET6                 */
	WTPDP_ATTR_PEER_ADDR,	/* NLA_BINARY: struct sockaddr_storage (AC dp) */
	WTPDP_ATTR_LOCAL_ADDR,	/* NLA_BINARY: optional local bind sockaddr    */
	WTPDP_ATTR_SESSIONID,	/* NLA_BINARY: 16 bytes                        */
	WTPDP_ATTR_MTU,		/* NLA_U16: tunnel MTU for fragmentation       */
	WTPDP_ATTR_FLAGS,	/* NLA_U32: WTPDP_FLAG_TUNNEL_*                */
	WTPDP_ATTR_STA_MAC,	/* NLA_BINARY: 6 bytes                         */
	WTPDP_ATTR_STA_RADIOID,	/* NLA_U8                                      */
	WTPDP_ATTR_STA_WLANID,	/* NLA_U8                                      */
	WTPDP_ATTR_STA_FLAGS,	/* NLA_U32                                     */
	WTPDP_ATTR_RID,		/* NLA_U8: radio id stamped on uplink frames   */
	__WTPDP_ATTR_MAX,
};
#define WTPDP_ATTR_MAX (__WTPDP_ATTR_MAX - 1)

#endif /* _WTPDP_KM_GENL_H_ */
