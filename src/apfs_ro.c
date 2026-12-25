/* SPDX-License-Identifier: GPL-2.0-only */
#include "apfs_ro.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OBJ_PHYSICAL  0x40000000U
#define T_INODE       3U
#define T_EXTENT      8U
#define T_DREC        9U
#define BTNODE_ROOT   1U
#define BTNODE_LEAF   2U
#define BTNODE_FIXED  4U
#define OID_MASK      ((1ULL << 60) - 1ULL)

#define BLK_CACHE_SLOTS 256

static inline uint16_t rd16(const uint8_t *p)
{
	uint16_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint32_t rd32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint64_t rd64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void wr32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

struct blk_slot {
	uint64_t paddr;
	int valid;
	uint8_t *buf;
};

struct apfs_nx {
	int fd;
	uint32_t bs;
	uint64_t xid;
	uint64_t omap_tree;
	uint64_t volumes[100];
	size_t n_volumes;
	struct blk_slot cache[BLK_CACHE_SLOTS];
};

struct apfs_vol {
	struct apfs_nx *nx;
	uint64_t xid;
	uint64_t omap_tree;
	uint64_t root;
	uint64_t fext;
	int physical;
	int hashed_names;
	char name[256];
};

static const struct {
	uint32_t id;
	const char *name;
} mav10_image_table[] = {
	{ 6, "apps.mbn" },
	{ 8, "qdsp6sw.mbn" },
	{ 16, "efs1.bin" },
	{ 21, "sbl1.mbn" },
	{ 23, "rpm.mbn" },
	{ 25, "tz.mbn" },
	{ 28, "dsp3.mbn" },
	{ 29, "acdb.mbn" },
	{ 30, "wdt.mbn" },
	{ 31, "mba.mbn" },
	{ 0x43414C00U, "bbcl.mbn" },
	{ 0x43464700U, "bbcfg.mbn" },
	{ 0x50524F56U, "bbpv.mbn" },
};

static int pread_full(int fd, void *buf, size_t len, uint64_t off)
{
	uint8_t *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t r = pread(fd, p + done, len - done, (off_t)(off + done));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -EIO;
		done += (size_t)r;
	}
	return 0;
}

static const uint8_t *nx_block(struct apfs_nx *nx, uint64_t paddr)
{
	size_t idx = (size_t)(paddr % BLK_CACHE_SLOTS);
	struct blk_slot *s = &nx->cache[idx];

	if (s->valid && s->paddr == paddr)
		return s->buf;
	if (!s->buf) {
		s->buf = malloc(nx->bs);
		if (!s->buf)
			return NULL;
	}
	if (pread_full(nx->fd, s->buf, nx->bs, paddr * nx->bs) < 0) {
		s->valid = 0;
		return NULL;
	}
	s->paddr = paddr;
	s->valid = 1;
	return s->buf;
}

static void nx_close(struct apfs_nx *nx)
{
	for (size_t i = 0; i < BLK_CACHE_SLOTS; i++)
		free(nx->cache[i].buf);
	if (nx->fd >= 0)
		close(nx->fd);
	memset(nx, 0, sizeof(*nx));
	nx->fd = -1;
}

static int nx_open(struct apfs_nx *nx, const char *path)
{
	uint8_t head[4096];
	uint8_t *best = NULL;
	uint32_t desc_blocks;
	uint64_t desc_base;

	memset(nx, 0, sizeof(*nx));
	nx->fd = open(path, O_RDONLY);
	if (nx->fd < 0)
		return -errno;

	if (pread_full(nx->fd, head, sizeof(head), 0) < 0) {
		nx_close(nx);
		return -EIO;
	}
	if (memcmp(head + 32, "NXSB", 4) != 0) {
		nx_close(nx);
		return -EINVAL;
	}

	nx->bs = rd32(head + 36);
	if (nx->bs < 4096 || nx->bs > 65536 || (nx->bs & (nx->bs - 1)) != 0) {
		nx_close(nx);
		return -EINVAL;
	}

	best = malloc(nx->bs);
	if (!best) {
		nx_close(nx);
		return -ENOMEM;
	}
	if (pread_full(nx->fd, best, nx->bs, 0) < 0) {
		free(best);
		nx_close(nx);
		return -EIO;
	}

	desc_blocks = rd32(best + 104);
	desc_base = rd64(best + 112);
	if ((desc_blocks & 0x80000000U) == 0 && desc_blocks < 4096) {
		for (uint32_t i = 0; i < desc_blocks; i++) {
			const uint8_t *b = nx_block(nx, desc_base + i);
			if (b && memcmp(b + 32, "NXSB", 4) == 0 && rd64(b + 16) > rd64(best + 16))
				memcpy(best, b, nx->bs);
		}
	}

	nx->xid = rd64(best + 16);
	const uint8_t *omap_blk = nx_block(nx, rd64(best + 160));
	if (!omap_blk) {
		free(best);
		nx_close(nx);
		return -EIO;
	}
	nx->omap_tree = rd64(omap_blk + 48);
	for (size_t i = 0; i < 100; i++) {
		uint64_t v = rd64(best + 184 + i * 8);
		if (v)
			nx->volumes[nx->n_volumes++] = v;
	}
	free(best);
	return 0;
}

typedef int (*bt_cmp_fn)(const uint8_t *key, uint16_t klen, void *ctx);
typedef int (*bt_emit_fn)(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx);

static int bt_iterate(struct apfs_nx *nx, uint64_t root_paddr,
		      int is_virtual, uint64_t omap_tree, uint64_t xid,
		      bt_cmp_fn cmp, bt_emit_fn emit, void *ctx);

struct omap_ctx {
	uint64_t oid;
	uint64_t max_xid;
	uint64_t best_xid;
	uint64_t paddr;
	int found;
};

static int cmp_omap(const uint8_t *key, uint16_t klen, void *ctx)
{
	const struct omap_ctx *oc = ctx;
	uint64_t k_oid;

	if (klen < 8)
		return -1;
	k_oid = rd64(key);
	if (k_oid > oc->oid)
		return 1;
	if (k_oid < oc->oid)
		return -1;
	return 0;
}

static int emit_omap(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx)
{
	struct omap_ctx *oc = ctx;
	uint64_t k_oid, k_xid;

	if (klen < 16 || vlen < 16 || !val)
		return 0;
	k_oid = rd64(key);
	k_xid = rd64(key + 8);
	if (k_oid == oc->oid && k_xid <= oc->max_xid) {
		if (!oc->found || k_xid > oc->best_xid) {
			oc->best_xid = k_xid;
			oc->paddr = rd64(val + 8);
			oc->found = 1;
		}
	}
	return 0;
}

static int omap_lookup(struct apfs_nx *nx, uint64_t omap_tree, uint64_t oid, uint64_t xid, uint64_t *paddr_out)
{
	struct omap_ctx oc = { .oid = oid, .max_xid = xid };
	int rc = bt_iterate(nx, omap_tree, 0, 0, 0, cmp_omap, emit_omap, &oc);
	if (rc < 0)
		return rc;
	if (!oc.found)
		return -ENOENT;
	*paddr_out = oc.paddr;
	return 0;
}

static int bt_walk_node(struct apfs_nx *nx, uint64_t paddr,
			int is_virtual, uint64_t omap_tree, uint64_t xid,
			bt_cmp_fn cmp, bt_emit_fn emit, void *ctx, int depth)
{
	const uint8_t *blk;
	uint8_t *node;
	uint16_t flags, toc_off, toc_len;
	uint32_t nkeys;
	size_t keys_base, vend;
	int rc = 0;

	if (depth > 24)
		return -ELOOP;
	blk = nx_block(nx, paddr);
	if (!blk)
		return -EIO;
	node = malloc(nx->bs);
	if (!node)
		return -ENOMEM;
	memcpy(node, blk, nx->bs);

	flags = rd16(node + 32);
	nkeys = rd32(node + 36);
	toc_off = rd16(node + 40);
	toc_len = rd16(node + 42);
	keys_base = 56U + toc_off + toc_len;
	vend = nx->bs - ((flags & BTNODE_ROOT) ? 40U : 0U);
	if (keys_base > vend || nkeys > 4096) {
		free(node);
		return -EINVAL;
	}

	if (flags & BTNODE_LEAF) {
		for (uint32_t i = 0; i < nkeys; i++) {
			uint16_t k_off, k_len, v_off, v_len;
			if (flags & BTNODE_FIXED) {
				size_t eoff = 56U + toc_off + 4U * i;
				if (eoff + 4 > keys_base) { rc = -EINVAL; break; }
				k_off = rd16(node + eoff);
				v_off = rd16(node + eoff + 2);
				k_len = 16;
				v_len = 16;
			} else {
				size_t eoff = 56U + toc_off + 8U * i;
				if (eoff + 8 > keys_base) { rc = -EINVAL; break; }
				k_off = rd16(node + eoff);
				k_len = rd16(node + eoff + 2);
				v_off = rd16(node + eoff + 4);
				v_len = rd16(node + eoff + 6);
			}
			if (keys_base + k_off + k_len > vend) { rc = -EINVAL; break; }
			const uint8_t *key = node + keys_base + k_off;
			const uint8_t *val = NULL;
			if (v_off != 0xFFFFU) {
				if (v_off > vend || v_len > v_off) { rc = -EINVAL; break; }
				val = node + vend - v_off;
			}
			if (cmp(key, k_len, ctx) == 0) {
				rc = emit(key, k_len, val, v_len, ctx);
				if (rc != 0)
					break;
			}
		}
		free(node);
		return rc < 0 ? rc : 0;
	}

	for (uint32_t i = 0; i < nkeys; i++) {
		uint16_t k_off, k_len, v_off, v_len;
		uint16_t nk_off = 0, nk_len = 0;
		const uint8_t *key, *val, *nxt = NULL;
		uint64_t child_oid, child_paddr;

		if (flags & BTNODE_FIXED) {
			size_t eoff = 56U + toc_off + 4U * i;
			if (eoff + 4 > keys_base) { rc = -EINVAL; break; }
			k_off = rd16(node + eoff);
			v_off = rd16(node + eoff + 2);
			k_len = 16;
			v_len = 8;
			if (i + 1 < nkeys) {
				nk_off = rd16(node + eoff + 4);
				nk_len = 16;
			}
		} else {
			size_t eoff = 56U + toc_off + 8U * i;
			if (eoff + 8 > keys_base) { rc = -EINVAL; break; }
			k_off = rd16(node + eoff);
			k_len = rd16(node + eoff + 2);
			v_off = rd16(node + eoff + 4);
			v_len = rd16(node + eoff + 6);
			if (i + 1 < nkeys) {
				nk_off = rd16(node + eoff + 8);
				nk_len = rd16(node + eoff + 10);
			}
		}
		if (keys_base + k_off + k_len > vend) { rc = -EINVAL; break; }
		key = node + keys_base + k_off;
		if (cmp(key, k_len, ctx) > 0)
			break;
		if (i + 1 < nkeys) {
			if (keys_base + nk_off + nk_len > vend) { rc = -EINVAL; break; }
			nxt = node + keys_base + nk_off;
			if (cmp(nxt, nk_len, ctx) < 0)
				continue;
		}
		if (v_off == 0xFFFFU || v_off > vend || v_len < 8 || v_len > v_off) {
			rc = -EINVAL;
			break;
		}
		val = node + vend - v_off;
		child_oid = rd64(val);
		if (is_virtual) {
			rc = omap_lookup(nx, omap_tree, child_oid, xid, &child_paddr);
			if (rc < 0)
				break;
		} else {
			child_paddr = child_oid;
		}
		rc = bt_walk_node(nx, child_paddr, is_virtual, omap_tree, xid,
				  cmp, emit, ctx, depth + 1);
		if (rc != 0)
			break;
	}
	free(node);
	return rc < 0 ? rc : 0;
}

static int bt_iterate(struct apfs_nx *nx, uint64_t root_paddr,
		      int is_virtual, uint64_t omap_tree, uint64_t xid,
		      bt_cmp_fn cmp, bt_emit_fn emit, void *ctx)
{
	return bt_walk_node(nx, root_paddr, is_virtual, omap_tree, xid, cmp, emit, ctx, 0);
}

static int vol_open_by_name(struct apfs_nx *nx, const char *target, struct apfs_vol *vol)
{
	for (size_t i = 0; i < nx->n_volumes; i++) {
		uint64_t vaddr = 0;
		const uint8_t *sb;

		if (omap_lookup(nx, nx->omap_tree, nx->volumes[i], nx->xid, &vaddr) < 0)
			continue;
		sb = nx_block(nx, vaddr);
		if (!sb || memcmp(sb + 32, "APSB", 4) != 0)
			continue;

		char vname[256];
		memcpy(vname, sb + 704, sizeof(vname));
		vname[sizeof(vname) - 1] = '\0';
		if (strcmp(vname, target) != 0)
			continue;

		uint64_t fs_flags = rd64(sb + 264);
		if ((fs_flags & 1ULL) == 0) {
			fprintf(stderr, "[apfs] volume '%s' is encrypted\n", target);
			return -EACCES;
		}
		uint64_t incompat = rd64(sb + 56);
		uint32_t root_type = rd32(sb + 116);
		const uint8_t *omap_blk = nx_block(nx, rd64(sb + 128));
		if (!omap_blk)
			return -EIO;

		memset(vol, 0, sizeof(*vol));
		vol->nx = nx;
		vol->xid = rd64(sb + 16);
		vol->omap_tree = rd64(omap_blk + 48);
		vol->physical = (root_type & OBJ_PHYSICAL) != 0;
		vol->hashed_names = (incompat & (1ULL | 8ULL)) != 0;
		vol->fext = rd64(sb + 1032);
		snprintf(vol->name, sizeof(vol->name), "%s", vname);

		uint64_t root_oid = rd64(sb + 136);
		if (vol->physical) {
			vol->root = root_oid;
		} else {
			int rc = omap_lookup(nx, vol->omap_tree, root_oid, vol->xid, &vol->root);
			if (rc < 0)
				return rc;
		}
		return 0;
	}
	return -ENOENT;
}

struct rec_cmp_ctx {
	uint64_t oid;
	uint64_t kind;
	void *user;
};

static int cmp_obj_kind(const uint8_t *key, uint16_t klen, void *ctx)
{
	const struct rec_cmp_ctx *rc = ctx;
	uint64_t k, k_oid, k_kind;

	if (klen < 8)
		return -1;
	k = rd64(key);
	k_oid = k & OID_MASK;
	k_kind = k >> 60;
	if (k_oid > rc->oid)
		return 1;
	if (k_oid < rc->oid)
		return -1;
	if (k_kind > rc->kind)
		return 1;
	if (k_kind < rc->kind)
		return -1;
	return 0;
}

struct drec_find_ctx {
	struct rec_cmp_ctx base;
	int hashed;
	const char *name;
	uint64_t file_id;
	uint8_t dt;
	int found;
};

static int emit_drec_find(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx)
{
	struct drec_find_ctx *df = ctx;
	uint16_t nlen;
	const char *kname;

	if (!val || vlen < 18)
		return 0;
	if (df->hashed) {
		if (klen < 12) return 0;
		nlen = (uint16_t)(rd32(key + 8) & 0x3FFU);
		if (nlen == 0 || 12U + nlen > klen) return 0;
		kname = (const char *)(key + 12);
	} else {
		if (klen < 10) return 0;
		nlen = rd16(key + 8);
		if (nlen == 0 || 10U + nlen > klen) return 0;
		kname = (const char *)(key + 10);
	}
	size_t slen = nlen - 1U;
	if (strlen(df->name) == slen && memcmp(kname, df->name, slen) == 0) {
		df->file_id = rd64(val);
		df->dt = (uint8_t)(rd16(val + 16) & 0xFU);
		df->found = 1;
		return 1;
	}
	return 0;
}

typedef int (*dir_cb_fn)(const char *name, uint64_t oid, uint8_t dt, void *ctx);

struct drec_list_ctx {
	struct rec_cmp_ctx base;
	int hashed;
	dir_cb_fn cb;
	void *cb_ctx;
};

static int emit_drec_list(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx)
{
	struct drec_list_ctx *dl = ctx;
	uint16_t nlen;
	const char *kname;
	char namebuf[512];

	if (!val || vlen < 18)
		return 0;
	if (dl->hashed) {
		if (klen < 12) return 0;
		nlen = (uint16_t)(rd32(key + 8) & 0x3FFU);
		if (nlen == 0 || 12U + nlen > klen) return 0;
		kname = (const char *)(key + 12);
	} else {
		if (klen < 10) return 0;
		nlen = rd16(key + 8);
		if (nlen == 0 || 10U + nlen > klen) return 0;
		kname = (const char *)(key + 10);
	}
	size_t slen = nlen - 1U;
	if (slen >= sizeof(namebuf))
		slen = sizeof(namebuf) - 1U;
	memcpy(namebuf, kname, slen);
	namebuf[slen] = '\0';
	return dl->cb(namebuf, rd64(val), (uint8_t)(rd16(val + 16) & 0xFU), dl->cb_ctx);
}

static int vol_lookup(struct apfs_vol *vol, const char *path, uint64_t *oid_out)
{
	char tmp[512];
	uint64_t oid = 2;
	char *saveptr = NULL, *tok;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (tok = strtok_r(tmp, "/", &saveptr); tok != NULL; tok = strtok_r(NULL, "/", &saveptr)) {
		struct drec_find_ctx df = {
			.base = { .oid = oid, .kind = T_DREC },
			.hashed = vol->hashed_names,
			.name = tok,
		};
		int rc = bt_iterate(vol->nx, vol->root, !vol->physical,
				    vol->omap_tree, vol->xid,
				    cmp_obj_kind, emit_drec_find, &df);
		if (rc < 0)
			return rc;
		if (!df.found)
			return -ENOENT;
		oid = df.file_id;
	}
	*oid_out = oid;
	return 0;
}

static int vol_list_dir(struct apfs_vol *vol, uint64_t dir_oid, dir_cb_fn cb, void *ctx)
{
	struct drec_list_ctx dl = {
		.base = { .oid = dir_oid, .kind = T_DREC },
		.hashed = vol->hashed_names,
		.cb = cb,
		.cb_ctx = ctx,
	};
	return bt_iterate(vol->nx, vol->root, !vol->physical,
			  vol->omap_tree, vol->xid,
			  cmp_obj_kind, emit_drec_list, &dl);
}

struct inode_ctx {
	struct rec_cmp_ctx base;
	uint64_t private_id;
	uint32_t bsd_flags;
	uint64_t size;
	int found;
	int has_size;
};

static int emit_inode(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx)
{
	struct inode_ctx *ic = ctx;
	(void)key;
	(void)klen;

	if (!val || vlen < 96)
		return 0;
	ic->private_id = rd64(val + 8);
	ic->bsd_flags = rd32(val + 68);
	uint16_t nxfields = rd16(val + 92);
	size_t data_off = 96U + 4U * nxfields;
	if (data_off > vlen)
		return -EINVAL;
	for (uint16_t i = 0; i < nxfields; i++) {
		uint8_t xtype = val[96U + 4U * i];
		uint16_t xsize = rd16(val + 96U + 4U * i + 2U);
		if (data_off + xsize > vlen)
			return -EINVAL;
		if (xtype == 8 && xsize >= 8) {
			ic->size = rd64(val + data_off);
			ic->has_size = 1;
		}
		data_off += (xsize + 7U) & ~7U;
	}
	ic->found = 1;
	return 1;
}

struct extent {
	uint64_t logical;
	uint64_t length;
	uint64_t block;
};

struct ext_list_ctx {
	struct rec_cmp_ctx base;
	struct extent *items;
	size_t count;
	size_t cap;
};

static int add_extent(struct ext_list_ctx *el, uint64_t logical, uint64_t length, uint64_t block)
{
	if (el->count == el->cap) {
		size_t ncap = el->cap ? el->cap * 2 : 16;
		struct extent *n = realloc(el->items, ncap * sizeof(*n));
		if (!n)
			return -ENOMEM;
		el->items = n;
		el->cap = ncap;
	}
	el->items[el->count++] = (struct extent){ logical, length, block };
	return 0;
}

static int emit_extent(const uint8_t *key, uint16_t klen, const uint8_t *val, uint16_t vlen, void *ctx)
{
	struct ext_list_ctx *el = ctx;
	if (klen < 16 || !val || vlen < 16)
		return 0;
	uint64_t logical = rd64(key + 8);
	uint64_t len_raw = rd64(val);
	uint64_t length = len_raw & ((1ULL << 56) - 1ULL);
	uint64_t block = rd64(val + 8);
	return add_extent(el, logical, length, block);
}

static int cmp_fext(const uint8_t *key, uint16_t klen, void *ctx)
{
	const struct ext_list_ctx *el = ctx;
	uint64_t k;
	if (klen < 8)
		return -1;
	k = rd64(key);
	if (k > el->base.oid) return 1;
	if (k < el->base.oid) return -1;
	return 0;
}

static int cmp_ext_sort(const void *a, const void *b)
{
	const struct extent *ea = a, *eb = b;
	if (ea->logical < eb->logical) return -1;
	if (ea->logical > eb->logical) return 1;
	return 0;
}

static int vol_read_oid(struct apfs_vol *vol, uint64_t oid, uint8_t **data_out, size_t *len_out)
{
	struct inode_ctx ic = { .base = { .oid = oid, .kind = T_INODE } };
	int rc = bt_iterate(vol->nx, vol->root, !vol->physical,
			    vol->omap_tree, vol->xid,
			    cmp_obj_kind, emit_inode, &ic);
	if (rc < 0)
		return rc;
	if (!ic.found)
		return -ENOENT;
	if (ic.bsd_flags & 0x20U) {
		fprintf(stderr, "[apfs] UF_COMPRESSED file not supported\n");
		return -ENOTSUP;
	}
	uint64_t size = ic.has_size ? ic.size : 0;
	if (size > 64ULL * 1024ULL * 1024ULL)
		return -EFBIG;
	uint8_t *buf = calloc(1, size ? (size_t)size : 1);
	if (!buf)
		return -ENOMEM;

	struct ext_list_ctx el = { .base = { .oid = ic.private_id, .kind = T_EXTENT } };
	rc = bt_iterate(vol->nx, vol->root, !vol->physical,
			vol->omap_tree, vol->xid,
			cmp_obj_kind, emit_extent, &el);
	if (rc == 0 && el.count == 0 && vol->fext) {
		rc = bt_iterate(vol->nx, vol->fext, 0, 0, 0,
				cmp_fext, emit_extent, &el);
	}
	if (rc < 0) {
		free(el.items);
		free(buf);
		return rc;
	}
	qsort(el.items, el.count, sizeof(*el.items), cmp_ext_sort);
	for (size_t i = 0; i < el.count; i++) {
		const struct extent *e = &el.items[i];
		if (e->logical >= size || e->block == 0)
			continue;
		size_t to_read = (size_t)e->length;
		if (e->logical + to_read > size)
			to_read = (size_t)(size - e->logical);
		if (pread_full(vol->nx->fd, buf + e->logical, to_read,
			       e->block * vol->nx->bs) < 0) {
			free(el.items);
			free(buf);
			return -EIO;
		}
	}
	free(el.items);
	*data_out = buf;
	*len_out = (size_t)size;
	return 0;
}

static int vol_read_path(struct apfs_vol *vol, const char *path, uint8_t **data_out, size_t *len_out)
{
	uint64_t oid = 0;
	int rc = vol_lookup(vol, path, &oid);
	if (rc < 0)
		return rc;
	return vol_read_oid(vol, oid, data_out, len_out);
}

static int der_tlv(const uint8_t *buf, size_t total, size_t off,
		   uint8_t *tag_out, size_t *val_off, size_t *end_off)
{
	if (off + 2 > total)
		return -EINVAL;
	*tag_out = buf[off++];
	uint8_t l = buf[off++];
	size_t len;
	if ((l & 0x80U) == 0) {
		len = l;
	} else {
		uint8_t n = l & 0x7FU;
		if (n == 0 || n > 4 || off + n > total)
			return -EINVAL;
		len = 0;
		for (uint8_t i = 0; i < n; i++)
			len = (len << 8) | buf[off++];
	}
	if (off + len > total)
		return -EINVAL;
	*val_off = off;
	*end_off = off + len;
	return 0;
}

static int unwrap_im4p_payload(const uint8_t *img4, size_t img4_len,
			       const char *expected_fourcc,
			       uint8_t **out, size_t *out_len)
{
	uint8_t tag;
	size_t s, e, p, end;

	if (der_tlv(img4, img4_len, 0, &tag, &p, &end) < 0 || tag != 0x30)
		return -EINVAL;
	if (der_tlv(img4, end, p, &tag, &s, &e) < 0 || tag != 0x16 ||
	    e - s != 4 || memcmp(img4 + s, "IMG4", 4) != 0)
		return -EINVAL;
	if (der_tlv(img4, end, e, &tag, &p, &end) < 0 || tag != 0x30)
		return -EINVAL;
	if (der_tlv(img4, end, p, &tag, &s, &e) < 0 || tag != 0x16 ||
	    e - s != 4 || memcmp(img4 + s, "IM4P", 4) != 0)
		return -EINVAL;
	if (der_tlv(img4, end, e, &tag, &s, &e) < 0 ||
	    e - s != 4 || memcmp(img4 + s, expected_fourcc, 4) != 0)
		return -EINVAL;
	if (der_tlv(img4, end, e, &tag, &s, &e) < 0) /* version */
		return -EINVAL;
	if (der_tlv(img4, end, e, &tag, &s, &e) < 0 || tag != 0x04)
		return -EINVAL;

	*out_len = e - s;
	*out = malloc(*out_len);
	if (!*out)
		return -ENOMEM;
	memcpy(*out, img4 + s, *out_len);
	return 0;
}

static uint8_t *wrap_mav10_hdr(uint32_t fourcc, uint32_t load_addr, const uint8_t *payload, size_t plen, size_t *out_len)
{
	uint8_t *buf = calloc(1, 40 + plen);
	if (!buf)
		return NULL;
	wr32(buf + 0, fourcc);
	wr32(buf + 4, 3);
	wr32(buf + 8, 0);
	wr32(buf + 12, load_addr);
	wr32(buf + 16, (uint32_t)plen);
	wr32(buf + 20, (uint32_t)plen);
	memcpy(buf + 40, payload, plen);
	*out_len = 40 + plen;
	return buf;
}

static int fw_add_image(struct mav10_fw_set *fw, uint32_t id, const char *name, uint8_t *data, size_t len)
{
	struct mav10_image *arr = realloc(fw->images, (fw->n_images + 1) * sizeof(*arr));
	if (!arr)
		return -ENOMEM;
	fw->images = arr;
	struct mav10_image *img = &fw->images[fw->n_images++];
	memset(img, 0, sizeof(*img));
	img->id = id;
	snprintf(img->name, sizeof(img->name), "%s", name);
	img->data = data;
	img->len = len;
	return 0;
}

static uint32_t lookup_id_by_name(const char *name)
{
	for (size_t i = 0; i < sizeof(mav10_image_table) / sizeof(mav10_image_table[0]); i++) {
		if (strcmp(mav10_image_table[i].name, name) == 0)
			return mav10_image_table[i].id;
	}
	return 0;
}

struct preboot_cb_ctx {
	struct apfs_vol *vol;
	const char *bb_dir;
	struct mav10_fw_set *fw;
	int err;
};

static int on_preboot_entry(const char *name, uint64_t oid, uint8_t dt, void *ctx)
{
	struct preboot_cb_ctx *pc = ctx;
	(void)oid;
	if (dt == 4)
		return 0;
	size_t nlen = strlen(name);
	if (nlen < 4 || strcmp(name + nlen - 4, ".mbn") != 0)
		return 0;
	uint32_t id = lookup_id_by_name(name);
	if (id == 0)
		return 0;
	char full[600];
	snprintf(full, sizeof(full), "%s/%s", pc->bb_dir, name);
	uint8_t *data = NULL;
	size_t len = 0;
	int rc = vol_read_path(pc->vol, full, &data, &len);
	if (rc < 0) {
		pc->err = rc;
		return rc;
	}
	rc = fw_add_image(pc->fw, id, name, data, len);
	if (rc < 0) {
		free(data);
		pc->err = rc;
		return rc;
	}
	return 0;
}

struct hw_cb_ctx {
	char bbpv_name[256];
	char bbcl_name[256];
	int bbpv_count;
	int bbcl_count;
};

static int on_hw_entry(const char *name, uint64_t oid, uint8_t dt, void *ctx)
{
	struct hw_cb_ctx *hc = ctx;
	(void)oid;
	if (dt == 4)
		return 0;
	if (strncmp(name, "bbpv-", 5) == 0) {
		snprintf(hc->bbpv_name, sizeof(hc->bbpv_name), "%s", name);
		hc->bbpv_count++;
	} else if (strncmp(name, "bbcl-", 5) == 0) {
		snprintf(hc->bbcl_name, sizeof(hc->bbcl_name), "%s", name);
		hc->bbcl_count++;
	}
	return 0;
}

static int probe_apfs_device(const char *blk_path, struct apfs_nx *nx)
{
	if (blk_path)
		return nx_open(nx, blk_path);
	static const char *const candidates[] = {
		"/dev/nvme0n1p1",
		"/dev/nvme0n1p2",
		"/dev/nvme0n1p3",
		"/dev/nvme0n1p4",
	};
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if (nx_open(nx, candidates[i]) == 0)
			return 0;
	}
	return -ENOENT;
}

int mav10_load_from_apfs(const char *blk_path, struct mav10_fw_set *out)
{
	struct apfs_nx nx;
	struct apfs_vol v_preboot, v_bb, v_hw;
	uint8_t *act = NULL;
	size_t act_len = 0;
	int rc;

	memset(out, 0, sizeof(*out));
	rc = probe_apfs_device(blk_path, &nx);
	if (rc < 0) {
		fprintf(stderr, "[apfs] failed to open APFS container (%s)\n", strerror(-rc));
		return rc;
	}

	if ((rc = vol_open_by_name(&nx, "Preboot", &v_preboot)) < 0 ||
	    (rc = vol_open_by_name(&nx, "Baseband Data", &v_bb)) < 0) {
		fprintf(stderr, "[apfs] required APFS volume missing (%s)\n", strerror(-rc));
		nx_close(&nx);
		return rc;
	}

	rc = vol_read_path(&v_preboot, "/active", &act, &act_len);
	if (rc < 0 || act_len == 0 || act_len > 128) {
		fprintf(stderr, "[apfs] failed to read /active from Preboot\n");
		free(act);
		nx_close(&nx);
		return rc < 0 ? rc : -EINVAL;
	}
	char active[160];
	size_t n = 0;
	while (n < act_len && act[n] != '\0' && act[n] != '\n' && act[n] != '\r' && act[n] != ' ')
		n++;
	memcpy(active, act, n);
	active[n] = '\0';
	free(act);

	char bb_dir[256];
	uint64_t bb_oid = 0;
	int mav13 = 0;
	snprintf(bb_dir, sizeof(bb_dir), "/%s/usr/local/standalone/firmware/Baseband/Mav10", active);
	rc = vol_lookup(&v_preboot, bb_dir, &bb_oid);
	if (rc < 0) {
		snprintf(bb_dir, sizeof(bb_dir), "/%s/usr/local/standalone/firmware/Baseband/Mav13", active);
		rc = vol_lookup(&v_preboot, bb_dir, &bb_oid);
		mav13 = 1;
	}
	if (rc < 0) {
		fprintf(stderr, "[apfs] Mav10/Mav13 directory missing in Preboot\n");
		nx_close(&nx);
		return rc;
	}

	struct preboot_cb_ctx pctx = { .vol = &v_preboot, .bb_dir = bb_dir, .fw = out };
	rc = vol_list_dir(&v_preboot, bb_oid, on_preboot_entry, &pctx);
	if (rc < 0 || pctx.err < 0) {
		mav10_fw_free(out);
		nx_close(&nx);
		return rc < 0 ? rc : pctx.err;
	}

	char tkt_path[300];
	snprintf(tkt_path, sizeof(tkt_path), "%s/bbticket.der", bb_dir);
	rc = vol_read_path(&v_preboot, tkt_path, &out->bbticket, &out->bbticket_len);
	if (rc < 0) {
		fprintf(stderr, "[apfs] bbticket.der missing in Preboot\n");
		mav10_fw_free(out);
		nx_close(&nx);
		return rc;
	}

	uint8_t *efs1 = NULL;
	size_t efs1_len = 0;
	rc = vol_read_path(&v_bb, "/bbfs/efs1.bin", &efs1, &efs1_len);
	if (rc < 0) {
		fprintf(stderr, "[apfs] /bbfs/efs1.bin missing in Baseband Data\n");
		mav10_fw_free(out);
		nx_close(&nx);
		return rc;
	}
	if ((rc = fw_add_image(out, 16, "efs1.bin", efs1, efs1_len)) < 0) {
		free(efs1);
		mav10_fw_free(out);
		nx_close(&nx);
		return rc;
	}

	if (!mav13) {
		if ((rc = vol_open_by_name(&nx, "Hardware", &v_hw)) < 0) {
			fprintf(stderr, "[apfs] required APFS volume missing (%s)\n", strerror(-rc));
			mav10_fw_free(out);
			nx_close(&nx);
			return rc;
		}

		const char *fd_dir = "/FactoryData/System/Library/Caches/com.apple.factorydata";
		uint64_t fd_oid = 0;
		rc = vol_lookup(&v_hw, fd_dir, &fd_oid);
		if (rc < 0) {
			fprintf(stderr, "[apfs] factorydata directory missing in Hardware\n");
			mav10_fw_free(out);
			nx_close(&nx);
			return rc;
		}
		struct hw_cb_ctx hc = {0};
		rc = vol_list_dir(&v_hw, fd_oid, on_hw_entry, &hc);
		if (rc < 0 || hc.bbpv_count != 1 || hc.bbcl_count != 1) {
			fprintf(stderr, "[apfs] expected 1 bbpv-* and 1 bbcl-*, got %d and %d\n",
				hc.bbpv_count, hc.bbcl_count);
			mav10_fw_free(out);
			nx_close(&nx);
			return -ENOENT;
		}

		char fd_path[512];
		uint8_t *raw = NULL, *unwrapped = NULL, *hdr_wrapped = NULL;
		size_t raw_len = 0, ulen = 0, wlen = 0;

		snprintf(fd_path, sizeof(fd_path), "%s/%s", fd_dir, hc.bbpv_name);
		rc = vol_read_path(&v_hw, fd_path, &raw, &raw_len);
		if (rc < 0) {
			mav10_fw_free(out);
			nx_close(&nx);
			return rc;
		}
		rc = unwrap_im4p_payload(raw, raw_len, "bbpv", &unwrapped, &ulen);
		free(raw);
		if (rc < 0) {
			fprintf(stderr, "[apfs] failed to unwrap IMG4/IM4P bbpv\n");
			mav10_fw_free(out);
			nx_close(&nx);
			return rc;
		}
		hdr_wrapped = wrap_mav10_hdr(0x50524F56U, 0x01190000U, unwrapped, ulen, &wlen);
		free(unwrapped);
		if (!hdr_wrapped || fw_add_image(out, 0x50524F56U, "bbpv.mbn", hdr_wrapped, wlen) < 0) {
			free(hdr_wrapped);
			mav10_fw_free(out);
			nx_close(&nx);
			return -ENOMEM;
		}

		raw = NULL;
		raw_len = 0;
		snprintf(fd_path, sizeof(fd_path), "%s/%s", fd_dir, hc.bbcl_name);
		rc = vol_read_path(&v_hw, fd_path, &raw, &raw_len);
		if (rc < 0) {
			mav10_fw_free(out);
			nx_close(&nx);
			return rc;
		}
		hdr_wrapped = wrap_mav10_hdr(0x43414C00U, 0x00500000U, raw, raw_len, &wlen);
		free(raw);
		if (!hdr_wrapped || fw_add_image(out, 0x43414C00U, "bbcl.mbn", hdr_wrapped, wlen) < 0) {
			free(hdr_wrapped);
			mav10_fw_free(out);
			nx_close(&nx);
			return -ENOMEM;
		}
	}

	nx_close(&nx);
	printf("[apfs] loaded %zu baseband images + bbticket (%zu B) read-only\n",
	       out->n_images, out->bbticket_len);
	return 0;
}

static int read_file_alloc(const char *path, uint8_t **out, size_t *len_out)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0 || st.st_size < 0 || (uint64_t)st.st_size > 64ULL * 1024ULL * 1024ULL) {
		close(fd);
		return -EINVAL;
	}
	size_t sz = (size_t)st.st_size;
	uint8_t *buf = malloc(sz ? sz : 1);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	if (pread_full(fd, buf, sz, 0) < 0) {
		free(buf);
		close(fd);
		return -EIO;
	}
	close(fd);
	*out = buf;
	*len_out = sz;
	return 0;
}

int mav10_load_from_dir(const char *dir_path, struct mav10_fw_set *out)
{
	char p[512];
	int rc;

	memset(out, 0, sizeof(*out));
	snprintf(p, sizeof(p), "%s/bbticket.der", dir_path);
	rc = read_file_alloc(p, &out->bbticket, &out->bbticket_len);
	if (rc < 0) {
		fprintf(stderr, "[fw] missing %s\n", p);
		return rc;
	}
	for (size_t i = 0; i < sizeof(mav10_image_table) / sizeof(mav10_image_table[0]); i++) {
		uint8_t *data = NULL;
		size_t len = 0;
		snprintf(p, sizeof(p), "%s/%s", dir_path, mav10_image_table[i].name);
		if (read_file_alloc(p, &data, &len) == 0) {
			if (fw_add_image(out, mav10_image_table[i].id, mav10_image_table[i].name, data, len) < 0) {
				free(data);
				mav10_fw_free(out);
				return -ENOMEM;
			}
		}
	}
	printf("[fw] loaded %zu baseband images + bbticket (%zu B) from %s\n",
	       out->n_images, out->bbticket_len, dir_path);
	return 0;
}

const struct mav10_image *mav10_find_image(const struct mav10_fw_set *fw, uint32_t id)
{
	for (size_t i = 0; i < fw->n_images; i++) {
		if (fw->images[i].id == id)
			return &fw->images[i];
	}
	return NULL;
}

void mav10_fw_free(struct mav10_fw_set *fw)
{
	for (size_t i = 0; i < fw->n_images; i++)
		free(fw->images[i].data);
	free(fw->images);
	free(fw->bbticket);
	memset(fw, 0, sizeof(*fw));
}

int mav10_selftest_apfs(void)
{
	/* Synthetic IMG4(IA5 'IMG4', IM4P(IA5 'IM4P', IA5 'bbpv', IA5 '1.0', OCTET 0xDEADBEEF)) */
	static const uint8_t img4_sample[] = {
		0x30, 0x1f,
		0x16, 0x04, 'I', 'M', 'G', '4',
		0x30, 0x17,
		0x16, 0x04, 'I', 'M', '4', 'P',
		0x16, 0x04, 'b', 'b', 'p', 'v',
		0x16, 0x03, '1', '.', '0',
		0x04, 0x04, 0xDE, 0xAD, 0xBE, 0xEF
	};
	uint8_t *payload = NULL;
	size_t plen = 0;
	int rc = unwrap_im4p_payload(img4_sample, sizeof(img4_sample), "bbpv", &payload, &plen);
	if (rc != 0 || plen != 4 || memcmp(payload, "\xDE\xAD\xBE\xEF", 4) != 0) {
		free(payload);
		return -1;
	}
	size_t wlen = 0;
	uint8_t *wrapped = wrap_mav10_hdr(0x50524F56U, 0x01190000U, payload, plen, &wlen);
	free(payload);
	if (!wrapped || wlen != 44 || rd32(wrapped) != 0x50524F56U ||
	    rd32(wrapped + 12) != 0x01190000U || rd32(wrapped + 16) != 4U ||
	    memcmp(wrapped + 40, "\xDE\xAD\xBE\xEF", 4) != 0) {
		free(wrapped);
		return -1;
	}
	free(wrapped);
	return 0;
}
