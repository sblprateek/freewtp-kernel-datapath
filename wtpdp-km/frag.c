// SPDX-License-Identifier: GPL-2.0
/*
 * frag.c - CAPWAP data-channel reassembly for wtpdp_km
 *
 * Logic port of wtp-dp/src/frag.c. Same bitmap/LRU reassembler; only the
 * allocation (kvzalloc) and the byte-field accessors (kernel byteorder) differ.
 */
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/string.h>

#include "frag.h"

struct frag_table *frag_table_alloc(void)
{
	/* ~128 KB: too large for kmalloc slabs, use kvzalloc. */
	return kvzalloc(sizeof(struct frag_table), GFP_KERNEL);
}

void frag_table_free(struct frag_table *t)
{
	kvfree(t);
}

void frag_table_reset(struct frag_table *t)
{
	if (t)
		memset(t, 0, sizeof(*t));
}

static struct frag_ctx *frag_lookup(struct frag_table *t, unsigned int frag_id)
{
	struct frag_ctx *oldest;
	int i;

	for (i = 0; i < FRAG_MAX_CONTEXTS; i++)
		if (t->ctx[i].in_use && t->ctx[i].frag_id == frag_id)
			return &t->ctx[i];

	for (i = 0; i < FRAG_MAX_CONTEXTS; i++)
		if (!t->ctx[i].in_use)
			return &t->ctx[i];

	oldest = &t->ctx[0];
	for (i = 1; i < FRAG_MAX_CONTEXTS; i++)
		if (t->ctx[i].seq < oldest->seq)
			oldest = &t->ctx[i];

	return oldest;
}

static void frag_reset(struct frag_ctx *c, unsigned int frag_id, unsigned long seq)
{
	memset(c, 0, sizeof(*c));
	c->in_use = 1;
	c->frag_id = frag_id;
	c->seq = seq;
}

static unsigned int count_blocks(const u8 *bitmap, unsigned int blocks)
{
	unsigned int i, n = 0;

	for (i = 0; i < blocks; i++)
		if (bitmap[i / 8] & (1u << (i % 8)))
			n++;
	return n;
}

int frag_input(struct frag_table *t, const u8 *buf, unsigned int len,
	       u8 *out, unsigned int *outlen, unsigned int outsz)
{
	struct frag_ctx *c;
	unsigned int hlen, frag_id, start, paylen, end, sb, eb, b;

	hlen = capwap_hlen(buf, len);
	if (hlen < CAPWAP_HEADER_LEN || hlen > CAPWAP_HEADER_MAX || len < hlen)
		return -1;

	frag_id = GET_CAPWAP_HEADER_FIELD(buf + 4, CAPWAP_FRAG_ID_MASK, CAPWAP_FRAG_ID_SHIFT);
	start = GET_CAPWAP_HEADER_FIELD(buf + 4, CAPWAP_FRAG_OFFS_MASK, CAPWAP_FRAG_OFFS_SHIFT) * 8;
	paylen = len - hlen;
	end = start + paylen;

	if (end > FRAG_MAX_SIZE)
		return -1;

	c = frag_lookup(t, frag_id);
	if (!c->in_use || c->frag_id != frag_id)
		frag_reset(c, frag_id, ++t->seq);
	else
		c->seq = ++t->seq;

	/* The offset-0 fragment carries the real header (with optional fields). */
	if (start == 0) {
		c->hdrlen = hlen;
		memcpy(c->header, buf, hlen);
	}

	if (paylen)
		memcpy(c->payload + start, buf + hlen, paylen);

	sb = start / FRAG_BLOCK;
	eb = (end + FRAG_BLOCK - 1) / FRAG_BLOCK;
	for (b = sb; b < eb; b++)
		c->bitmap[b / 8] |= 1u << (b % 8);

	if (GET_CAPWAP_HEADER_FIELD(buf, CAPWAP_F_LASTFRAG, 0)) {
		c->last_seen = 1;
		c->total_len = end;
		c->need_blocks = (end + FRAG_BLOCK - 1) / FRAG_BLOCK;
	}

	if (!c->last_seen || c->hdrlen == 0)
		return 0;

	c->have_blocks = count_blocks(c->bitmap, c->need_blocks);
	if (c->have_blocks < c->need_blocks)
		return 0;

	if (c->hdrlen + c->total_len > outsz) {
		c->in_use = 0;
		return -1;
	}

	/* Complete: emit header (F_FRAG/LASTFRAG cleared) + the full payload. */
	memcpy(out, c->header, c->hdrlen);
	*(__be32 *)out &= ~(CAPWAP_F_FRAG | CAPWAP_F_LASTFRAG);
	memcpy(out + c->hdrlen, c->payload, c->total_len);
	*outlen = c->hdrlen + c->total_len;

	c->in_use = 0;
	return 1;
}
