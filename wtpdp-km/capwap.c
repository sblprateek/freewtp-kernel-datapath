// SPDX-License-Identifier: GPL-2.0
/*
 * capwap.c - CAPWAP data-channel header builders for wtpdp_km
 *
 * Verbatim logic port of wtp-dp/src/capwap.c. The produced bytes are identical
 * to the proven userspace wtp-dp, which is what keeps us wire-compatible with
 * the Travelping capwap-dp AC datapath.
 */
#include "capwap.h"

int capwap_build_keepalive(const u8 sessionid[16], u8 *buf, size_t size)
{
	u8 *p = buf;

	if (size < CAPWAP_KEEPALIVE_LEN)
		return -1;

	memset(buf, 0, CAPWAP_KEEPALIVE_LEN);

	/* Header word 0: HLEN=2 words, RID=0, WBID=802.11, K flag set.
	 * Word 1 (frag id/offset) stays zero. */
	*(__be32 *)p = cpu_to_be32(((unsigned int)CAPWAP_HEADER_LEN / 4 << CAPWAP_HLEN_SHIFT) |
				   ((unsigned int)CAPWAP_WBID_IEEE80211 << CAPWAP_WBID_SHIFT));
	*(__be32 *)p |= CAPWAP_F_K;
	p += CAPWAP_HEADER_LEN;

	/* CAPWAP data-channel message: total length of message-element block. */
	*(__be16 *)p = cpu_to_be16(2 + 4 + 16);
	p += 2;

	/* Session ID message element header (type, length). */
	*(__be16 *)p = cpu_to_be16(CAPWAP_ELEMENT_SESSIONID);
	p += 2;
	*(__be16 *)p = cpu_to_be16(16);
	p += 2;

	/* Session ID value. */
	memcpy(p, sessionid, 16);

	return CAPWAP_KEEPALIVE_LEN;
}

void capwap_build_data_header(u8 hdr[CAPWAP_HEADER_LEN], unsigned int rid,
			      int frag, unsigned int frag_id,
			      unsigned int frag_off, int last)
{
	/* Word 0: HLEN=2 words, RID, WBID=802.11, T=0 (802.3 payload). */
	*(__be32 *)hdr = cpu_to_be32(((unsigned int)CAPWAP_HEADER_LEN / 4 << CAPWAP_HLEN_SHIFT) |
				     (rid << CAPWAP_RID_SHIFT) |
				     ((unsigned int)CAPWAP_WBID_IEEE80211 << CAPWAP_WBID_SHIFT));

	*(__be32 *)(hdr + 4) = cpu_to_be32((frag_id & 0xFFFF) << CAPWAP_FRAG_ID_SHIFT);

	if (frag) {
		*(__be32 *)hdr |= CAPWAP_F_FRAG;
		if (last)
			*(__be32 *)hdr |= CAPWAP_F_LASTFRAG;
		SET_CAPWAP_HEADER_FIELD(hdr + 4, frag_off / 8,
					CAPWAP_FRAG_OFFS_MASK, CAPWAP_FRAG_OFFS_SHIFT);
	}
}
