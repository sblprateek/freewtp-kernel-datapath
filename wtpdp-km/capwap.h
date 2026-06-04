/* SPDX-License-Identifier: GPL-2.0 */
/*
 * capwap.h - CAPWAP data-channel wire format for wtpdp_km (kernel port)
 *
 * Bit layout and endianness-safe byte-offset accessors are a verbatim port of
 * wtp-dp/src/capwap.h (userspace), which in turn took them from the matched
 * Travelping AC datapath (capwap-dp/src/capwap-dp.h) and freeWTP's kmod
 * keepalive builder. Keeping the bytes identical to the proven userspace
 * wtp-dp is what guarantees on-wire compatibility with the AC's capwap-dp.
 *
 * Only change vs userspace: <endian.h> htobe32/be32toh -> kernel
 * cpu_to_be32/be32_to_cpu.
 *
 *        0                   1                   2                   3
 *       |CAPWAP Preamble|  HLEN   |   RID   | WBID    |T|F|L|W|M|K|Flags|
 *       |          Fragment ID          |     Frag Offset         |Rsvd |
 */
#ifndef _WTPDP_KM_CAPWAP_H_
#define _WTPDP_KM_CAPWAP_H_

#include <linux/types.h>
#include <linux/string.h>
#include <asm/byteorder.h>

/* Fixed 8-byte CAPWAP transport header (no optional fields). */
#define CAPWAP_HEADER_LEN		8
#define CAPWAP_WBID_IEEE80211		1

/* Read/write a field from a 32-bit header word; mask/shift are be32 consts. */
#define GET_CAPWAP_HEADER_FIELD(hdr, mask, shift)			\
	((be32_to_cpu((__force __be32)(*(const __be32 *)(hdr) & (mask)))) >> (shift))

#define SET_CAPWAP_HEADER_FIELD(hdr, value, mask, shift)		\
	(*(__be32 *)(hdr) = (*(__be32 *)(hdr) & ~(mask)) |		\
			    cpu_to_be32((u32)(value) << (shift)))

#define CAPWAP_PREAMBLE_MASK	cpu_to_be32(0xFF000000)
#define CAPWAP_HLEN_SHIFT	19
#define CAPWAP_HLEN_MASK	cpu_to_be32(0x00F80000)
#define CAPWAP_RID_SHIFT	14
#define CAPWAP_RID_MASK		cpu_to_be32(0x0007C000)
#define CAPWAP_WBID_SHIFT	9
#define CAPWAP_WBID_MASK	cpu_to_be32(0x00003E00)
#define CAPWAP_F_MASK		cpu_to_be32(0x000001FF)

#define CAPWAP_F_TYPE		cpu_to_be32(0x00000100)	/* T: 1=802.11,0=802.3 */
#define CAPWAP_F_FRAG		cpu_to_be32(0x00000080)	/* F: fragmented       */
#define CAPWAP_F_LASTFRAG	cpu_to_be32(0x00000040)	/* L: last fragment    */
#define CAPWAP_F_WSI		cpu_to_be32(0x00000020)	/* W: wireless spec    */
#define CAPWAP_F_RMAC		cpu_to_be32(0x00000010)	/* M: radio MAC        */
#define CAPWAP_F_K		cpu_to_be32(0x00000008)	/* K: keepalive        */

#define CAPWAP_FRAG_ID_MASK	cpu_to_be32(0xFFFF0000)
#define CAPWAP_FRAG_ID_SHIFT	16
#define CAPWAP_FRAG_OFFS_MASK	cpu_to_be32(0x0000FFF8)
#define CAPWAP_FRAG_OFFS_SHIFT	3

/* CAPWAP_ELEMENT_SESSIONID (RFC 5415) + assembled keepalive length. */
#define CAPWAP_ELEMENT_SESSIONID	35
#define CAPWAP_KEEPALIVE_LEN		(CAPWAP_HEADER_LEN + 2 + 4 + 16)

/* Build a CAPWAP data-channel keepalive carrying sessionid into buf.
 * Returns the length written or -1 if size is too small. */
int capwap_build_keepalive(const u8 sessionid[16], u8 *buf, size_t size);

/* Build the fixed 8-byte data header for an 802.3 payload fragment. */
void capwap_build_data_header(u8 hdr[CAPWAP_HEADER_LEN], unsigned int rid,
			      int frag, unsigned int frag_id,
			      unsigned int frag_off, int last);

static inline int capwap_is_keepalive(const u8 *buf, unsigned int len)
{
	if (len < CAPWAP_HEADER_LEN)
		return 0;
	return GET_CAPWAP_HEADER_FIELD(buf, CAPWAP_F_K, 0) ? 1 : 0;
}

static inline int capwap_is_fragment(const u8 *buf, unsigned int len)
{
	if (len < CAPWAP_HEADER_LEN)
		return 0;
	return GET_CAPWAP_HEADER_FIELD(buf, CAPWAP_F_FRAG, 0) ? 1 : 0;
}

static inline int capwap_is_native(const u8 *buf, unsigned int len)
{
	if (len < CAPWAP_HEADER_LEN)
		return 0;
	return GET_CAPWAP_HEADER_FIELD(buf, CAPWAP_F_TYPE, 0) ? 1 : 0;
}

static inline unsigned int capwap_hlen(const u8 *buf, unsigned int len)
{
	if (len < CAPWAP_HEADER_LEN)
		return 0;
	return GET_CAPWAP_HEADER_FIELD(buf, CAPWAP_HLEN_MASK, CAPWAP_HLEN_SHIFT) * 4;
}

#endif /* _WTPDP_KM_CAPWAP_H_ */
