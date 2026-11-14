/* SPDX-License-Identifier: BSD-2-Clause */
#include <mergedos/kernel.h>
#include <mergedos/initrd.h>
#include <mergedos/boot.h>
#include <mergedos/mm.h>

extern const u8 initrd_start[], initrd_end[];

/* Boot modules that are ustar archives (sysroot, NT runtime + DLLs), merged under /. */
static struct {
	const u8 *data;
	size_t len;
} mods[BOOT_MODS_MAX];
static unsigned nmods;

static size_t initrd_size(void)
{
	return (size_t)(initrd_end - initrd_start);
}

static const char *strip(const char *path)
{
	while (path[0] == '.' && path[1] == '/')
		path += 2;
	while (*path == '/')
		path++;
	return path;
}


/*
 * Lookup index. A path hash (64-bit FNV-1a) per regular file and per
 * directory, built once from every archive (ramdisk first, then the boot
 * modules, first match wins), so open/stat/readlink do not walk the tars.
 */
struct fent {
	u64 hash;                       /* 0 = empty slot */
	const u8 *data;
	u64 size;
};
static struct fent *ftab;
static u64 *dtab;
static size_t tmask;

static u64 hash_n(const char *p, size_t n)
{
	u64 h = 1469598103934665603ULL;

	while (n--)
		h = (h ^ (u8)*p++) * 1099511628211ULL;
	return h | 1;
}

static void dir_add(u64 h)
{
	size_t i = (size_t)h & tmask;

	while (dtab[i] && dtab[i] != h)
		i = (i + 1) & tmask;
	dtab[i] = h;
}

static void file_add(u64 h, const u8 *data, u64 size)
{
	size_t i = (size_t)h & tmask;

	while (ftab[i].hash && ftab[i].hash != h)
		i = (i + 1) & tmask;
	if (ftab[i].hash)
		return;                         /* an earlier archive wins */
	ftab[i].hash = h;
	ftab[i].data = data;
	ftab[i].size = size;
}

static void index_archive(const u8 *d, size_t n)
{
	struct tar_entry e;
	size_t off = 0;

	while (tar_next(d, n, &off, &e) > 0) {
		size_t len = strlen(e.name);

		while (len && e.name[len - 1] == '/')
			len--;
		if (!len)
			continue;
		if (e.type == '0' || e.type == '7')
			file_add(hash_n(e.name, len), e.data, e.size);
		else if (e.type == '5')
			dir_add(hash_n(e.name, len));
		for (size_t i = 1; i < len; i++)
			if (e.name[i] == '/')
				dir_add(hash_n(e.name, i));
	}
}

static void index_build(void)
{
	struct tar_entry e;
	size_t total = 0, off = 0, cap = 64;

	while (tar_next(initrd_start, initrd_size(), &off, &e) > 0)
		total++;
	for (unsigned i = 0; i < nmods; i++)
		for (off = 0; tar_next(mods[i].data, mods[i].len, &off, &e) > 0;)
			total++;
	while (cap < total * 2)
		cap *= 2;
	ftab = kzalloc(cap * sizeof(*ftab));
	dtab = kzalloc(cap * sizeof(*dtab));
	if (!ftab || !dtab) {
		kfree(ftab);
		kfree(dtab);
		ftab = NULL;
		dtab = NULL;
		return;
	}
	tmask = cap - 1;
	index_archive(initrd_start, initrd_size());
	for (unsigned i = 0; i < nmods; i++)
		index_archive(mods[i].data, mods[i].len);
}

void initrd_init(void)
{
	struct tar_entry e;
	size_t off = 0, files = 0;

	if (!tar_probe(initrd_start, initrd_size()))
		panic("initrd is not a ustar archive");
	while (tar_next(initrd_start, initrd_size(), &off, &e) > 0)
		if (e.type == '0')
			files++;
	kprintf("[initrd] %u files, %u KiB (ustar, mapped in place)\n", (unsigned)files,
		(unsigned)(initrd_size() / 1024));

	const struct boot_info *bi = boot_info_get();

	for (unsigned i = 0; i < bi->nmods; i++) {
		const u8 *d = phys_to_virt(bi->mods[i].start);
		size_t n = bi->mods[i].end - bi->mods[i].start;

		if (!tar_probe(d, n)) {
			kprintf("[initrd] boot module %u is not a ustar archive: ignored\n", i);
			continue;
		}
		mods[nmods].data = d;
		mods[nmods].len = n;
		for (off = 0, files = 0; tar_next(d, n, &off, &e) > 0;)
			files += e.type == '0';
		kprintf("[initrd] boot module %u: %u files, %u KiB, merged under /\n", i,
			(unsigned)files, (unsigned)(n / 1024));
		nmods++;
	}
	index_build();
}

int initrd_find(const char *path, const u8 **data, size_t *size)
{
	struct tar_entry e;
	int rc;

	path = strip(path);
	if (ftab) {
		u64 h = hash_n(path, strlen(path));

		for (size_t i = (size_t)h & tmask; ftab[i].hash; i = (i + 1) & tmask)
			if (ftab[i].hash == h) {
				*data = ftab[i].data;
				*size = (size_t)ftab[i].size;
				return 0;
			}
		return -MERR_NOENT;
	}
	rc = tar_find(initrd_start, initrd_size(), path, &e);
	for (unsigned i = 0; rc && i < nmods; i++)
		rc = tar_find(mods[i].data, mods[i].len, strip(path), &e);
	if (rc)
		return rc;
	*data = e.data;
	*size = (size_t)e.size;
	return 0;
}

/* Cursors below initrd_size() walk the ramdisk; module m's cursor is (m+1) * MOD_STRIDE + offset. */
#define MOD_STRIDE (1ull << 40)
int initrd_next(size_t *cursor, struct tar_entry *e)
{
	int rc;

	if (*cursor < initrd_size()) {
		rc = tar_next(initrd_start, initrd_size(), cursor, e);
		if (rc > 0)
			return rc;
		*cursor = MOD_STRIDE;
	}
	for (;;) {
		size_t m = *cursor / MOD_STRIDE - 1, off = *cursor % MOD_STRIDE;

		if (m >= nmods)
			return 0;
		rc = tar_next(mods[m].data, mods[m].len, &off, e);
		*cursor = (m + 1) * MOD_STRIDE + off;
		if (rc > 0)
			return rc;
		*cursor = (m + 2) * MOD_STRIDE;
	}
}

int initrd_match(const u8 *head, size_t hlen, u64 minsize, size_t *cursor, const u8 **data, u64 *size)
{
	if (!ftab)
		return -MERR_NOENT;
	for (size_t i = *cursor; i <= tmask; i++)
		if (ftab[i].hash && ftab[i].size >= minsize && !memcmp(ftab[i].data, head, hlen)) {
			*cursor = i + 1;
			*data = ftab[i].data;
			*size = ftab[i].size;
			return 0;
		}
	*cursor = tmask + 1;
	return -MERR_NOENT;
}

bool initrd_is_dir(const char *path)
{
	struct tar_entry e;
	size_t off = 0, n;

	path = strip(path);
	n = strlen(path);
	while (n && path[n - 1] == '/')
		n--;
	if (n == 0)
		return true;                    /* the root */
	if (dtab) {
		u64 h = hash_n(path, n);

		for (size_t i = (size_t)h & tmask; dtab[i]; i = (i + 1) & tmask)
			if (dtab[i] == h)
				return true;
		return false;
	}
	while (initrd_next(&off, &e) > 0)
		if (!strncmp(e.name, path, n) && (e.name[n] == '/' || e.name[n] == '\0') &&
		    (e.type == '5' || e.name[n] == '/'))
			return true;
	return false;
}
