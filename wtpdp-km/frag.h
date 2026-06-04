/* SPDX-License-Identifier: GPL-2.0 */
/*
 * frag.h - CAPWAP data-channel reassembly for wtpdp_km (kernel port)
 *
 * Verbatim logic port of wtp-dp/src/frag.{c,h}: a bounded, offset-indexed
 * reassembler with a per-fragment-id block bitmap, completing once the last
 * fragment has arrived and every 8-byte block in [0,total) is present.
 *
 * The table is large (FRAG_MAX_CONTEXTS * FRAG_MAX_SIZE), so it is heap
 * allocated (kvzalloc) rather than embedded in the session struct.
 */
#ifndef _WTPDP_KM_FRAG_H_
#define _WTPDP_KM_FRAG_H_

#include <linux/types.h>
#include "capwap.h"

#define FRAG_MAX_CONTEXTS	8			/* concurrent fragment ids   */
#define FRAG_MAX_SIZE		(16 * 1024)		/* max reassembled bytes      */
#define FRAG_BLOCK		8			/* CAPWAP offset granularity  */
#define FRAG_BLOCKS_MAX		(FRAG_MAX_SIZE / FRAG_BLOCK)
#define CAPWAP_HEADER_MAX	276			/* hdr + radio mac + WSI      */

struct frag_ctx {
	int		in_use;
	unsigned int	frag_id;
	unsigned long	seq;				/* LRU stamp                  */

	unsigned int	hdrlen;
	u8		header[CAPWAP_HEADER_MAX];

	int		last_seen;
	unsigned int	total_len;
	unsigned int	have_blocks;
	unsigned int	need_blocks;
	u8		bitmap[FRAG_BLOCKS_MAX / 8];
	u8		payload[FRAG_MAX_SIZE];
};

struct frag_table {
	struct frag_ctx	ctx[FRAG_MAX_CONTEXTS];
	unsigned long	seq;
};

struct frag_table *frag_table_alloc(void);
void frag_table_free(struct frag_table *t);
void frag_table_reset(struct frag_table *t);

/*
 * Feed one fragment (buf/len is a full CAPWAP datagram with F_FRAG set).
 * On completion returns 1 and writes the reassembled CAPWAP packet
 * (header + full payload) into out (capacity outsz), setting *outlen.
 * Returns 0 if more fragments are needed, or -1 on error/drop.
 */
int frag_input(struct frag_table *t, const u8 *buf, unsigned int len,
	       u8 *out, unsigned int *outlen, unsigned int outsz);

#endif /* _WTPDP_KM_FRAG_H_ */
