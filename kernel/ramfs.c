/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * ramfs: files and directories in memory. A file's bytes are one
 * contiguous buffer that doubles as it grows, so an executable written here
 * can be handed to the loader without copying.
 */
#include <mergedos/ramfs.h>

static u64 next_ino = 1;
static int reserve(struct rnode *n, u64 size);

struct rnode *ramfs_new_root(void)
{
	struct rnode *r = mos_zalloc(sizeof(*r));

	if (r) {
		r->name = "";
		r->dir = true;
		r->ino = next_ino++;
	}
	return r;
}

/*
 * Buffers of a page or more are page-aligned runs of frames (no header), so
 * a shared mapping can map them as they are; smaller ones come from kzalloc.
 */
#ifdef MERGEDOS_HOSTED
static void *data_alloc(u64 cap)
{
	void *p = cap >= 4096 ? aligned_alloc(4096, (size_t)cap) : NULL;

	if (p)
		memset(p, 0, (size_t)cap);
	return p ? p : mos_zalloc((size_t)cap);
}
static void data_free(u8 *p, u64 cap)
{
	(void)cap;
	free(p);
}
#else
#include <mergedos/mm.h>
static u64 data_frames;

u64 ramfs_data_frames(void)
{
	return data_frames;
}

static void *data_alloc(u64 cap)
{
	u64 phys;

	if (cap < 4096)
		return mos_zalloc((size_t)cap);
	phys = cap == 4096 ? pmm_alloc() : pmm_alloc_contig(cap >> 12);
	if (!phys)
		return NULL;
	data_frames += cap >> 12;
	return phys_to_virt(phys);
}
static void data_free(u8 *p, u64 cap)
{
	if (!p)
		return;
	if (cap < 4096)
		mos_free(p);
	else {
		pmm_free_contig((u64)p - DMAP_BASE, cap >> 12);
		data_frames -= cap >> 12;
	}
}
#endif

static void free_node(struct rnode *n)
{
	if (n->namelen)
		mos_free(n->name);
	data_free(n->data, n->cap);
	mos_free(n);
}

void ramfs_destroy(struct rnode *root)
{
	struct rnode *c = root->child;

	while (c) {
		struct rnode *nx = c->next;

		ramfs_destroy(c);
		c = nx;
	}
	free_node(root);
}

static struct rnode *find_child(const struct rnode *dir, const char *name, size_t len)
{
	for (struct rnode *c = dir->child; c; c = c->next)
		if (c->namelen == len && !memcmp(c->name, name, len))
			return c;
	return NULL;
}

/*
 * Walk `path`. With `leaf` set, stop before the last component and return
 * it in *leaf / *leaf_len (the parent directory is the result).
 */
static int walk(struct rnode *root, const char *path, struct rnode **out, const char **leaf,
		size_t *leaf_len)
{
	struct rnode *n = root;
	const char *p = path;

	if (leaf)
		*leaf = NULL;
	for (;;) {
		const char *s;
		size_t len;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		s = p;
		while (*p && *p != '/')
			p++;
		len = (size_t)(p - s);
		if (leaf) {
			const char *q = p;

			while (*q == '/')
				q++;
			if (!*q) {                      /* last component */
				if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.'))
					return -MERR_INVAL;
				if (len >= RAMFS_NAME_MAX)
					return -MERR_RANGE;
				*leaf = s;
				*leaf_len = len;
				break;
			}
		}
		if (!n->dir)
			return -MERR_NOTDIR;
		if (len == 1 && s[0] == '.')
			continue;
		if (len == 2 && s[0] == '.' && s[1] == '.') {
			if (n->parent)
				n = n->parent;
			continue;
		}
		n = find_child(n, s, len);
		if (!n)
			return -MERR_NOENT;
	}
	if (leaf && !*leaf)
		return -MERR_INVAL;                     /* the root itself */
	if (leaf && !n->dir)
		return -MERR_NOTDIR;
	*out = n;
	return 0;
}

int ramfs_lookup(struct rnode *root, const char *path, struct rnode **out)
{
	return walk(root, path, out, NULL, NULL);
}

int ramfs_create(struct rnode *root, const char *path, bool dir, bool excl, struct rnode **out)
{
	struct rnode *parent, *n;
	const char *leaf;
	size_t len;
	int rc = walk(root, path, &parent, &leaf, &len);

	if (rc)
		return rc;
	n = find_child(parent, leaf, len);
	if (n) {
		if (excl || dir)
			return -MERR_EXIST;
		if (n->dir)
			return -MERR_ISDIR;
		*out = n;
		return 0;
	}
	n = mos_zalloc(sizeof(*n));
	if (!n)
		return -MERR_NOMEM;
	n->name = mos_zalloc(len + 1);
	if (!n->name) {
		mos_free(n);
		return -MERR_NOMEM;
	}
	memcpy(n->name, leaf, len);
	n->namelen = (u16)len;
	parent->gen++;
	n->dir = dir;
	n->mode = dir ? 0755 : 0644;
	n->ino = next_ino++;
	n->parent = parent;
	n->next = parent->child;
	parent->child = n;
	*out = n;
	return 0;
}

static void detach(struct rnode *n)
{
	struct rnode **pp = &n->parent->child;

	while (*pp != n)
		pp = &(*pp)->next;
	*pp = n->next;
	n->next = NULL;
	n->parent->gen++;
}

int ramfs_unlink(struct rnode *root, const char *path, bool dir)
{
	struct rnode *n;
	int rc = ramfs_lookup(root, path, &n);

	if (rc)
		return rc;
	if (n == root)
		return -MERR_PERM;
	if (n->dir != dir)
		return dir ? -MERR_NOTDIR : -MERR_ISDIR;
	if (dir && n->child)
		return -MERR_NOTEMPTY;
	detach(n);
	n->parent = NULL;
	if (n->opens)
		n->unlinked = true;
	else
		free_node(n);
	return 0;
}

int ramfs_rename(struct rnode *root, const char *from, const char *to)
{
	struct rnode *n, *parent, *old, *a;
	char *nm;
	const char *leaf;
	size_t len;
	int rc = ramfs_lookup(root, from, &n);

	if (rc)
		return rc;
	if (n == root)
		return -MERR_PERM;
	rc = walk(root, to, &parent, &leaf, &len);
	if (rc)
		return rc;
	for (a = parent; a; a = a->parent)
		if (a == n)
			return -MERR_INVAL;             /* into its own subtree */
	old = find_child(parent, leaf, len);
	if (old == n)
		return 0;
	if (old) {
		if (old->dir != n->dir)
			return old->dir ? -MERR_ISDIR : -MERR_NOTDIR;
		if (old->dir && old->child)
			return -MERR_NOTEMPTY;
		detach(old);
		old->parent = NULL;
		if (old->opens)
			old->unlinked = true;
		else
			free_node(old);
	}
	nm = mos_zalloc(len + 1);
	if (!nm)
		return -MERR_NOMEM;
	detach(n);
	memcpy(nm, leaf, len);
	if (n->namelen)
		mos_free(n->name);
	n->name = nm;
	n->namelen = (u16)len;
	parent->gen++;
	n->parent = parent;
	n->next = parent->child;
	parent->child = n;
	return 0;
}

int ramfs_unshare(struct rnode *n)
{
	const u8 *ro = n->ro;
	u64 size = n->size;
	int rc;

	if (!ro)
		return 0;
	n->ro = NULL;
	n->size = 0;
	rc = reserve(n, size ? size : 1);
	if (rc) {
		n->ro = ro;
		n->size = size;
		return rc;
	}
	memcpy(n->data, ro, (size_t)size);
	n->size = size;
	return 0;
}

long ramfs_read(const struct rnode *n, u64 pos, void *buf, u64 len)
{
	if (n->dir)
		return -MERR_ISDIR;
	if (pos >= n->size)
		return 0;
	if (len > n->size - pos)
		len = n->size - pos;
	memcpy(buf, ramfs_bytes(n) + pos, (size_t)len);
	return (long)len;
}

static int reserve(struct rnode *n, u64 size)
{
	u64 cap = n->cap ? n->cap : 256;
	u8 *d;

	if (size <= n->cap)
		return 0;
	if (size > RAMFS_FILE_MAX)
		return -MERR_RANGE;
	while (cap < size)
		cap *= 2;
	d = data_alloc(cap);
	if (!d)
		return -MERR_NOMEM;
	if (n->size)
		memcpy(d, n->data, (size_t)n->size);
	data_free(n->data, n->cap);
	n->data = d;
	n->cap = cap;
	return 0;
}

long ramfs_write(struct rnode *n, u64 pos, const void *buf, u64 len)
{
	int rc;

	if (n->dir)
		return -MERR_ISDIR;
	if (pos + len < pos)
		return -MERR_RANGE;
	rc = ramfs_unshare(n);
	if (rc)
		return rc;
	rc = reserve(n, pos + len);
	if (rc)
		return rc;
	if (pos > n->size)
		memset(n->data + n->size, 0, (size_t)(pos - n->size));
	memcpy(n->data + pos, buf, (size_t)len);
	if (pos + len > n->size)
		n->size = pos + len;
	return (long)len;
}

int ramfs_truncate(struct rnode *n, u64 size)
{
	int rc;

	if (n->dir)
		return -MERR_ISDIR;
	if (size == 0)
		n->ro = NULL;
	if (size > n->size) {
		rc = ramfs_unshare(n);
		if (rc)
			return rc;
		rc = reserve(n, size);
		if (rc)
			return rc;
		memset(n->data + n->size, 0, (size_t)(size - n->size));
	}
	n->size = size;
	return 0;
}

int ramfs_pin(struct rnode *n, u64 size)
{
	if (n->dir)
		return -MERR_ISDIR;
	if (ramfs_unshare(n))
		return -MERR_NOMEM;
	if (n->cap >= 4096 && size <= n->cap)
		return 0;
	return reserve(n, size < 4096 ? 4096 : size);
}

struct rnode *ramfs_entry(const struct rnode *dir, u64 index)
{
	struct rnode *c = dir->dir ? dir->child : NULL;

	while (c && index--)
		c = c->next;
	return c;
}

void ramfs_open(struct rnode *n)
{
	n->opens++;
}

void ramfs_close(struct rnode *n)
{
	if (--n->opens == 0 && n->unlinked)
		free_node(n);
}
