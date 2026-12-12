/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */

#ifndef GPUD_GPU_JOBS_H
#define GPUD_GPU_JOBS_H
static int v3d_ver;
struct cl {
	struct bo *bo;
	uint8_t *p;
};

static inline uint32_t
cl_addr(struct cl *c)
{
	return c->bo->offset + (uint32_t)(c->p - c->bo->map);
}

static inline uint8_t *
pkt(struct cl *c, uint8_t opcode, unsigned len)
{
	uint8_t *p = c->p;
	memset(p, 0, len);
	p[0] = opcode;
	c->p += len;
	return p + 1;
}

static inline void
bits(uint8_t *body, unsigned start, unsigned size, uint64_t v)
{
	for (unsigned i = 0; i < size; i++)
		if (v & (1ull << i))
			body[(start + i) / 8] |= (uint8_t)(1u << ((start + i) % 8));
}

enum {
	OP_HALT = 0, OP_FLUSH = 4, OP_START_TILE_BINNING = 6, OP_WAIT_SEMAPHORE = 8, OP_END_OF_RENDERING = 13,
	OP_RETURN = 18, OP_FLUSH_VCD_CACHE = 19, OP_GENERIC_TILE_LIST = 20, OP_BRANCH_IMPLICIT_TILE = 21,
	OP_SUPERTILE_COORDS = 23, OP_CLEAR = 25, OP_END_OF_LOADS = 26, OP_END_OF_TILE = 27,
	OP_STORE_GENERAL = 29, OP_SET_INSTANCEID = 54, OP_PRIM_LIST_FORMAT = 56,
	OP_OCCLUSION_QUERY_COUNTER = 92, OP_NUMBER_OF_LAYERS = 119,
	OP_TILE_BINNING_MODE_CFG = 120, OP_TILE_RENDERING_MODE_CFG = 121, OP_SUPERTILE_CFG = 122,
	OP_TILE_LIST_SET_BASE = 123, OP_TILE_COORDS = 124, OP_TILE_COORDS_IMPLICIT = 125,
	OP_TILE_LIST_INITIAL_BLOCK_SIZE = 126,
};

#define FRAME		64
#define LOG2_TILE	3
#define BLOCK_128B	1
#define BLOCK_64B	0

static inline void
clear_tile(struct cl *c)
{
	if (v3d_ver == 42) {
		uint8_t *b = pkt(c, OP_CLEAR, 2);
		bits(b, 0, 1, 1);
		bits(b, 1, 1, 1);
	} else {
		pkt(c, OP_CLEAR, 1);
	}
}

static inline void
store(struct cl *c, int rt0, struct bo *out)
{
	uint8_t *b = pkt(c, OP_STORE_GENERAL, 13);
	if (!rt0) {
		bits(b, 0, 4, 8);
		return;
	}
	bits(b, 0, 4, 0);
	bits(b, 4, 3, 0);
	bits(b, 12, 6, 27);
	bits(b, 28, 20, FRAME * 4);
	bits(b, 48, 16, FRAME);
	bits(b, 64, 32, out->offset);
}

static inline void
emit_bcl(struct cl *c, bool hang)
{
	bits(pkt(c, OP_NUMBER_OF_LAYERS, 2), 0, 8, 0);
	uint8_t *b = pkt(c, OP_TILE_BINNING_MODE_CFG, 9);
	bits(b, 2, 2, BLOCK_128B);
	bits(b, 4, 2, BLOCK_64B);
	if (v3d_ver != 42) {
		bits(b, 8, 3, LOG2_TILE);
		bits(b, 11, 3, LOG2_TILE);
	}
	bits(b, 32, 16, FRAME - 1);
	bits(b, 48, 16, FRAME - 1);
	pkt(c, OP_FLUSH_VCD_CACHE, 1);
	pkt(c, OP_OCCLUSION_QUERY_COUNTER, 5);
	pkt(c, OP_START_TILE_BINNING, 1);
	if (hang)
		pkt(c, OP_WAIT_SEMAPHORE, 1);
	pkt(c, OP_FLUSH, 1);
}

static inline void
emit_rcl(struct cl *c, struct cl *icl, struct bo *tile_alloc, struct bo *out, uint32_t clear)
{
	float one = 1.0f;
	uint32_t onebits;
	memcpy(&onebits, &one, 4);
	uint8_t *b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
	bits(b, 4, 4, 0);
	bits(b, 8, 16, FRAME);
	bits(b, 24, 16, FRAME);
	bits(b, 46, 1, 1);
	if (v3d_ver != 42) {
		bits(b, 52, 3, LOG2_TILE);
		bits(b, 55, 3, LOG2_TILE);
		b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
		bits(b, 0, 3, 2);
		bits(b, 3, 3, 0);
		bits(b, 7, 11, 0);
		bits(b, 18, 7, FRAME * 1 / 2 - 1);
		bits(b, 25, 2, 0);
		bits(b, 27, 5, 8);
		bits(b, 32, 32, clear);
		b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
		bits(b, 0, 4, 1);
		bits(b, 16, 32, onebits);
	} else {

		b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
		bits(b, 0, 4, 3);
		bits(b, 4, 4, 0);
		bits(b, 8, 32, clear);
		b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
		bits(b, 0, 4, 1);
		bits(b, 4, 2, 0);
		bits(b, 6, 4, 2);
		bits(b, 10, 2, 0);
		b = pkt(c, OP_TILE_RENDERING_MODE_CFG, 9);
		bits(b, 0, 4, 2);
		bits(b, 16, 32, onebits);
	}
	b = pkt(c, OP_TILE_LIST_INITIAL_BLOCK_SIZE, 2);
	bits(b, 0, 2, BLOCK_128B);
	bits(b, 2, 1, 1);
	bits(pkt(c, OP_TILE_LIST_SET_BASE, 5), 0, 32, tile_alloc->offset);
	b = pkt(c, OP_SUPERTILE_CFG, 9);
	bits(b, 0, 8, 0);
	bits(b, 8, 8, 0);
	bits(b, 16, 8, 1);
	bits(b, 24, 8, 1);
	bits(b, 32, 12, 1);
	bits(b, 44, 12, 1);
	bits(b, 61, 3, 0);

	for (int i = 0; i < 2; i++) {
		pkt(c, OP_TILE_COORDS, 4);
		pkt(c, OP_END_OF_LOADS, 1);
		store(c, 0, NULL);
		if (i == 0)
			clear_tile(c);
		pkt(c, OP_END_OF_TILE, 1);
	}
	pkt(c, OP_FLUSH_VCD_CACHE, 1);

	uint32_t start = cl_addr(icl);
	pkt(icl, OP_TILE_COORDS_IMPLICIT, 1);
	pkt(icl, OP_END_OF_LOADS, 1);
	bits(pkt(icl, OP_PRIM_LIST_FORMAT, 2), 0, 6, 2);
	pkt(icl, OP_SET_INSTANCEID, 5);
	pkt(icl, OP_BRANCH_IMPLICIT_TILE, 2);
	store(icl, 1, out);
	clear_tile(icl);
	pkt(icl, OP_END_OF_TILE, 1);
	pkt(icl, OP_RETURN, 1);
	b = pkt(c, OP_GENERIC_TILE_LIST, 9);
	bits(b, 0, 32, start);
	bits(b, 32, 32, cl_addr(icl));
	pkt(c, OP_SUPERTILE_COORDS, 3);
	pkt(c, OP_END_OF_RENDERING, 1);
}

#define TFU71_ICFG_OTYPE_SHIFT	16
#define TFU71_ICFG_IFORMAT_SHIFT 23
#define TFU71_IOC_FORMAT_SHIFT	12
#define TFU71_IOC_STRIDE_SHIFT	16
#define TFU42_ICFG_TTYPE_SHIFT	9
#define TFU42_ICFG_FORMAT_SHIFT	18
#define TFU42_IOA_FORMAT_SHIFT	3
#define TFU42_FORMAT_UIF_NO_XOR	6
#define TFU_FORMAT_RASTER	0
#define TEXTURE_RGBA8		4

static inline bool
tfu_args(struct gpud_gpu_submit_tfu *t, uint32_t src, uint32_t dst, uint32_t w, uint32_t h)
{
	t->iia = src;
	t->iis = w;
	t->ios = (h << 16) | w;
	if (v3d_ver == 42) {
		if (w % 32 || h % 8) {
			printf("gputest" ": a %ux%u TFU copy: V3D 4.2's (UIF) needs a width of 32s and a height of 8s\n",
			    w, h);
			return false;
		}
		t->icfg = (TFU_FORMAT_RASTER << TFU42_ICFG_FORMAT_SHIFT) | (TEXTURE_RGBA8 << TFU42_ICFG_TTYPE_SHIFT);
		t->ioa = dst | (TFU42_FORMAT_UIF_NO_XOR << TFU42_IOA_FORMAT_SHIFT);
	} else {
		t->icfg = (TFU_FORMAT_RASTER << TFU71_ICFG_IFORMAT_SHIFT) | (TEXTURE_RGBA8 << TFU71_ICFG_OTYPE_SHIFT);
		t->ioa = dst;
		t->v71.ioc = (TFU_FORMAT_RASTER << TFU71_IOC_FORMAT_SHIFT) | (w << TFU71_IOC_STRIDE_SHIFT);
	}
	return true;
}

static inline uint32_t
tfu_out_word(uint32_t i, uint32_t w, uint32_t h)
{
	if (v3d_ver != 42)
		return i;
	uint32_t x = i % w, y = i / w, bx = x / 8, by = y / 8, px = x % 8, py = y % 8;
	uint32_t block = (bx / 4) * 4 * (h / 8) + by * 4 + bx % 4;
	return block * 64 + (py / 4) * 32 + (px / 4) * 16 + (py % 4) * 4 + px % 4;
}

static inline void
tfu_expected(const uint32_t *src, uint32_t w, uint32_t h, uint32_t *out)
{
	for (uint32_t i = 0; i < w * h; i++)
		out[tfu_out_word(i, w, h)] = src[i];
}

static const uint64_t csd_shader_71[] = { 0x38200000bb03f000ull, 0x38000000bb03f000ull, 0x38000000bb03f000ull };
static const uint64_t csd_shader_42[] = { 0x3c203186bb800000ull, 0x3c003186bb800000ull, 0x3c003186bb800000ull };
#define CSD_SHADER_SIZE	sizeof(csd_shader_71)

static inline const uint64_t *
csd_shader(void)
{
	return v3d_ver == 42 ? csd_shader_42 : csd_shader_71;
}

static inline uint32_t
csd_cfg4(uint32_t batches, int rev)
{
	return v3d_ver != 42 && rev >= 6 ? batches : batches - 1;
}

#endif
