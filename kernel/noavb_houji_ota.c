// SPDX-License-Identifier: GPL-2.0
/*
 * noavb_houji_ota - kernel-side OTA protection/mapping for Xiaomi 14 (houji)
 *
 * Three protections:
 *   1. early xbmeta_a/xbmeta_b -> vbmeta_a/vbmeta_b partition mapping
 *   2. boot_a/boot_b OTA write mapping:
 *        logical 0..88MiB  -> physical 0x800000..0x6000000 (trailing boot)
 *        logical 88..96MiB -> temporary 8MiB vmalloc buffer
 *      after writes, parse the boot image header, check payload end, write
 *      PABT metadata, and warn/fail-closed if the temporary 8MiB cannot be
 *      safely dropped.
 *   3. bootloader protection: OTA writes to abl on the target slot are
 *      restored from the other (active) slot before slot switch.
 *
 * The hook runs in process context by redirecting the probed function's PC to
 * our implementation; no sleeping happens inside the kprobe pre_handler.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/bio.h>
#include <linux/uio.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/fcntl.h>
#include <linux/dcache.h>
#include <linux/kprobes.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/atomic.h>
#include <linux/ptrace.h>
#include <linux/version.h>

#define BOOT_FRONT_SIZE       (8ULL * 1024 * 1024)
#define BOOT_TRAILING_SIZE    (88ULL * 1024 * 1024)
#define BOOT_TEMP_SIZE        (8ULL * 1024 * 1024)
#define BOOT_META_OFFSET      0x007FF000ULL
#define BOOT_PAYLOAD_OFFSET   0x00800000ULL
#define BOOT_PART_SIZE        (96ULL * 1024 * 1024)
#define BOOT_BASELINE_OFFSET  0x00600000ULL /* 6 MiB, inside the 8 MiB front slot */
#define BOOT_BASELINE_SIZE    (BOOT_META_OFFSET - BOOT_BASELINE_OFFSET)
#define BOOT_FOOTER_STORE_OFF 128U
#define BASELINE_MAGIC        0x314C4248U /* 'HBL1' */
#define BASELINE_VERSION      3U
#define MAX_BL_IMAGE_SIZE     (4U * 1024U * 1024U)
#define MAX_BASELINE_IMAGES   3

#define NOAVB_TRAILING_BOOT_MAGIC   0x54424150U /* on-disk 'PABT' ABI */
#define NOAVB_TRAILING_BOOT_VERSION 1U
#define NOAVB_TB_FLAG_AVB_STRIPPED  0x00000001U

#define HOUJI_IO_CHUNK (64U * 1024U)
#define HOUJI_SECTOR   512U
#define HOUJI_BLOCK    4096U

struct noavb_trailing_boot_meta {
	u32 magic;
	u16 version;
	u16 header_size;
	u64 payload_offset;
	u64 payload_size;
	u32 header_version;
	u32 flags;
	u32 payload_crc32;
	u64 orig_image_size;
	u64 orig_vbmeta_offset;
	u64 orig_partition_size;
	u32 meta_crc32;
} __packed;

struct boot_state {
	struct block_device *bdev;
	void *temp;
	bool dirty;
	bool unsafe;
	bool temp_removable;
	bool has_footer;
	bool meta_loaded;
	u8 avb_footer[64];
	u32 payload_end;
};

struct bl_group {
	const char *name;
	const char *path[2];
	struct block_device *bdev[2];
	bool dirty[2];
	bool optional;
	u32 default_size;
	u64 write_end[2];
};

struct baseline_header {
	u32 magic;
	u32 version;
	u32 sizes[MAX_BASELINE_IMAGES];
	u32 crcs[MAX_BASELINE_IMAGES];
	u32 total_size;
	u8 reserved[20];
} __packed;

struct baseline_state {
	bool valid;
	struct baseline_header hdr;
	u64 offsets[MAX_BASELINE_IMAGES];
};

static struct boot_state g_boot[2];
static struct bl_group g_bl[] = {
	{
		.name = "abl",
		.path = { "/dev/block/by-name/abl_a", "/dev/block/by-name/abl_b" },
		.optional = false,
		.default_size = 307200,
	},
};

static struct baseline_state g_baseline[2];

static DEFINE_MUTEX(g_lock);
static DEFINE_MUTEX(g_gpt_lock);
static struct gendisk *g_lun4_disk;

#define LUN4_VREG_BOOT 1U
#define LUN4_VREG_BL   2U
#define LUN4_MAX_VREGS (2 + MAX_BASELINE_IMAGES * 2)

struct lun4_virt_region {
	struct gendisk *disk;
	u64 start;
	u64 len;
	u8 kind;
	u8 idx;
	u8 slot;
	bool valid;
};

static struct lun4_virt_region g_lun4_vregs[LUN4_MAX_VREGS];
static int open_ota_bdevs(void);
static atomic_t g_dirty_count = ATOMIC_INIT(0);
static atomic_t g_unsafe_count = ATOMIC_INIT(0);
static atomic_t g_open_writes = ATOMIC_INIT(0);

static struct delayed_work g_finalize_work;
static struct delayed_work g_bdev_work;
#ifdef NOAVB_ENABLE_SIM_OTA
static struct work_struct g_sim_work;
static bool g_simulate_ota;
static bool g_sim_done;
module_param_named(simulate_ota, g_simulate_ota, bool, 0444);
MODULE_PARM_DESC(simulate_ota, "run internal A->B OTA simulation after bdevs ready");
#endif
static bool g_bdevs_ready;
static atomic_t g_bdev_tries = ATOMIC_INIT(0);
static bool g_boot_owned[2];
static bool g_bl_owned[MAX_BASELINE_IMAGES][2];
static dev_t g_boot_dev[2];
static dev_t g_bl_dev[MAX_BASELINE_IMAGES][2];


static const char *bdev_name(struct block_device *bdev)
{
	if (!bdev)
		return NULL;
	if (bdev->bd_meta_info && bdev->bd_meta_info->volname[0])
		return (const char *)bdev->bd_meta_info->volname;
	if (bdev->bd_disk)
		return bdev->bd_disk->disk_name;
	return NULL;
}

static int slot_from_name(const char *name, const char *base)
{
	char want[32];

	if (!name || !base)
		return -1;
	snprintf(want, sizeof(want), "%s_a", base);
	if (!strcmp(name, want))
		return 0;
	snprintf(want, sizeof(want), "%s_b", base);
	if (!strcmp(name, want))
		return 1;
	return -1;
}

static bool is_boot_name(const char *name)
{
	return !strcmp(name, "boot_a") || !strcmp(name, "boot_b");
}

static bool is_protected_write_name(const char *name)
{
	if (!name)
		return false;
	if (is_boot_name(name))
		return true;
	if (!strcmp(name, "misc"))
		return true;
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		if (slot_from_name(name, g_bl[i].name) >= 0)
			return true;
	}
	return false;
}

static bool is_protected_read_name(const char *name)
{
	if (!name)
		return false;
	if (is_boot_name(name))
		return true;
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		if (slot_from_name(name, g_bl[i].name) >= 0)
			return true;
	}
	return false;
}

static struct bl_group *bl_group_from_name(const char *name, int *slot)
{
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		int s = slot_from_name(name, g_bl[i].name);
		if (s >= 0) {
			if (slot)
				*slot = s;
			return &g_bl[i];
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* Raw block I/O via bio: safe from our hook (does not call blkdev_*_iter)   */
/* ------------------------------------------------------------------------- */

#define HOUJI_BIO_PAGES 16U

static int phys_io_aligned(struct block_device *bdev, loff_t off,
			   void *buf, size_t len, bool write)
{
	u8 *p = buf;

	if (!bdev)
		return -ENODEV;
	if ((off & (HOUJI_SECTOR - 1)) || (len & (HOUJI_SECTOR - 1)))
		return -EINVAL;

	while (len) {
		size_t batch = min_t(size_t, len, HOUJI_BIO_PAGES * PAGE_SIZE);
		unsigned int nr_pages = DIV_ROUND_UP(batch, PAGE_SIZE);
		struct page *pages[HOUJI_BIO_PAGES] = { 0 };
		struct bio *bio;
		size_t done = 0;
		int ret;

		bio = bio_alloc(bdev, nr_pages,
				write ? (REQ_OP_WRITE | REQ_SYNC) : REQ_OP_READ,
				GFP_KERNEL);
		if (!bio)
			return -ENOMEM;
		for (unsigned int i = 0; i < nr_pages; i++) {
			size_t chunk = min_t(size_t, batch - done, PAGE_SIZE);
			void *pg;

			pages[i] = alloc_page(GFP_KERNEL);
			if (!pages[i]) {
				ret = -ENOMEM;
				goto out;
			}
			pg = page_address(pages[i]);
			if (write)
				memcpy(pg, p + done, chunk);
			if (bio_add_page(bio, pages[i], chunk, 0) != chunk) {
				ret = -EIO;
				goto out;
			}
			done += chunk;
		}
		bio->bi_iter.bi_sector = off >> SECTOR_SHIFT;
		ret = submit_bio_wait(bio);
		if (!ret && !write) {
			size_t pos = 0;
			for (unsigned int i = 0; i < nr_pages; i++) {
				size_t chunk = min_t(size_t, batch - pos, PAGE_SIZE);
				memcpy(p + pos, page_address(pages[i]), chunk);
				pos += chunk;
			}
		}
out:
		bio_put(bio);
		for (unsigned int i = 0; i < nr_pages; i++) {
			if (pages[i])
				__free_page(pages[i]);
		}
		if (ret)
			return ret == -ENOMEM ? -ENOMEM : -EIO;
		off += batch;
		p += batch;
		len -= batch;
	}
	return 0;
}

static int phys_read(struct block_device *bdev, loff_t off, void *buf, size_t len)
{
	loff_t start;
	loff_t end;
	size_t total;
	size_t dev_size;
	u8 *tmp;
	int ret;

	if (!bdev)
		return -ENODEV;
	dev_size = bdev_nr_bytes(bdev);
	if (off < 0 || (u64)off > dev_size || (u64)len > dev_size - (u64)off)
		return -EINVAL;
	if (((off | len) & (HOUJI_BLOCK - 1)) == 0)
		return phys_io_aligned(bdev, off, buf, len, false);

	start = off & ~((loff_t)HOUJI_BLOCK - 1);
	end = (off + len + HOUJI_BLOCK - 1) & ~((loff_t)HOUJI_BLOCK - 1);
	total = end - start;
	tmp = kvmalloc(total, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	ret = phys_io_aligned(bdev, start, tmp, total, false);
	if (!ret)
		memcpy(buf, tmp + (off - start), len);
	kvfree(tmp);
	return ret;
}

static int flush_bdev(struct block_device *bdev)
{
	int ret;

	if (!bdev)
		return -ENODEV;
	ret = blkdev_issue_flush(bdev);
	if (ret)
		pr_warn("noavb_houji_ota: blkdev_issue_flush failed: %d\n", ret);
	return ret;
}

static int phys_write(struct block_device *bdev, loff_t off, const void *buf, size_t len)
{
	loff_t start;
	loff_t end;
	size_t total;
	size_t dev_size;
	u8 *tmp;
	int ret;

	if (!bdev)
		return -ENODEV;
	dev_size = bdev_nr_bytes(bdev);
	if (off < 0 || (u64)off > dev_size || (u64)len > dev_size - (u64)off)
		return -EINVAL;
	if (((off | len) & (HOUJI_BLOCK - 1)) == 0)
		return phys_io_aligned(bdev, off, (void *)buf, len, true);

	start = off & ~((loff_t)HOUJI_BLOCK - 1);
	end = (off + len + HOUJI_BLOCK - 1) & ~((loff_t)HOUJI_BLOCK - 1);
	total = end - start;
	tmp = kvmalloc(total, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	ret = phys_io_aligned(bdev, start, tmp, total, false);
	if (!ret) {
		memcpy(tmp + (off - start), buf, len);
		ret = phys_io_aligned(bdev, start, tmp, total, true);
	}
	kvfree(tmp);
	return ret;
}

static int copy_bdev_range(struct block_device *src, loff_t src_off,
			   struct block_device *dst, loff_t dst_off, loff_t len)
{
	u8 *buf;
	u8 *chk;
	loff_t done = 0;
	int ret = 0;

	if (!src || !dst)
		return -ENODEV;
	buf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	chk = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!buf || !chk) {
		kfree(buf);
		kfree(chk);
		return -ENOMEM;
	}
	while (done < len) {
		size_t n = min_t(loff_t, len - done, HOUJI_IO_CHUNK);
		ret = phys_read(src, src_off + done, buf, n);
		if (ret)
			break;
		ret = phys_write(dst, dst_off + done, buf, n);
		if (ret)
			break;
		ret = phys_read(dst, dst_off + done, chk, n);
		if (!ret && memcmp(chk, buf, n) != 0)
			ret = -EIO;
		if (ret)
			break;
		done += n;
	}
	kfree(buf);
	kfree(chk);
	return ret;
}

/* ------------------------------------------------------------------------- */
/* Boot image parsing / PABT metadata                                         */
/* ------------------------------------------------------------------------- */

static int parse_boot_header_at(struct block_device *bdev, loff_t off,
				u32 *out_version, u64 *out_end)
{
	u8 *hdr;
	u32 kernel_size, ramdisk_size, header_size, header_version, sig_size = 0;
	u64 end;

	hdr = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!hdr)
		return -ENOMEM;
	if (phys_read(bdev, off, hdr, PAGE_SIZE) != 0) {
		kfree(hdr);
		return -EIO;
	}
	if (memcmp(hdr, "ANDROID!", 8) != 0) {
		kfree(hdr);
		return -EINVAL;
	}
	memcpy(&kernel_size, hdr + 8, 4);
	memcpy(&ramdisk_size, hdr + 12, 4);
	memcpy(&header_size, hdr + 20, 4);
	memcpy(&header_version, hdr + 40, 4);
	if (header_version >= 4 && header_size >= 1584)
		memcpy(&sig_size, hdr + 1580, 4);

	if (header_version < 3 || header_size < 1580 || header_size > PAGE_SIZE) {
		kfree(hdr);
		return -EINVAL;
	}
	end = ALIGN((u64)header_size, PAGE_SIZE);
	end += ALIGN((u64)kernel_size, PAGE_SIZE);
	end += ALIGN((u64)ramdisk_size, PAGE_SIZE);
	if (header_version >= 4)
		end += ALIGN((u64)sig_size, PAGE_SIZE);
	kfree(hdr);

	*out_version = header_version;
	*out_end = end;
	return 0;
}

static int parse_boot_payload_end(struct block_device *bdev, u32 *out_version,
				  u64 *out_end)
{
	return parse_boot_header_at(bdev, BOOT_FRONT_SIZE, out_version, out_end);
}

static u32 standard_crc32_update(u32 crc, const void *buf, size_t len)
{
	return crc32_le(crc, (const unsigned char *)buf, len);
}

static int compute_payload_crc(struct block_device *bdev, u64 payload_end, u32 *out_crc)
{
	u8 *buf;
	u64 done = 0;
	u32 crc = ~0U;

	buf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (done < payload_end) {
		size_t n = min_t(u64, payload_end - done, HOUJI_IO_CHUNK);
		if (phys_read(bdev, BOOT_PAYLOAD_OFFSET + done, buf, n) != 0) {
			kfree(buf);
			return -EIO;
		}
		crc = standard_crc32_update(crc, buf, n);
		done += n;
	}
	kfree(buf);
	*out_crc = ~crc;
	return 0;
}

static u64 read_be64_local(const u8 *p)
{
	u64 v = 0;
	for (int i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static int write_pabt_meta(int slot, u32 header_version, u64 payload_end,
			   u32 payload_crc, const u8 *footer, bool has_footer,
			   u64 vbmeta_offset)
{
	struct noavb_trailing_boot_meta meta;
	u8 *block;
	u32 meta_crc;
	int ret;

	memset(&meta, 0, sizeof(meta));
	meta.magic = NOAVB_TRAILING_BOOT_MAGIC;
	meta.version = NOAVB_TRAILING_BOOT_VERSION;
	meta.header_size = sizeof(meta);
	meta.payload_offset = BOOT_PAYLOAD_OFFSET;
	meta.payload_size = payload_end;
	meta.header_version = header_version;
	meta.flags = has_footer ? (0x2U | 0x4U | 0x8U) : NOAVB_TB_FLAG_AVB_STRIPPED;
	meta.payload_crc32 = payload_crc;
	meta.orig_image_size = has_footer ? read_be64_local(footer + 12) : BOOT_PART_SIZE;
	meta.orig_vbmeta_offset = vbmeta_offset;
	meta.orig_partition_size = BOOT_PART_SIZE;
	meta_crc = ~crc32_le(~0U, (const unsigned char *)&meta,
			     offsetof(struct noavb_trailing_boot_meta, meta_crc32));
	meta.meta_crc32 = meta_crc;

	block = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!block)
		return -ENOMEM;
	memcpy(block, &meta, sizeof(meta));
	if (has_footer && footer)
		memcpy(block + BOOT_FOOTER_STORE_OFF, footer, 64);
	ret = phys_write(g_boot[slot].bdev, BOOT_META_OFFSET, block, PAGE_SIZE);
	if (!ret)
		ret = flush_bdev(g_boot[slot].bdev);
	if (!ret) {
		u8 *chk = kmalloc(PAGE_SIZE, GFP_KERNEL);
		if (!chk) {
			kfree(block);
			return -ENOMEM;
		}
		ret = phys_read(g_boot[slot].bdev, BOOT_META_OFFSET, chk, PAGE_SIZE);
		if (!ret && memcmp(chk, block, sizeof(meta)) != 0)
			ret = -EIO;
		if (!ret && has_footer && footer &&
		    memcmp(chk + BOOT_FOOTER_STORE_OFF, footer, 64) != 0)
			ret = -EIO;
		kfree(chk);
	}
	kfree(block);
	return ret;
}

static bool check_temp_overflow(int slot, u64 payload_end)
{
	u8 *temp = g_boot[slot].temp;
	size_t i;
	size_t nonzero = 0;
	size_t nonzero_outside_footer = 0;
	bool footer_magic;

	if (payload_end > BOOT_TRAILING_SIZE) {
		pr_err("noavb_houji_ota: boot_%c payload_end=%llu > trailing %llu; overflow not safely removable\n",
		       slot ? 'b' : 'a', payload_end, BOOT_TRAILING_SIZE);
		return false;
	}
	if (!temp) {
		/* Nothing was written to the overflow window; it is all zero padding. */
		return true;
	}
	for (i = 0; i < BOOT_TEMP_SIZE; i++) {
		if (temp[i]) {
			nonzero++;
			if (i < BOOT_TEMP_SIZE - 64)
				nonzero_outside_footer++;
		}
	}
	footer_magic = (memcmp(temp + BOOT_TEMP_SIZE - 64, "AVBf", 4) == 0);
	if (nonzero_outside_footer) {
		pr_err("noavb_houji_ota: boot_%c temp overflow has %zu non-zero bytes outside AVB footer; cannot safely remove\n",
		       slot ? 'b' : 'a', nonzero_outside_footer);
		return false;
	}
	if (nonzero && !footer_magic) {
		pr_err("noavb_houji_ota: boot_%c temp overflow has non-zero tail without AVBf footer; cannot safely remove\n",
		       slot ? 'b' : 'a');
		return false;
	}
	if (nonzero)
		pr_info("noavb_houji_ota: boot_%c temp overflow is zero padding + AVBf footer (%zu bytes), safe to remove\n",
			slot ? 'b' : 'a', nonzero);
	else
		pr_info("noavb_houji_ota: boot_%c temp 8MiB overflow is all zero, safe to remove\n",
			slot ? 'b' : 'a');
	return true;
}

/* ------------------------------------------------------------------------- */
/* Finalization: boot trailing, bootloader restore                            */
/* ------------------------------------------------------------------------- */

static void clear_dirty_count(bool was_dirty)
{
	if (was_dirty)
		atomic_dec(&g_dirty_count);
}

static void mark_unsafe(int slot)
{
	if (!g_boot[slot].unsafe) {
		g_boot[slot].unsafe = true;
		atomic_inc(&g_unsafe_count);
	}
}

static void clear_unsafe(int slot)
{
	if (g_boot[slot].unsafe) {
		g_boot[slot].unsafe = false;
		atomic_dec(&g_unsafe_count);
	}
}

static void baseline_compute_offsets(struct baseline_state *bs)
{
	u64 off = ALIGN((u64)sizeof(struct baseline_header), HOUJI_BLOCK);

	for (int i = 0; i < MAX_BASELINE_IMAGES; i++) {
		bs->offsets[i] = off;
		if (bs->hdr.sizes[i])
			off = ALIGN(off + bs->hdr.sizes[i], HOUJI_BLOCK);
	}
	bs->hdr.total_size = off;
}

static int measure_bl_target_size(struct bl_group *g, int slot, u32 *out_size)
{
	u64 limit;
	u64 pos;
	u8 *buf;
	int ret = 0;

	if (!g || !g->bdev[slot] || !out_size)
		return -EINVAL;
	*out_size = 0;
	limit = g->write_end[slot];
	{
		size_t gi = (size_t)(g - g_bl);

		if (gi < ARRAY_SIZE(g_bl) && g_baseline[slot].valid &&
		    g_baseline[slot].hdr.sizes[gi] > limit)
			limit = g_baseline[slot].hdr.sizes[gi];
	}
	limit = min_t(u64, limit, bdev_nr_bytes(g->bdev[slot]));
	if (!limit) {
		*out_size = min_t(u64, g->default_size, MAX_BL_IMAGE_SIZE);
		return 0;
	}
	buf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	pos = limit;
	while (pos > 0) {
		size_t chunk = min_t(u64, pos, HOUJI_IO_CHUNK);
		u64 start = pos - chunk;
		size_t i;

		ret = phys_read(g->bdev[slot], start, buf, chunk);
		if (ret)
			break;
		for (i = chunk; i > 0; i--) {
			if (buf[i - 1]) {
				u64 last = start + i;
				if (last > MAX_BL_IMAGE_SIZE) {
					ret = -E2BIG;
					goto out;
				}
				*out_size = (u32)last;
				ret = 0;
				goto out;
			}
		}
		pos = start;
	}
	if (!ret) {
		*out_size = min_t(u64, g->default_size, MAX_BL_IMAGE_SIZE);
	}
out:
	kfree(buf);
	return ret;
}

/* Save only dirty BL partitions into the existing baseline archive.
 * Non-dirty baseline images are preserved; dirty target images are saved
 * before restore_bl_locked() replaces them with the other slot. */
static int baseline_save_dirty_locked(int slot)
{
	struct baseline_state old = g_baseline[slot];
	struct baseline_state bs;
	u8 *images = NULL;
	u8 *hblk = NULL;
	u8 *buf = NULL;
	u32 front_hv = 0;
	u64 front_end = 0;
	bool any = false;
	int ret = 0;

	if (!g_boot[slot].bdev)
		return -ENODEV;
	ret = parse_boot_header_at(g_boot[slot].bdev, 0, &front_hv, &front_end);
	if (ret || front_end > BOOT_BASELINE_OFFSET) {
		int other = 1 - slot;

		pr_warn("noavb_houji_ota: boot_%c front payload_end=%llu overlaps baseline area at 0x%llx; copying stage2 front\n",
			slot ? 'b' : 'a', front_end, BOOT_BASELINE_OFFSET);
		if (!g_boot[other].bdev)
			return -ENODEV;
		{
			u32 other_hv = 0;
			u64 other_end = 0;
			ret = parse_boot_header_at(g_boot[other].bdev, 0, &other_hv, &other_end);
			if (ret || other_end > BOOT_BASELINE_OFFSET) {
				pr_err("noavb_houji_ota: source boot_%c front invalid (%llu > %llu)\n",
				       other ? 'b' : 'a', other_end, BOOT_BASELINE_OFFSET);
				return -EINVAL;
			}
		}
		ret = copy_bdev_range(g_boot[other].bdev, 0, g_boot[slot].bdev, 0,
				      BOOT_BASELINE_OFFSET);
		if (ret)
			return ret;
		ret = parse_boot_header_at(g_boot[slot].bdev, 0, &front_hv, &front_end);
		if (ret || front_end > BOOT_BASELINE_OFFSET) {
			pr_err("noavb_houji_ota: boot_%c front still invalid after copy (%llu > %llu)\n",
			       slot ? 'b' : 'a', front_end, BOOT_BASELINE_OFFSET);
			return -ENOSPC;
		}
	}

	memset(&bs, 0, sizeof(bs));
	if (old.valid) {
		bs.hdr = old.hdr;
	} else {
		bs.hdr.magic = BASELINE_MAGIC;
		bs.hdr.version = BASELINE_VERSION;
	}
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		if (g_bl[i].dirty[slot]) {
			u32 sz = 0;
			ret = measure_bl_target_size(&g_bl[i], slot, &sz);
			if (ret) {
				pr_err("noavb_houji_ota: %s_%c baseline size invalid: %d\n",
				       g_bl[i].name, slot ? 'b' : 'a', ret);
				return ret;
			}
			bs.hdr.sizes[i] = sz;
			any = true;
		} else if (!old.valid) {
			bs.hdr.sizes[i] = 0;
			bs.hdr.crcs[i] = 0;
		}
	}
	for (size_t i = ARRAY_SIZE(g_bl); i < MAX_BASELINE_IMAGES; i++) {
		bs.hdr.sizes[i] = 0;
		bs.hdr.crcs[i] = 0;
	}
	if (!any) {
		return 0;
	}
	baseline_compute_offsets(&bs);
	if (bs.hdr.total_size > BOOT_BASELINE_SIZE) {
		pr_err("noavb_houji_ota: baseline archive %u exceeds %llu\n",
		       bs.hdr.total_size, BOOT_BASELINE_SIZE);
		return -ENOSPC;
	}

	images = vmalloc(BOOT_BASELINE_SIZE);
	buf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!images || !buf) {
		ret = -ENOMEM;
		goto out;
	}
	memset(images, 0, BOOT_BASELINE_SIZE);

	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		u32 sz = bs.hdr.sizes[i];
		u64 done = 0;
		u32 crc = ~0U;

		if (!sz)
			continue;
		if (g_bl[i].dirty[slot]) {
			if (!g_bl[i].bdev[slot]) {
				ret = -ENODEV;
				goto out;
			}
			while (done < sz) {
				size_t n = min_t(u64, sz - done, HOUJI_IO_CHUNK);
				ret = phys_read(g_bl[i].bdev[slot], done, buf, n);
				if (ret)
					goto out;
				memcpy(images + bs.offsets[i] + done, buf, n);
				crc = standard_crc32_update(crc, buf, n);
				done += n;
			}
			bs.hdr.crcs[i] = ~crc;
			pr_info("noavb_houji_ota: saved %s_%c stock baseline (%u bytes crc=%08x)\n",
				g_bl[i].name, slot ? 'b' : 'a', sz, bs.hdr.crcs[i]);
		} else if (old.valid && old.hdr.sizes[i] > 0) {
			ret = phys_read(g_boot[slot].bdev,
					BOOT_BASELINE_OFFSET + old.offsets[i],
					images + bs.offsets[i],
					old.hdr.sizes[i]);
			if (ret)
				goto out;
		}
	}

	hblk = kzalloc(HOUJI_BLOCK, GFP_KERNEL);
	if (!hblk) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(hblk, &bs.hdr, sizeof(bs.hdr));
	/* Write image data first, then commit the 4 KiB header block last. */
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		if (!bs.hdr.sizes[i])
			continue;
		ret = phys_write(g_boot[slot].bdev,
				 BOOT_BASELINE_OFFSET + bs.offsets[i],
				 images + bs.offsets[i],
				 bs.hdr.sizes[i]);
		if (ret)
			goto out;
	}
	if (!ret)
		ret = flush_bdev(g_boot[slot].bdev);
	if (!ret)
		ret = phys_write(g_boot[slot].bdev, BOOT_BASELINE_OFFSET, hblk, HOUJI_BLOCK);
	if (!ret)
		ret = flush_bdev(g_boot[slot].bdev);
	if (!ret) {
		bs.valid = true;
		g_baseline[slot] = bs;
		for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
			if (g_bl[i].dirty[slot])
				g_bl[i].write_end[slot] = 0;
		}
		pr_info("noavb_houji_ota: boot_%c baseline archive updated (total=%u)\n",
			slot ? 'b' : 'a', bs.hdr.total_size);
	}
out:
	kfree(hblk);
	kfree(buf);
	if (images)
		vfree(images);
	return ret;
}

static void baseline_load(int slot)
{
	struct baseline_state bs;
	u8 *blk;
	u8 *buf;
	u32 front_hv = 0;
	u64 front_end = 0;

	memset(&bs, 0, sizeof(bs));
	if (!g_boot[slot].bdev)
		return;
	if (parse_boot_header_at(g_boot[slot].bdev, 0, &front_hv, &front_end) ||
	    front_end > BOOT_BASELINE_OFFSET)
		return;
	blk = kzalloc(HOUJI_BLOCK, GFP_KERNEL);
	if (!blk)
		return;
	if (phys_read(g_boot[slot].bdev, BOOT_BASELINE_OFFSET, blk, HOUJI_BLOCK) != 0) {
		kfree(blk);
		return;
	}
	memcpy(&bs.hdr, blk, sizeof(bs.hdr));
	kfree(blk);
	if (bs.hdr.magic != BASELINE_MAGIC || bs.hdr.version != BASELINE_VERSION)
		return;
	for (int i = 0; i < MAX_BASELINE_IMAGES; i++) {
		if (bs.hdr.sizes[i] > MAX_BL_IMAGE_SIZE)
			return;
	}
	baseline_compute_offsets(&bs);
	if (bs.hdr.total_size > BOOT_BASELINE_SIZE)
		return;
	buf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!buf)
		return;
	for (int i = 0; i < MAX_BASELINE_IMAGES; i++) {
		u32 sz = bs.hdr.sizes[i];
		u64 done = 0;
		u32 crc = ~0U;

		if (!sz)
			continue;
		if (bs.offsets[i] + sz > BOOT_BASELINE_SIZE) {
			kfree(buf);
			pr_warn("noavb_houji_ota: baseline slot %d image %d out of range\n", slot, i);
			return;
		}
		while (done < sz) {
			size_t n = min_t(u64, sz - done, HOUJI_IO_CHUNK);
			if (phys_read(g_boot[slot].bdev,
				      BOOT_BASELINE_OFFSET + bs.offsets[i] + done,
				      buf, n) != 0) {
				kfree(buf);
				return;
			}
			crc = standard_crc32_update(crc, buf, n);
			done += n;
		}
		if ((~crc) != bs.hdr.crcs[i]) {
			kfree(buf);
			pr_warn("noavb_houji_ota: baseline slot %d image %d crc mismatch (%08x/%08x)\n",
				slot, i, ~crc, bs.hdr.crcs[i]);
			return;
		}
	}
	kfree(buf);
	bs.valid = true;
	g_baseline[slot] = bs;
	pr_info("noavb_houji_ota: boot_%c baseline loaded (abl=%u)\n",
		slot ? 'b' : 'a', bs.hdr.sizes[0]);
}

static void load_meta_footer(int slot, struct block_device *bdev)
{
	struct noavb_trailing_boot_meta *m;
	u8 *blk;
	u32 crc;

	if (!bdev)
		return;
	blk = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!blk)
		return;
	if (phys_read(bdev, BOOT_META_OFFSET, blk, PAGE_SIZE) != 0) {
		pr_warn("noavb_houji_ota: load_meta_footer slot %d read failed\n", slot);
		kfree(blk);
		return;
	}
	g_boot[slot].meta_loaded = true;
	m = (struct noavb_trailing_boot_meta *)blk;
	if (m->magic == NOAVB_TRAILING_BOOT_MAGIC &&
	    m->version == NOAVB_TRAILING_BOOT_VERSION &&
	    m->header_size <= PAGE_SIZE) {
		crc = ~crc32_le(~0U, blk,
				offsetof(struct noavb_trailing_boot_meta, meta_crc32));
		if (crc == m->meta_crc32 &&
		    memcmp(blk + BOOT_FOOTER_STORE_OFF, "AVBf", 4) == 0) {
			memcpy(g_boot[slot].avb_footer,
			       blk + BOOT_FOOTER_STORE_OFF, 64);
			g_boot[slot].has_footer = true;
			pr_info("noavb_houji_ota: boot_%c saved AVB footer loaded\n",
				slot ? 'b' : 'a');
		} else {
			pr_warn("noavb_houji_ota: load_meta_footer slot %d bad meta magic=%x ver=%x crc=%x/%x\n",
				slot, m->magic, m->version, crc, m->meta_crc32);
		}
	}
	kfree(blk);
}

static int finalize_boot_locked(int slot)
{
	int other = 1 - slot;
	u32 header_version = 0;
	u64 raw_payload_end = 0;
	u64 payload_end = 0;
	u32 payload_crc = 0;
	const u8 *footer = NULL;
	bool has_footer = false;
	int ret;

	if (!g_boot[slot].bdev || !g_boot[other].bdev)
		return -ENODEV;

	/* Preserve/install the stage-2 front from the other (active) slot.
	 * Copy only 0..6MiB; do not overwrite target PABT/baseline at 6..8MiB. */
	{
		u32 other_hv = 0;
		u64 other_end = 0;
		ret = parse_boot_header_at(g_boot[other].bdev, 0, &other_hv, &other_end);
		if (ret || other_end > BOOT_BASELINE_OFFSET) {
			pr_err("noavb_houji_ota: source boot_%c front invalid (%llu > %llu)\n",
			       other ? 'b' : 'a', other_end, BOOT_BASELINE_OFFSET);
			return -EINVAL;
		}
	}
	ret = copy_bdev_range(g_boot[other].bdev, 0, g_boot[slot].bdev, 0,
			      BOOT_BASELINE_OFFSET);
	if (ret) {
		pr_err("noavb_houji_ota: copy front %c -> %c failed: %d\n",
		       other ? 'b' : 'a', slot ? 'b' : 'a', ret);
		return ret;
	}

	/* Save the newly-written stock abl into the target front padding
	 * before restore_bl_locked() puts the old ABL back. */
	ret = baseline_save_dirty_locked(slot);
	if (ret) {
		pr_err("noavb_houji_ota: boot_%c baseline save failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	ret = parse_boot_payload_end(g_boot[slot].bdev, &header_version, &payload_end);
	if (ret) {
		pr_err("noavb_houji_ota: boot_%c header parse failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}
	raw_payload_end = payload_end;

	if (g_boot[slot].temp &&
	    memcmp((u8 *)g_boot[slot].temp + BOOT_TEMP_SIZE - 64, "AVBf", 4) == 0) {
		footer = (const u8 *)g_boot[slot].temp + BOOT_TEMP_SIZE - 64;
		has_footer = true;
		memcpy(g_boot[slot].avb_footer, footer, 64);
	} else {
		has_footer = false;
		memset(g_boot[slot].avb_footer, 0, 64);
	}

	if (has_footer) {
		u64 orig_sz = read_be64_local(footer + 12);
		u64 vbm_off = read_be64_local(footer + 20);
		u64 vbm_size = read_be64_local(footer + 28);
		u8 vbm_magic[4];

		if (orig_sz < raw_payload_end ||
		    vbm_off >= BOOT_TRAILING_SIZE || vbm_size < 256 ||
		    vbm_size > BOOT_TRAILING_SIZE - vbm_off) {
			pr_err("noavb_houji_ota: boot_%c AVBf bounds invalid (orig=%llu raw=%llu off=%llu sz=%llu)\n",
			       slot ? 'b' : 'a', orig_sz, raw_payload_end, vbm_off, vbm_size);
			mark_unsafe(slot);
			return -EINVAL;
		}
		if (phys_read(g_boot[slot].bdev, BOOT_PAYLOAD_OFFSET + vbm_off,
			      vbm_magic, sizeof(vbm_magic)) != 0 ||
		    memcmp(vbm_magic, "AVB0", 4) != 0) {
			pr_err("noavb_houji_ota: boot_%c AVB0 magic missing at vbmeta_offset=0x%llx\n",
			       slot ? 'b' : 'a', vbm_off);
			mark_unsafe(slot);
			return -EINVAL;
		}
		if (payload_end < vbm_off + vbm_size)
			payload_end = vbm_off + vbm_size;
	}

	if (payload_end > BOOT_TRAILING_SIZE) {
		mark_unsafe(slot);
		check_temp_overflow(slot, payload_end);
		return -E2BIG;
	}

	if (!check_temp_overflow(slot, payload_end)) {
		mark_unsafe(slot);
		return -EINVAL;
	}

	ret = compute_payload_crc(g_boot[slot].bdev, payload_end, &payload_crc);
	if (ret) {
		pr_err("noavb_houji_ota: boot_%c payload CRC failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	/* Flush front and trailing payload before committing PABT metadata. */
	ret = flush_bdev(g_boot[slot].bdev);
	if (ret) {
		pr_err("noavb_houji_ota: boot_%c pre-PABT flush failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	ret = write_pabt_meta(slot, header_version, payload_end, payload_crc,
			      footer, has_footer, has_footer ? read_be64_local(footer + 20) : 0);
	if (ret) {
		pr_err("noavb_houji_ota: boot_%c PABT meta write failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	g_boot[slot].payload_end = payload_end;
	g_boot[slot].has_footer = has_footer;
	g_boot[slot].temp_removable = true;
	if (g_boot[slot].temp) {
		vfree(g_boot[slot].temp);
		g_boot[slot].temp = NULL;
		pr_info("noavb_houji_ota: boot_%c temp 8MiB overflow removed after safe check\n",
			slot ? 'b' : 'a');
	}
	clear_unsafe(slot);
	pr_info("noavb_houji_ota: boot_%c finalized: payload_end=%llu hv=%u crc=%08x footer=%s\n",
		slot ? 'b' : 'a', payload_end, header_version, payload_crc,
		has_footer ? "saved" : "none");
	return 0;
}

static int restore_bl_locked(int group_idx, int slot)
{
	struct bl_group *g = &g_bl[group_idx];
	int other = 1 - slot;
	loff_t len;
	int ret;

	if (!g->bdev[slot] || !g->bdev[other])
		return 0;
	len = min_t(loff_t, bdev_nr_bytes(g->bdev[slot]),
		    bdev_nr_bytes(g->bdev[other]));
	if (len <= 0)
		return 0;
	ret = copy_bdev_range(g->bdev[other], 0, g->bdev[slot], 0, len);
	if (!ret)
		ret = flush_bdev(g->bdev[slot]);
	if (ret) {
		pr_err("noavb_houji_ota: restore %s_%c from %s_%c failed: %d\n",
		       g->name, slot ? 'b' : 'a', g->name, other ? 'b' : 'a', ret);
		return ret;
	}
	pr_info("noavb_houji_ota: restored %s_%c from %s_%c (%lld bytes)\n",
		g->name, slot ? 'b' : 'a', g->name, other ? 'b' : 'a', len);
	return 0;
}

static int finalize_all_pending(void)
{
	int ret = 0;

	mutex_lock(&g_lock);
	for (int slot = 0; slot < 2; slot++) {
		bool boot_dirty = g_boot[slot].dirty;
		bool bl_dirty = false;
		int r;

		for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
			if (g_bl[i].dirty[slot]) {
				bl_dirty = true;
				break;
			}
		}
		if (!boot_dirty && !bl_dirty)
			continue;

		if (boot_dirty) {
			r = finalize_boot_locked(slot);
			if (r) {
				mark_unsafe(slot);
				ret = r;
				continue;
			}
			g_boot[slot].dirty = false;
			clear_dirty_count(true);
		} else if (bl_dirty) {
			r = baseline_save_dirty_locked(slot);
			if (r) {
				mark_unsafe(slot);
				ret = r;
				continue;
			}
		}
		for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
			if (!g_bl[i].dirty[slot])
				continue;
			r = restore_bl_locked(i, slot);
			if (r) {
				ret = r;
			} else {
				g_bl[i].dirty[slot] = false;
				clear_dirty_count(true);
			}
		}
	}
	mutex_unlock(&g_lock);
	return ret;
}

static void finalize_work_fn(struct work_struct *work)
{
	int ret;

	(void)work;
	if (atomic_read (&g_open_writes) > 0) {
		mod_delayed_work (system_wq, &g_finalize_work, msecs_to_jiffies (5000));
		return;
	}
	ret = finalize_all_pending();
	if (ret)
		pr_warn("noavb_houji_ota: deferred finalize failed: %d\n", ret);
}

/* ------------------------------------------------------------------------- */
/* Boot read/write hooks                                                      */
/* ------------------------------------------------------------------------- */

static int boot_write_chunk(int slot, struct block_device *bdev,
			    loff_t cur, const u8 *kbuf, size_t chunk)
{
	struct boot_state *bs = &g_boot[slot];
	bool first_write;
	int ret = 0;

	mutex_lock(&g_lock);
	if (!bs->meta_loaded)
		load_meta_footer(slot, bdev);
	{
		bool init_temp = false;

		if (!bs->temp) {
			bs->temp = vmalloc(BOOT_TEMP_SIZE);
			if (!bs->temp) {
				mutex_unlock(&g_lock);
				return -ENOMEM;
			}
			memset(bs->temp, 0, BOOT_TEMP_SIZE);
			init_temp = true;
		} else if (!bs->dirty) {
			memset(bs->temp, 0, BOOT_TEMP_SIZE);
			init_temp = true;
		}
		if (init_temp && bs->has_footer)
			memcpy((u8 *)bs->temp + BOOT_TEMP_SIZE - 64,
			       bs->avb_footer, 64);
	}
	first_write = !bs->dirty;
	if (cur < BOOT_TRAILING_SIZE) {
		size_t first = min_t(size_t, chunk, BOOT_TRAILING_SIZE - cur);
		ret = phys_write(bdev, BOOT_FRONT_SIZE + cur, kbuf, first);
		if (!ret && first < chunk) {
			if (!bs->temp)
				ret = -ENOMEM;
			else
				memcpy((u8 *)bs->temp + (cur + first - BOOT_TRAILING_SIZE),
				       kbuf + first, chunk - first);
		}
	} else {
		if (!bs->temp)
			ret = -ENOMEM;
		else
			memcpy((u8 *)bs->temp + (cur - BOOT_TRAILING_SIZE),
			       kbuf, chunk);
	}
	if (!ret && first_write) {
		bs->temp_removable = false;
		bs->dirty = true;
		atomic_inc(&g_dirty_count);
	}
	mutex_unlock(&g_lock);
	return ret;
}

static ssize_t boot_write(int slot, struct block_device *caller_bdev,
			  struct kiocb *iocb, struct iov_iter *from)
{
	struct block_device *bdev = caller_bdev;
	loff_t pos = iocb->ki_pos;
	loff_t size;
	size_t len = iov_iter_count(from);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;

	if (!bdev)
		return -ENODEV;
	size = bdev_nr_bytes(bdev);
	if (pos >= size)
		return -ENOSPC;
	if (len > (size_t)(size - pos))
		len = size - pos;
	if (!len)
		return 0;
	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (total < len) {
		size_t chunk = min_t(size_t, len - total, HOUJI_IO_CHUNK);
		size_t copied = copy_from_iter(kbuf, chunk, from);

		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		ret = boot_write_chunk(slot, bdev, pos + total, kbuf, copied);
		if (ret) {
			iov_iter_revert(from, copied);
			break;
		}
		total += copied;
	}
	if (total) {
		iocb->ki_pos += total;
		mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(60000));
	}
	kfree(kbuf);
	return total ? total : ret;
}

static void fill_boot_overflow(struct boot_state *bs, loff_t cur,
			       u8 *dst, size_t len)
{
	if (bs->temp && !bs->temp_removable) {
		memcpy(dst, (u8 *)bs->temp + (cur - BOOT_TRAILING_SIZE), len);
		return;
	}
	memset(dst, 0, len);
	if (bs->has_footer) {
		loff_t fstart = BOOT_PART_SIZE - 64;
		loff_t fend = BOOT_PART_SIZE;
		loff_t s = max_t(loff_t, cur, fstart);
		loff_t e = min_t(loff_t, cur + len, fend);
		if (s < e)
			memcpy(dst + (s - cur), bs->avb_footer + (s - fstart), e - s);
	}
}

static int boot_read_chunk(int slot, struct block_device *bdev,
			   loff_t cur, u8 *kbuf, size_t chunk)
{
	struct boot_state *bs = &g_boot[slot];
	int ret = 0;

	mutex_lock(&g_lock);
	if (!bs->meta_loaded)
		load_meta_footer(slot, bdev);
	if (cur < BOOT_TRAILING_SIZE) {
		size_t first = min_t(size_t, chunk, BOOT_TRAILING_SIZE - cur);
		ret = phys_read(bdev, BOOT_FRONT_SIZE + cur, kbuf, first);
		if (!ret && first < chunk)
			fill_boot_overflow(bs, cur + first, kbuf + first,
					   chunk - first);
	} else {
		fill_boot_overflow(bs, cur, kbuf, chunk);
	}
	mutex_unlock(&g_lock);
	return ret;
}

static ssize_t boot_read(int slot, struct block_device *caller_bdev,
			 struct kiocb *iocb, struct iov_iter *to)
{
	struct block_device *bdev = caller_bdev;
	loff_t pos = iocb->ki_pos;
	loff_t size;
	size_t len = iov_iter_count(to);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;

	if (!bdev)
		return -ENODEV;
	size = bdev_nr_bytes(bdev);
	if (pos >= size)
		return 0;
	if (len > (size_t)(size - pos))
		len = size - pos;
	if (!len)
		return 0;
	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (total < len) {
		size_t chunk = min_t(size_t, len - total, HOUJI_IO_CHUNK);
		size_t copied;

		ret = boot_read_chunk(slot, bdev, pos + total, kbuf, chunk);
		if (ret)
			break;
		copied = copy_to_iter(kbuf, chunk, to);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		total += copied;
		if (copied < chunk)
			break;
	}
	if (total)
		iocb->ki_pos += total;
	kfree(kbuf);
	return total ? total : ret;
}

static ssize_t bdev_raw_write(struct block_device *bdev, struct kiocb *iocb,
			      struct iov_iter *from)
{
	loff_t pos = iocb->ki_pos;
	loff_t size;
	size_t len = iov_iter_count(from);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;

	if (!bdev)
		return -ENODEV;
	size = bdev_nr_bytes(bdev);
	if (pos >= size)
		return -ENOSPC;
	if (len > (size_t)(size - pos))
		len = size - pos;
	if (!len)
		return 0;
	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	while (total < len) {
		size_t chunk = min_t(size_t, len - total, HOUJI_IO_CHUNK);
		size_t copied = copy_from_iter(kbuf, chunk, from);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		ret = phys_write(bdev, pos + total, kbuf, copied);
		if (ret) {
			iov_iter_revert(from, copied);
			break;
		}
		total += copied;
	}
	kfree(kbuf);
	if (total)
		iocb->ki_pos += total;
	return total ? total : ret;
}

static ssize_t bdev_raw_read(struct block_device *bdev, struct kiocb *iocb,
			     struct iov_iter *to)
{
	loff_t pos = iocb->ki_pos;
	loff_t size;
	size_t len = iov_iter_count(to);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;

	if (!bdev)
		return -ENODEV;
	size = bdev_nr_bytes(bdev);
	if (pos >= size)
		return 0;
	if (len > (size_t)(size - pos))
		len = size - pos;
	if (!len)
		return 0;
	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	while (total < len) {
		size_t chunk = min_t(size_t, len - total, HOUJI_IO_CHUNK);
		size_t copied;

		ret = phys_read(bdev, pos + total, kbuf, chunk);
		if (ret)
			break;
		copied = copy_to_iter(kbuf, chunk, to);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		total += copied;
		if (copied < chunk)
			break;
	}
	kfree(kbuf);
	if (total)
		iocb->ki_pos += total;
	return total ? total : ret;
}

static int bl_write_chunk(struct bl_group *g, int slot,
			  struct block_device *bdev,
			  loff_t cur, const u8 *kbuf, size_t chunk)
{
	int ret;
	loff_t end;

	if (!bdev)
		return -ENODEV;
	ret = phys_write(bdev, cur, kbuf, chunk);
	if (!ret) {
		mutex_lock(&g_lock);
		if (!g->dirty[slot]) {
			g->dirty[slot] = true;
			g->write_end[slot] = 0;
			atomic_inc(&g_dirty_count);
		}
		end = cur + chunk;
		if (end > g->write_end[slot])
			g->write_end[slot] = end;
		mutex_unlock(&g_lock);
	}
	return ret;
}

static int bl_read_chunk(struct bl_group *g, int slot,
			 struct block_device *bdev,
			 loff_t cur, u8 *kbuf, size_t chunk)
{
	int gi = (int)(g - g_bl);
	int ret = 0;
	bool use_baseline;

	if (!bdev)
		return -ENODEV;
	mutex_lock(&g_lock);
	use_baseline = !g->dirty[slot] && g_baseline[slot].valid &&
		       gi >= 0 && gi < MAX_BASELINE_IMAGES &&
		       g_baseline[slot].hdr.sizes[gi] > 0 &&
		       g_boot[slot].bdev != NULL;
	if (!use_baseline) {
		mutex_unlock(&g_lock);
		return phys_read(bdev, cur, kbuf, chunk);
	}
	{
		u64 img_size = g_baseline[slot].hdr.sizes[gi];

		if ((u64)cur < img_size) {
			size_t n = min_t(u64, chunk, img_size - (u64)cur);
			ret = phys_read(g_boot[slot].bdev,
					BOOT_BASELINE_OFFSET +
					g_baseline[slot].offsets[gi] + cur,
					kbuf, n);
			if (!ret && n < chunk)
				memset(kbuf + n, 0, chunk - n);
		} else {
			memset(kbuf, 0, chunk);
		}
	}
	mutex_unlock(&g_lock);
	return ret;
}

static ssize_t bl_write(struct bl_group *g, int slot,
			struct block_device *caller_bdev,
			struct kiocb *iocb, struct iov_iter *from)
{
	struct block_device *bdev = caller_bdev;
	loff_t start_pos = iocb->ki_pos;
	ssize_t ret;
	loff_t end;

	if (!bdev)
		return -ENODEV;
	ret = bdev_raw_write(bdev, iocb, from);
	if (ret > 0) {
		mutex_lock(&g_lock);
		if (!g->dirty[slot]) {
			g->dirty[slot] = true;
			g->write_end[slot] = 0;
			atomic_inc(&g_dirty_count);
		}
		end = start_pos + ret;
		if (end > g->write_end[slot])
			g->write_end[slot] = end;
		mutex_unlock(&g_lock);
		mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(60000));
	}
	return ret;
}

static ssize_t bl_read(struct bl_group *g, int slot,
		      struct block_device *caller_bdev,
		      struct kiocb *iocb, struct iov_iter *to)
{
	struct block_device *bdev = caller_bdev;
	int gi = (int)(g - g_bl);
	loff_t pos = iocb->ki_pos;
	loff_t size;
	size_t len = iov_iter_count(to);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;
	bool use_baseline;

	if (!bdev)
		return -ENODEV;
	size = bdev_nr_bytes(bdev);
	if (pos >= size)
		return 0;
	if (len > (size_t)(size - pos))
		len = size - pos;
	if (!len)
		return 0;

	mutex_lock(&g_lock);
	use_baseline = !g->dirty[slot] && g_baseline[slot].valid &&
		       gi >= 0 && gi < MAX_BASELINE_IMAGES &&
		       g_baseline[slot].hdr.sizes[gi] > 0;
	if (!use_baseline) {
		mutex_unlock(&g_lock);
		return bdev_raw_read(bdev, iocb, to);
	}
	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf) {
		mutex_unlock(&g_lock);
		return -ENOMEM;
	}
	while (total < len) {
		size_t chunk = min_t(size_t, len - total, HOUJI_IO_CHUNK);
		loff_t cur = pos + total;
		u64 img_size = g_baseline[slot].hdr.sizes[gi];
		size_t copied;

		if ((u64)cur < img_size) {
			size_t n = min_t(u64, chunk, img_size - (u64)cur);
			ret = phys_read(g_boot[slot].bdev,
					BOOT_BASELINE_OFFSET +
					g_baseline[slot].offsets[gi] + cur,
					kbuf, n);
			if (ret)
				break;
			if (n < chunk)
				memset(kbuf + n, 0, chunk - n);
		} else {
			memset(kbuf, 0, chunk);
		}
		copied = copy_to_iter(kbuf, chunk, to);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		total += copied;
		if (copied < chunk)
			break;
	}
	mutex_unlock(&g_lock);
	kfree(kbuf);
	if (total)
		iocb->ki_pos += total;
	return total ? total : ret;
}

static noinline ssize_t hook_blkdev_write_iter(struct kiocb *iocb,
					       struct iov_iter *from)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	const char *name = bdev_name(bdev);
	struct bl_group *g;
	int slot;

	if (!name)
		return -EIO;
	if (!strcmp(name, "misc")) {
		int ret = 0;
		if (atomic_read(&g_open_writes) == 0) {
			ret = finalize_all_pending();
			if (ret)
				return ret;
		}
		ret = bdev_raw_write(bdev, iocb, from);
		if (ret > 0)
			invalidate_bdev(bdev);
		return ret;
	}
	if (!strcmp(name, "boot_a"))
		return boot_write(0, bdev, iocb, from);
	if (!strcmp(name, "boot_b"))
		return boot_write(1, bdev, iocb, from);
	g = bl_group_from_name(name, &slot);
	if (g)
		return bl_write(g, slot, bdev, iocb, from);
	return -EIO;
}

static noinline ssize_t hook_blkdev_read_iter(struct kiocb *iocb,
					      struct iov_iter *to)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	const char *name = bdev_name(bdev);

	if (!name)
		return -EIO;
	if (!strcmp(name, "boot_a"))
		return boot_read(0, bdev, iocb, to);
	if (!strcmp(name, "boot_b"))
		return boot_read(1, bdev, iocb, to);
	{
		int slot;
		struct bl_group *g = bl_group_from_name(name, &slot);
		if (g)
			return bl_read(g, slot, bdev, iocb, to);
	}
	return -EIO;
}

/* ------------------------------------------------------------------------- */
/* Kprobe pre-handlers (atomic context: no sleeping)                          */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Raw LUN4 GPT virtualization (xbmeta_a <-> vbmeta_a for bootcontrolhal)    */
/* ------------------------------------------------------------------------- */

static u32 gpt_get_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 gpt_get_le64(const u8 *p)
{
	return (u64)gpt_get_le32(p) | ((u64)gpt_get_le32(p + 4) << 32);
}

static void gpt_put_le32(u8 *p, u32 v)
{
	p[0] = (u8)(v & 0xFFU);
	p[1] = (u8)((v >> 8) & 0xFFU);
	p[2] = (u8)((v >> 16) & 0xFFU);
	p[3] = (u8)((v >> 24) & 0xFFU);
}

static bool range_hits_lun4_vreg(struct gendisk *d, u64 pos, size_t len)
{
	u64 end = pos + len;

	for (int k = 0; k < LUN4_MAX_VREGS; k++) {
		if (!READ_ONCE(g_lun4_vregs[k].valid))
			continue;
		smp_rmb();
		if (g_lun4_vregs[k].disk != d)
			continue;
		if (pos < g_lun4_vregs[k].start + g_lun4_vregs[k].len &&
		    g_lun4_vregs[k].start < end)
			return true;
	}
	return false;
}

static bool is_lun4_virt_access(struct block_device *bdev, loff_t pos, size_t len)
{
	struct gendisk *d = READ_ONCE(g_lun4_disk);
	u64 disk_sz;
	u64 end;
	size_t clamped;

	if (!bdev || !d || bdev->bd_disk != d || bdev != d->part0)
		return false;
	disk_sz = bdev_nr_bytes(bdev);
	if (len == 0 || pos < 0 || (u64)pos >= disk_sz)
		return false;
	clamped = min_t(u64, len, disk_sz - (u64)pos);
	end = (u64)pos + clamped;
	if ((u64)pos < 0x10000ULL)
		return true;
	if (disk_sz > 0x10000ULL && end > disk_sz - 0x10000ULL)
		return true;
	if (range_hits_lun4_vreg(d, (u64)pos, clamped))
		return true;
	return false;
}

static bool patch_gpt_entries_vbmeta(u8 *ents, u32 num_ent, u32 ent_sz,
				     bool to_virtual)
{
	static const u8 u16_xbmeta_a[18] = {
		'x', 0, 'b', 0, 'm', 0, 'e', 0, 't', 0, 'a', 0, '_', 0, 'a', 0, 0, 0
	};
	static const u8 u16_xbmeta_b[18] = {
		'x', 0, 'b', 0, 'm', 0, 'e', 0, 't', 0, 'a', 0, '_', 0, 'b', 0, 0, 0
	};
	static const u8 u16_vbmeta_a[18] = {
		'v', 0, 'b', 0, 'm', 0, 'e', 0, 't', 0, 'a', 0, '_', 0, 'a', 0, 0, 0
	};
	bool changed = false;

	for (u32 i = 0; i < num_ent; i++) {
		u8 *e = ents + (size_t)i * ent_sz;

		if (to_virtual) {
			if (!memcmp(e + 56, u16_xbmeta_a, sizeof(u16_xbmeta_a)) ||
			    !memcmp(e + 56, u16_xbmeta_b, sizeof(u16_xbmeta_b))) {
				e[56] = 'v';
				changed = true;
			}
		} else {
			if (!memcmp(e + 56, u16_vbmeta_a, sizeof(u16_vbmeta_a))) {
				e[56] = 'x';
				changed = true;
			}
		}
	}
	return changed;
}

static void recalc_gpt_crcs(u8 *hdr, u32 hsz, const u8 *ents, size_t ents_len)
{
	u32 ecrc = ~crc32_le(~0U, ents, ents_len);
	u32 hcrc;

	gpt_put_le32(hdr + 88, ecrc);
	gpt_put_le32(hdr + 16, 0U);
	hcrc = ~crc32_le(~0U, hdr, hsz);
	gpt_put_le32(hdr + 16, hcrc);
}

static void copy_range_overlap(u64 dst_off, u8 *dst, size_t dst_len,
			       u64 src_off, const u8 *src, size_t src_len)
{
	u64 dst_end = dst_off + dst_len;
	u64 src_end = src_off + src_len;
	u64 s = max(dst_off, src_off);
	u64 e = min(dst_end, src_end);

	if (e > s)
		memcpy(dst + (s - dst_off), src + (s - src_off), (size_t)(e - s));
}

static bool ranges_overlap(u64 a_off, size_t a_len, u64 b_off, size_t b_len)
{
	return (a_off < b_off + b_len) && (b_off < a_off + a_len);
}

static void virtualize_gpt_table_for_read(struct block_device *bdev,
					  u64 hdr_off, u32 sec_sz,
					  u64 req_pos, size_t req_len,
					  u8 *out_buf)
{
	u64 disk_sz = bdev_nr_bytes(bdev);
	u8 *hdr;
	u8 *ents = NULL;
	u32 hsz, num_ent, ent_sz;
	u64 part_off;
	size_t ents_len;

	if (hdr_off + sec_sz > disk_sz)
		return;
	hdr = kmalloc(sec_sz, GFP_KERNEL);
	if (!hdr)
		return;
	if (phys_read(bdev, hdr_off, hdr, sec_sz) != 0)
		goto out;
	if (memcmp(hdr, "EFI PART", 8) != 0)
		goto out;

	hsz = gpt_get_le32(hdr + 12);
	part_off = gpt_get_le64(hdr + 72) * sec_sz;
	num_ent = gpt_get_le32(hdr + 80);
	ent_sz = gpt_get_le32(hdr + 84);
	if (hsz < 92 || hsz > sec_sz || ent_sz < 128 || ent_sz > 1024 ||
	    num_ent == 0 || num_ent > 256)
		goto out;
	ents_len = (size_t)num_ent * ent_sz;
	if (part_off > disk_sz || ents_len > disk_sz - part_off)
		goto out;

	if (!ranges_overlap(req_pos, req_len, hdr_off, sec_sz) &&
	    !ranges_overlap(req_pos, req_len, part_off, ents_len))
		goto out;

	ents = kvmalloc(ents_len, GFP_KERNEL);
	if (!ents)
		goto out;
	if (phys_read(bdev, part_off, ents, ents_len) != 0)
		goto out;

	if (patch_gpt_entries_vbmeta(ents, num_ent, ent_sz, true)) {
		recalc_gpt_crcs(hdr, hsz, ents, ents_len);
		copy_range_overlap(req_pos, out_buf, req_len, hdr_off, hdr, sec_sz);
		copy_range_overlap(req_pos, out_buf, req_len, part_off, ents, ents_len);
	}
out:
	kvfree(ents);
	kfree(hdr);
}

static noinline ssize_t hook_lun4_gpt_read(struct kiocb *iocb,
					   struct iov_iter *to)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	u64 disk_sz = bdev_nr_bytes(bdev);
	u32 sec_sz = bdev_logical_block_size(bdev);
	loff_t pos = iocb->ki_pos;
	size_t len = iov_iter_count(to);
	u8 *buf;
	size_t copied;
	int ret;

	if (sec_sz < 512 || sec_sz > 4096)
		sec_sz = HOUJI_BLOCK;
	if (pos < 0 || (u64)pos >= disk_sz)
		return 0;
	if (len > (size_t)(disk_sz - (u64)pos))
		len = (size_t)(disk_sz - (u64)pos);
	if (!len)
		return 0;
	if (len > 256U * 1024U)
		return bdev_raw_read(bdev, iocb, to);

	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&g_gpt_lock);
	ret = phys_read(bdev, pos, buf, len);
	if (!ret) {
		virtualize_gpt_table_for_read(bdev, sec_sz, sec_sz,
					      (u64)pos, len, buf);
		if (disk_sz >= 2ULL * sec_sz)
			virtualize_gpt_table_for_read(bdev, disk_sz - sec_sz, sec_sz,
						      (u64)pos, len, buf);
	}
	mutex_unlock(&g_gpt_lock);

	if (ret) {
		kvfree(buf);
		return ret;
	}
	copied = copy_to_iter(buf, len, to);
	kvfree(buf);
	if (!copied)
		return -EFAULT;
	iocb->ki_pos += copied;
	return copied;
}

static int apply_gpt_table_write(struct block_device *bdev,
				 u64 hdr_off, u32 sec_sz,
				 u64 w_pos, size_t w_len, const u8 *w_buf,
				 u64 *out_hdr_off, size_t *out_hdr_len,
				 u64 *out_ent_off, size_t *out_ent_len)
{
	u64 disk_sz = bdev_nr_bytes(bdev);
	u8 *hdr;
	u8 *ents = NULL;
	u32 hsz, num_ent, ent_sz;
	u64 part_off;
	size_t ents_len;
	bool hit_hdr, hit_ents;
	int ret = 0;

	*out_hdr_off = 0;
	*out_hdr_len = 0;
	*out_ent_off = 0;
	*out_ent_len = 0;

	if (hdr_off + sec_sz > disk_sz)
		return 0;
	hdr = kmalloc(sec_sz, GFP_KERNEL);
	if (!hdr)
		return -ENOMEM;
	ret = phys_read(bdev, hdr_off, hdr, sec_sz);
	if (ret)
		goto out;

	hit_hdr = ranges_overlap(w_pos, w_len, hdr_off, sec_sz);
	if (hit_hdr)
		copy_range_overlap(hdr_off, hdr, sec_sz, w_pos, w_buf, w_len);

	if (memcmp(hdr, "EFI PART", 8) != 0)
		goto out;

	hsz = gpt_get_le32(hdr + 12);
	part_off = gpt_get_le64(hdr + 72) * sec_sz;
	num_ent = gpt_get_le32(hdr + 80);
	ent_sz = gpt_get_le32(hdr + 84);
	if (hsz < 92 || hsz > sec_sz || ent_sz < 128 || ent_sz > 1024 ||
	    num_ent == 0 || num_ent > 256)
		goto out;
	ents_len = (size_t)num_ent * ent_sz;
	if (part_off > disk_sz || ents_len > disk_sz - part_off)
		goto out;

	hit_ents = ranges_overlap(w_pos, w_len, part_off, ents_len);
	if (!hit_hdr && !hit_ents)
		goto out;

	ents = kvmalloc(ents_len, GFP_KERNEL);
	if (!ents) {
		ret = -ENOMEM;
		goto out;
	}
	ret = phys_read(bdev, part_off, ents, ents_len);
	if (ret)
		goto out;

	if (hit_ents)
		copy_range_overlap(part_off, ents, ents_len, w_pos, w_buf, w_len);

	patch_gpt_entries_vbmeta(ents, num_ent, ent_sz, false);
	recalc_gpt_crcs(hdr, hsz, ents, ents_len);

	if (hit_ents) {
		ret = phys_write(bdev, part_off, ents, ents_len);
		if (ret)
			goto out;
	}
	ret = phys_write(bdev, hdr_off, hdr, sec_sz);
	if (ret)
		goto out;

	*out_hdr_off = hdr_off;
	*out_hdr_len = sec_sz;
	*out_ent_off = part_off;
	*out_ent_len = ents_len;
	pr_info("noavb_houji_ota: LUN4 GPT write @0x%llx (%zuB) hdr=0x%llx preserved xbmeta_a + CRCs\n",
		w_pos, w_len, hdr_off);
out:
	kvfree(ents);
	kfree(hdr);
	return ret;
}

static noinline ssize_t hook_lun4_gpt_write(struct kiocb *iocb,
					    struct iov_iter *from)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	u64 disk_sz = bdev_nr_bytes(bdev);
	u32 sec_sz = bdev_logical_block_size(bdev);
	loff_t pos = iocb->ki_pos;
	size_t len = iov_iter_count(from);
	u8 *wbuf;
	u64 cov_off[4] = { 0 };
	size_t cov_len[4] = { 0 };
	size_t copied;
	int ret;

	if (sec_sz < 512 || sec_sz > 4096)
		sec_sz = HOUJI_BLOCK;
	if (pos < 0 || (u64)pos >= disk_sz)
		return -ENOSPC;
	if (len > (size_t)(disk_sz - (u64)pos))
		len = (size_t)(disk_sz - (u64)pos);
	if (!len)
		return 0;
	if (len > 256U * 1024U)
		return -EFBIG;

	wbuf = kvmalloc(len, GFP_KERNEL);
	if (!wbuf)
		return -ENOMEM;
	copied = copy_from_iter(wbuf, len, from);
	if (!copied) {
		kvfree(wbuf);
		return -EFAULT;
	}

	mutex_lock(&g_gpt_lock);
	ret = apply_gpt_table_write(bdev, sec_sz, sec_sz,
				    (u64)pos, copied, wbuf,
				    &cov_off[0], &cov_len[0],
				    &cov_off[1], &cov_len[1]);
	if (!ret && disk_sz >= 2ULL * sec_sz) {
		ret = apply_gpt_table_write(bdev, disk_sz - sec_sz, sec_sz,
					    (u64)pos, copied, wbuf,
					    &cov_off[2], &cov_len[2],
					    &cov_off[3], &cov_len[3]);
	}
	/* Write any non-GPT bytes (e.g. LBA 0 protective MBR) untouched. */
	if (!ret) {
		size_t cur = 0;

		while (cur < copied) {
			u64 abs_off = (u64)pos + cur;
			size_t skip = 0;
			size_t chunk = copied - cur;

			for (int k = 0; k < 4; k++) {
				if (!cov_len[k])
					continue;
				if (abs_off >= cov_off[k] &&
				    abs_off < cov_off[k] + cov_len[k]) {
					skip = (size_t)(cov_off[k] + cov_len[k] - abs_off);
					break;
				}
				if (cov_off[k] > abs_off &&
				    cov_off[k] - abs_off < chunk)
					chunk = (size_t)(cov_off[k] - abs_off);
			}
			if (skip) {
				cur += min(skip, copied - cur);
				continue;
			}
			ret = phys_write(bdev, abs_off, wbuf + cur, chunk);
			if (ret)
				break;
			cur += chunk;
		}
	}
	if (!ret) {
		flush_bdev(bdev);
		invalidate_bdev(bdev);
	}
	mutex_unlock(&g_gpt_lock);
	kvfree(wbuf);

	if (ret) {
		iov_iter_revert(from, copied);
		return ret;
	}
	iocb->ki_pos += copied;
	return copied;
}

static const struct lun4_virt_region *find_lun4_vreg_at(struct gendisk *d,
							u64 pos,
							u64 *out_next_start)
{
	u64 next = U64_MAX;

	for (int k = 0; k < LUN4_MAX_VREGS; k++) {
		u64 rs, re;

		if (!READ_ONCE(g_lun4_vregs[k].valid))
			continue;
		smp_rmb();
		if (g_lun4_vregs[k].disk != d)
			continue;
		rs = g_lun4_vregs[k].start;
		re = rs + g_lun4_vregs[k].len;
		if (pos >= rs && pos < re)
			return &g_lun4_vregs[k];
		if (rs > pos && rs < next)
			next = rs;
	}
	if (out_next_start)
		*out_next_start = next;
	return NULL;
}

static noinline ssize_t hook_lun4_virt_read(struct kiocb *iocb,
					    struct iov_iter *to)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	u64 disk_sz = bdev_nr_bytes(bdev);
	u32 sec_sz = bdev_logical_block_size(bdev);
	loff_t pos = iocb->ki_pos;
	size_t len = iov_iter_count(to);
	size_t total = 0;
	u8 *kbuf;
	int ret = 0;

	if (sec_sz < 512 || sec_sz > 4096)
		sec_sz = HOUJI_BLOCK;
	if (pos < 0 || (u64)pos >= disk_sz)
		return 0;
	if (len > (size_t)(disk_sz - (u64)pos))
		len = (size_t)(disk_sz - (u64)pos);
	if (!len)
		return 0;

	/* Fast path for small pure-GPT reads (e.g. bootcontrolhal). */
	if (len <= 256U * 1024U &&
	    !range_hits_lun4_vreg(bdev->bd_disk, (u64)pos, len))
		return hook_lun4_gpt_read(iocb, to);

	if (!READ_ONCE(g_bdevs_ready))
		(void)open_ota_bdevs();

	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (total < len) {
		u64 cur = (u64)pos + total;
		size_t rem = len - total;
		u64 next_start = U64_MAX;
		const struct lun4_virt_region *r =
			find_lun4_vreg_at(bdev->bd_disk, cur, &next_start);
		size_t chunk;
		size_t copied;

		if (r) {
			chunk = min_t(u64, rem, r->start + r->len - cur);
			chunk = min_t(size_t, chunk, HOUJI_IO_CHUNK);
			if (r->kind == LUN4_VREG_BOOT && g_boot[r->slot].bdev) {
				ret = boot_read_chunk(r->slot, g_boot[r->slot].bdev,
						      cur - r->start, kbuf, chunk);
			} else if (r->kind == LUN4_VREG_BL &&
				   r->idx < ARRAY_SIZE(g_bl) &&
				   g_bl[r->idx].bdev[r->slot]) {
				ret = bl_read_chunk(&g_bl[r->idx], r->slot,
						    g_bl[r->idx].bdev[r->slot],
						    cur - r->start, kbuf, chunk);
			} else {
				ret = phys_read(bdev, cur, kbuf, chunk);
			}
		} else {
			u64 lim = next_start;

			if (cur < 0x10000ULL)
				lim = min_t(u64, lim, 0x10000ULL);
			else if (disk_sz > 0x10000ULL && cur < disk_sz - 0x10000ULL)
				lim = min_t(u64, lim, disk_sz - 0x10000ULL);
			chunk = min_t(u64, rem, lim - cur);
			chunk = min_t(size_t, chunk, HOUJI_IO_CHUNK);
			if (cur < 0x10000ULL ||
			    (disk_sz > 0x10000ULL && cur + chunk > disk_sz - 0x10000ULL)) {
				mutex_lock(&g_gpt_lock);
				ret = phys_read(bdev, cur, kbuf, chunk);
				if (!ret) {
					virtualize_gpt_table_for_read(bdev, sec_sz, sec_sz,
								      cur, chunk, kbuf);
					if (disk_sz >= 2ULL * sec_sz)
						virtualize_gpt_table_for_read(bdev, disk_sz - sec_sz,
									      sec_sz, cur, chunk, kbuf);
				}
				mutex_unlock(&g_gpt_lock);
			} else {
				ret = phys_read(bdev, cur, kbuf, chunk);
			}
		}
		if (ret)
			break;
		copied = copy_to_iter(kbuf, chunk, to);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}
		total += copied;
		if (copied < chunk)
			break;
	}
	kfree(kbuf);
	if (total)
		iocb->ki_pos += total;
	return total ? total : ret;
}

static noinline ssize_t hook_lun4_virt_write(struct kiocb *iocb,
					     struct iov_iter *from)
{
	struct block_device *bdev = iocb->ki_filp->private_data;
	u64 disk_sz = bdev_nr_bytes(bdev);
	u32 sec_sz = bdev_logical_block_size(bdev);
	loff_t pos = iocb->ki_pos;
	size_t len = iov_iter_count(from);
	size_t total = 0;
	bool touched_virt = false;
	u8 *kbuf;
	int ret = 0;

	if (sec_sz < 512 || sec_sz > 4096)
		sec_sz = HOUJI_BLOCK;
	if (pos < 0 || (u64)pos >= disk_sz)
		return -ENOSPC;
	if (len > (size_t)(disk_sz - (u64)pos))
		len = (size_t)(disk_sz - (u64)pos);
	if (!len)
		return 0;

	/* Fast path for small pure-GPT writes (e.g. bootcontrolhal). */
	if (len <= 256U * 1024U &&
	    !range_hits_lun4_vreg(bdev->bd_disk, (u64)pos, len))
		return hook_lun4_gpt_write(iocb, from);

	if (!READ_ONCE(g_bdevs_ready))
		(void)open_ota_bdevs();

	kbuf = kmalloc(HOUJI_IO_CHUNK, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (total < len) {
		u64 cur = (u64)pos + total;
		size_t rem = len - total;
		u64 next_start = U64_MAX;
		const struct lun4_virt_region *r =
			find_lun4_vreg_at(bdev->bd_disk, cur, &next_start);
		size_t chunk;
		size_t copied;

		if (r) {
			chunk = min_t(u64, rem, r->start + r->len - cur);
			chunk = min_t(size_t, chunk, HOUJI_IO_CHUNK);
		} else {
			u64 lim = next_start;

			if (cur < 0x10000ULL)
				lim = min_t(u64, lim, 0x10000ULL);
			else if (disk_sz > 0x10000ULL && cur < disk_sz - 0x10000ULL)
				lim = min_t(u64, lim, disk_sz - 0x10000ULL);
			chunk = min_t(u64, rem, lim - cur);
			chunk = min_t(size_t, chunk, HOUJI_IO_CHUNK);
		}

		copied = copy_from_iter(kbuf, chunk, from);
		if (!copied) {
			if (!total)
				ret = -EFAULT;
			break;
		}

		if (r) {
			if (r->kind == LUN4_VREG_BOOT && g_boot[r->slot].bdev) {
				ret = boot_write_chunk(r->slot, g_boot[r->slot].bdev,
						       cur - r->start, kbuf, copied);
				if (!ret) {
					touched_virt = true;
					invalidate_bdev(g_boot[r->slot].bdev);
				}
			} else if (r->kind == LUN4_VREG_BL &&
				   r->idx < ARRAY_SIZE(g_bl) &&
				   g_bl[r->idx].bdev[r->slot]) {
				ret = bl_write_chunk(&g_bl[r->idx], r->slot,
						     g_bl[r->idx].bdev[r->slot],
						     cur - r->start, kbuf, copied);
				if (!ret) {
					touched_virt = true;
					invalidate_bdev(g_bl[r->idx].bdev[r->slot]);
				}
			} else {
				ret = phys_write(bdev, cur, kbuf, copied);
			}
		} else if (cur < 0x10000ULL ||
			   (disk_sz > 0x10000ULL && cur + copied > disk_sz - 0x10000ULL)) {
			u64 cov_off[4] = { 0 };
			size_t cov_len[4] = { 0 };

			mutex_lock(&g_gpt_lock);
			ret = apply_gpt_table_write(bdev, sec_sz, sec_sz,
						    cur, copied, kbuf,
						    &cov_off[0], &cov_len[0],
						    &cov_off[1], &cov_len[1]);
			if (!ret && disk_sz >= 2ULL * sec_sz)
				ret = apply_gpt_table_write(bdev, disk_sz - sec_sz, sec_sz,
							    cur, copied, kbuf,
							    &cov_off[2], &cov_len[2],
							    &cov_off[3], &cov_len[3]);
			if (!ret) {
				size_t wcur = 0;

				while (wcur < copied) {
					u64 abs_off = cur + wcur;
					size_t skip = 0;
					size_t wchunk = copied - wcur;

					for (int k = 0; k < 4; k++) {
						if (!cov_len[k])
							continue;
						if (abs_off >= cov_off[k] &&
						    abs_off < cov_off[k] + cov_len[k]) {
							skip = (size_t)(cov_off[k] + cov_len[k] - abs_off);
							break;
						}
						if (cov_off[k] > abs_off &&
						    cov_off[k] - abs_off < wchunk)
							wchunk = (size_t)(cov_off[k] - abs_off);
					}
					if (skip) {
						wcur += min(skip, copied - wcur);
						continue;
					}
					ret = phys_write(bdev, abs_off, kbuf + wcur, wchunk);
					if (ret)
						break;
					wcur += wchunk;
				}
			}
			if (!ret)
				flush_bdev(bdev);
			mutex_unlock(&g_gpt_lock);
		} else {
			ret = phys_write(bdev, cur, kbuf, copied);
		}
		if (ret) {
			iov_iter_revert(from, copied);
			break;
		}
		total += copied;
	}
	if (total) {
		invalidate_bdev(bdev);
		iocb->ki_pos += total;
		if (touched_virt)
			mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(5000));
	}
	kfree(kbuf);
	return total ? total : ret;
}

static int write_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	struct kiocb *iocb = (struct kiocb *)regs->regs[0];
	struct iov_iter *from = (struct iov_iter *)regs->regs[1];
	struct block_device *bdev;
	const char *name;

	(void)p;
	if (!iocb || !iocb->ki_filp || !from)
		return 0;
	bdev = iocb->ki_filp->private_data;
	if (!bdev)
		return 0;
	if (is_lun4_virt_access(bdev, iocb->ki_pos, iov_iter_count(from))) {
		regs->pc = (unsigned long)hook_lun4_virt_write;
		return 1;
	}
	name = bdev_name(bdev);
	if (!is_protected_write_name(name))
		return 0;
	regs->pc = (unsigned long)hook_blkdev_write_iter;
	return 1;
}

static int read_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	struct kiocb *iocb = (struct kiocb *)regs->regs[0];
	struct iov_iter *to = (struct iov_iter *)regs->regs[1];
	struct block_device *bdev;
	const char *name;

	(void)p;
	if (!iocb || !iocb->ki_filp || !to)
		return 0;
	bdev = iocb->ki_filp->private_data;
	if (!bdev)
		return 0;
	if (is_lun4_virt_access(bdev, iocb->ki_pos, iov_iter_count(to))) {
		regs->pc = (unsigned long)hook_lun4_virt_read;
		return 1;
	}
	name = bdev_name(bdev);
	if (!is_protected_read_name(name))
		return 0;
	regs->pc = (unsigned long)hook_blkdev_read_iter;
	return 1;
}

static int reboot_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	(void)p;
	if (atomic_read(&g_unsafe_count) || atomic_read(&g_dirty_count)) {
		pr_err("noavb_houji_ota: blocking reboot with pending/unsafe OTA state (dirty=%d unsafe=%d)\n",
		       atomic_read(&g_dirty_count), atomic_read(&g_unsafe_count));
		regs->regs[0] = (unsigned long)(long)-EIO;
		regs->pc = regs->regs[30];
		return 1;
	}
	return 0;
}

static struct kprobe g_kp_write = {
	.symbol_name = "blkdev_write_iter",
	.pre_handler = write_pre_handler,
};
static struct kprobe g_kp_read = {
	.symbol_name = "blkdev_read_iter",
	.pre_handler = read_pre_handler,
};
static struct kprobe g_kp_reboot = {
	.symbol_name = "__arm64_sys_reboot",
	.pre_handler = reboot_pre_handler,
};

static bool g_krp_open_reg;
static bool g_kp_close_reg;

static bool is_protected_dev(dev_t dev)
{
	for (int s = 0; s < 2; s++) {
		if (dev && dev == READ_ONCE(g_boot_dev[s]))
			return true;
	}
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		for (int s = 0; s < 2; s++) {
			if (dev && dev == READ_ONCE(g_bl_dev[i][s]))
				return true;
		}
	}
	return false;
}

struct open_probe_data {
	bool counted;
};

static int open_entry_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct inode *inode = (struct inode *)regs->regs[0];
	struct file *filp = (struct file *)regs->regs[1];
	struct open_probe_data *data = (struct open_probe_data *)ri->data;

	data->counted = false;
	if (!inode || !filp)
		return 0;
	if ((filp->f_mode & FMODE_WRITE) && is_protected_dev(inode->i_rdev)) {
		atomic_inc(&g_open_writes);
		data->counted = true;
		mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(60000));
	}
	return 0;
}

static int open_ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct open_probe_data *data = (struct open_probe_data *)ri->data;

	if (data->counted && regs_return_value (regs) != 0) {
		if (atomic_dec_if_positive (&g_open_writes) == 0 &&
		    atomic_read (&g_dirty_count) > 0) {
			mod_delayed_work (system_wq, &g_finalize_work, msecs_to_jiffies (500));
		}
	}
	return 0;
}

static int close_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	struct file *filp = (struct file *)regs->regs[1];
	struct block_device *bdev;
	const char *name;

	(void)p;
	if (!filp)
		return 0;
	bdev = filp->private_data;
	if (!bdev)
		return 0;
	name = bdev_name(bdev);
	if (!name || !strcmp(name, "misc") ||
	    !is_protected_write_name(name) || !(filp->f_mode & FMODE_WRITE))
		return 0;
	if (atomic_dec_if_positive (&g_open_writes) == 0 &&
	    atomic_read (&g_dirty_count) > 0) {
		mod_delayed_work (system_wq, &g_finalize_work, msecs_to_jiffies (500));
	}
	return 0;
}

static struct kretprobe g_krp_open = {
	.kp.symbol_name = "blkdev_open",
	.entry_handler = open_entry_handler,
	.handler = open_ret_handler,
	.data_size = sizeof(struct open_probe_data),
	.maxactive = 128,
};
static struct kprobe g_kp_close = {
	.symbol_name = "blkdev_close",
	.pre_handler = close_pre_handler,
};
static bool g_kp_write_reg;
static bool g_kp_read_reg;
static bool g_kp_reboot_reg;

/* ------------------------------------------------------------------------- */
/* Early xbmeta_a -> vbmeta_a partition metadata mapping                      */
/* ------------------------------------------------------------------------- */

/*
 * Android's first-stage init and libavb hardcode the top-level vbmeta
 * partition name "vbmeta" (=> vbmeta_a).  Stage 1 renamed the GPT entry to
 * xbmeta_a.  Rather than creating a userspace symlink (too late for
 * FirstStageMount), rewrite the kernel partition metadata before
 * FirstStageMount regenerates uevents.  part_uevent() emits PARTNAME from
 * bd_meta_info->volname, so the block layer naturally exposes vbmeta_a.
 */
static void record_lun4_vreg(int vidx, struct block_device *bdev,
			     u8 kind, u8 idx, u8 slot)
{
	struct lun4_virt_region *r;
	u64 len;

	if (!bdev || !bdev->bd_disk || vidx < 0 || vidx >= LUN4_MAX_VREGS)
		return;
	len = bdev_nr_bytes(bdev);
	if (!len)
		return;
	r = &g_lun4_vregs[vidx];
	r->disk = bdev->bd_disk;
	r->start = (u64)bdev->bd_start_sect << SECTOR_SHIFT;
	r->len = len;
	r->kind = kind;
	r->idx = idx;
	r->slot = slot;
	smp_wmb();
	WRITE_ONCE(r->valid, true);
}

static int part_uevent_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
	struct device *dev = (struct device *)regs->regs[0];
	struct block_device *bdev;
	const char *name;
	bool found = false;

	(void)p;
	if (!dev)
		return 0;
	bdev = dev_to_bdev(dev);
	if (!bdev || !bdev->bd_meta_info)
		return 0;
	name = bdev->bd_meta_info->volname;
	if (!strcmp(name, "xbmeta_a") || !strcmp(name, "xbmeta_b")) {
		if (bdev->bd_disk)
			WRITE_ONCE(g_lun4_disk, bdev->bd_disk);
		WRITE_ONCE(bdev->bd_meta_info->volname[0], 'v');
		return 0;
	}
	if (!strcmp(name, "boot_a")) {
		if (bdev->bd_disk)
			WRITE_ONCE(g_lun4_disk, bdev->bd_disk);
		record_lun4_vreg(0, bdev, LUN4_VREG_BOOT, 0, 0);
		WRITE_ONCE(g_boot_dev[0], bdev->bd_dev);
		found = true;
	} else if (!strcmp(name, "boot_b")) {
		if (bdev->bd_disk)
			WRITE_ONCE(g_lun4_disk, bdev->bd_disk);
		record_lun4_vreg(1, bdev, LUN4_VREG_BOOT, 0, 1);
		WRITE_ONCE(g_boot_dev[1], bdev->bd_dev);
		found = true;
	} else {
		for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
			int slot = slot_from_name(name, g_bl[i].name);
			if (slot >= 0) {
				record_lun4_vreg(2 + (int)i * 2 + slot, bdev,
						 LUN4_VREG_BL, (u8)i, (u8)slot);
				WRITE_ONCE(g_bl_dev[i][slot], bdev->bd_dev);
				found = true;
				break;
			}
		}
	}
	if (found && !READ_ONCE (g_bdevs_ready)) {
		atomic_set (&g_bdev_tries, 0);
		mod_delayed_work(system_wq, &g_bdev_work, 0);
	}
	return 0;
}

static struct kprobe g_kp_part_uevent = {
	.symbol_name = "part_uevent",
	.pre_handler = part_uevent_pre_handler,
};
static bool g_kp_part_uevent_reg;

/* ------------------------------------------------------------------------- */
/* Init / exit                                                                */
/* ------------------------------------------------------------------------- */

static struct block_device *open_bdev_dev(dev_t dev)
{
	struct block_device *bdev;

	if (!dev)
		return NULL;
	bdev = blkdev_get_by_dev(dev, FMODE_READ | FMODE_WRITE, NULL);
	if (IS_ERR(bdev)) {
		pr_debug("noavb_houji_ota: blkdev_get_by_dev(%u:%u) failed: %ld\n",
			 MAJOR(dev), MINOR(dev), PTR_ERR(bdev));
		return NULL;
	}
	return bdev;
}

static void close_bdev(struct block_device **bdev)
{
	if (*bdev) {
		blkdev_put(*bdev, FMODE_READ | FMODE_WRITE);
		*bdev = NULL;
	}
}

/* Caller must hold g_lock. */
static void close_ota_bdevs(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++)
		for (int s = 0; s < 2; s++)
			if (g_bl_owned[i][s]) {
				close_bdev(&g_bl[i].bdev[s]);
				g_bl_owned[i][s] = false;
			}
	for (int s = 0; s < 2; s++) {
		if (g_boot_owned[s]) {
			close_bdev(&g_boot[s].bdev);
			g_boot_owned[s] = false;
		}
		vfree(g_boot[s].temp);
		g_boot[s].temp = NULL;
	}
	g_bdevs_ready = false;
}

static int open_ota_bdevs(void)
{
	int ret = 0;

	if (READ_ONCE (g_bdevs_ready))
		return 0;
	mutex_lock (&g_lock);
	if (READ_ONCE (g_bdevs_ready)) {
		mutex_unlock (&g_lock);
		return 0;
	}

	for (int s = 0; s < 2; s++) {
		if (!g_boot[s].bdev) {
			g_boot[s].bdev = open_bdev_dev(READ_ONCE (g_boot_dev[s]));
			g_boot_owned[s] = (g_boot[s].bdev != NULL);
		}
	}
	if (!g_boot[0].bdev || !g_boot[1].bdev) {
		ret = -ENODEV;
		goto not_ready;
	}

	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		for (int s = 0; s < 2; s++) {
			if (!g_bl[i].bdev[s]) {
				g_bl[i].bdev[s] = open_bdev_dev(READ_ONCE (g_bl_dev[i][s]));
				g_bl_owned[i][s] = (g_bl[i].bdev[s] != NULL);
			}
			if (!g_bl[i].bdev[s] && !g_bl[i].optional) {
				ret = -ENODEV;
				goto not_ready;
			}
		}
	}

	baseline_load(0);
	baseline_load(1);
	load_meta_footer(0, g_boot[0].bdev);
	load_meta_footer(1, g_boot[1].bdev);
	WRITE_ONCE (g_bdevs_ready, true);
	pr_info("noavb_houji_ota: OTA block devices ready\n");
	mutex_unlock (&g_lock);
	return 0;

not_ready:
	close_ota_bdevs();
	mutex_unlock (&g_lock);
	return ret;
}

#ifdef NOAVB_ENABLE_SIM_OTA
static ssize_t sim_boot_rw(int slot, bool write, loff_t pos,
			    void *buf, size_t len)
{
	struct kvec kv = { .iov_base = buf, .iov_len = len };
	struct iov_iter iter;
	struct kiocb kiocb = { .ki_pos = pos };

	iov_iter_kvec(&iter, write ? WRITE : READ, &kv, 1, len);
	if (write)
		return boot_write(slot, g_boot[slot].bdev, &kiocb, &iter);
	return boot_read(slot, g_boot[slot].bdev, &kiocb, &iter);
}

static ssize_t sim_bl_rw(int group, int slot, bool write, loff_t pos,
			 void *buf, size_t len)
{
	struct bl_group *g = &g_bl[group];
	struct kvec kv = { .iov_base = buf, .iov_len = len };
	struct iov_iter iter;
	struct kiocb kiocb = { .ki_pos = pos };

	iov_iter_kvec(&iter, write ? WRITE : READ, &kv, 1, len);
	if (write)
		return bl_write(g, slot, g->bdev[slot], &kiocb, &iter);
	return bl_read(g, slot, g->bdev[slot], &kiocb, &iter);
}

static void sim_ota_work_fn(struct work_struct *work)
{
	u8 *buf = NULL;
	u8 *cmp = NULL;
	u8 *orig = NULL;
	int ret = 0;

	(void)work;
	if (g_sim_done || !READ_ONCE(g_bdevs_ready))
		return;
	buf = vmalloc(MAX_BL_IMAGE_SIZE);
	cmp = vmalloc(MAX_BL_IMAGE_SIZE);
	orig = vmalloc(MAX_BL_IMAGE_SIZE);
	if (!buf || !cmp || !orig) {
		ret = -ENOMEM;
		goto out;
	}

	/* 1. abl_b first, before boot_b (reproduces first OTA ordering). */
	{
		size_t len = min_t(u64, g_bl[0].default_size,
				   bdev_nr_bytes(g_bl[0].bdev[1]));
		if (sim_bl_rw(0, 0, false, 0, orig, len) != (ssize_t)len) {
			pr_err("noavb_houji_ota: SIM_OTA abl read failed\n");
			ret = -EIO;
			goto out;
		}
		memcpy(buf, orig, len);
		buf[0] ^= 0x5A;
		buf[len / 2] ^= 0x3C;
		buf[len - 1] ^= 0xA5;
		if (sim_bl_rw(0, 1, true, 0, buf, len) != (ssize_t)len) {
			pr_err("noavb_houji_ota: SIM_OTA abl write failed\n");
			ret = -EIO;
			goto out;
		}
		finalize_all_pending();
		memset(cmp, 0, len);
		if (sim_bl_rw(0, 1, false, 0, cmp, len) != (ssize_t)len ||
		    memcmp(buf, cmp, len) != 0) {
			pr_err("noavb_houji_ota: SIM_OTA abl_b logical readback mismatch\n");
			ret = -EIO;
			goto out;
		}
		if (phys_read(g_bl[0].bdev[1], 0, cmp, len) != 0 ||
		    memcmp(orig, cmp, len) != 0) {
			pr_err("noavb_houji_ota: SIM_OTA abl_b physical restore mismatch\n");
			ret = -EIO;
			goto out;
		}
		pr_info("noavb_houji_ota: SIM_OTA abl_b PASS\n");
	}

	/* 2. boot_b: read stock boot_a logical image, write boot_b, finalize, verify. */
	{
		loff_t pos;
		for (pos = 0; pos < BOOT_PART_SIZE; pos += HOUJI_IO_CHUNK) {
			size_t n = min_t(loff_t, BOOT_PART_SIZE - pos, HOUJI_IO_CHUNK);
			if (sim_boot_rw(0, false, pos, buf, n) != (ssize_t)n ||
			    sim_boot_rw(1, true, pos, buf, n) != (ssize_t)n) {
				pr_err("noavb_houji_ota: SIM_OTA boot write failed pos=%lld\n", pos);
				ret = -EIO;
				goto out;
			}
		}
		finalize_all_pending();
		for (pos = 0; pos < BOOT_PART_SIZE; pos += HOUJI_IO_CHUNK) {
			size_t n = min_t(loff_t, BOOT_PART_SIZE - pos, HOUJI_IO_CHUNK);
			if (sim_boot_rw(0, false, pos, buf, n) != (ssize_t)n ||
			    sim_boot_rw(1, false, pos, cmp, n) != (ssize_t)n ||
			    memcmp(buf, cmp, n) != 0) {
				pr_err("noavb_houji_ota: SIM_OTA boot_b readback mismatch pos=%lld\n", pos);
				ret = -EIO;
				goto out;
			}
		}
		pr_info("noavb_houji_ota: SIM_OTA boot_b PASS\n");
	}

	/* 3. xbl_b / xbl_config_b. */
	for (int group = 1; group < (int)ARRAY_SIZE(g_bl); group++) {
		size_t len;
		if (!g_bl[group].bdev[0] || !g_bl[group].bdev[1]) {
			if (g_bl[group].optional)
				continue;
			ret = -ENODEV;
			goto out;
		}
		len = min_t(u64, g_bl[group].default_size,
			    bdev_nr_bytes(g_bl[group].bdev[1]));
		if (sim_bl_rw(group, 0, false, 0, orig, len) != (ssize_t)len) {
			pr_err("noavb_houji_ota: SIM_OTA %s read failed\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		memcpy(buf, orig, len);
		buf[0] ^= 0x5A;
		buf[len / 2] ^= 0x3C;
		buf[len - 1] ^= 0xA5;
		if (sim_bl_rw(group, 1, true, 0, buf, len) != (ssize_t)len) {
			pr_err("noavb_houji_ota: SIM_OTA %s write failed\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		finalize_all_pending();
		memset(cmp, 0, len);
		if (sim_bl_rw(group, 1, false, 0, cmp, len) != (ssize_t)len ||
		    memcmp(buf, cmp, len) != 0) {
			pr_err("noavb_houji_ota: SIM_OTA %s_b logical readback mismatch\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		if (phys_read(g_bl[group].bdev[1], 0, cmp, len) != 0 ||
		    memcmp(orig, cmp, len) != 0) {
			pr_err("noavb_houji_ota: SIM_OTA %s_b physical restore mismatch\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		pr_info("noavb_houji_ota: SIM_OTA %s_b PASS\n", g_bl[group].name);
	}

	pr_info("noavb_houji_ota: SIM_OTA PASS\n");
out:
	if (ret)
		pr_err("noavb_houji_ota: SIM_OTA FAIL ret=%d\n", ret);
	if (buf)
		vfree(buf);
	if (cmp)
		vfree(cmp);
	if (orig)
		vfree(orig);
	g_sim_done = true;
}

#endif

static void bdev_work_fn(struct work_struct *work)
{
	int ret;

	(void)work;
	ret = open_ota_bdevs();
#ifdef NOAVB_ENABLE_SIM_OTA
	if (!ret && g_simulate_ota && !g_sim_done)
		schedule_work(&g_sim_work);
	else
#endif
	if (ret && atomic_read (&g_bdev_tries) < 100) {
		atomic_inc (&g_bdev_tries);
		schedule_delayed_work(&g_bdev_work, msecs_to_jiffies(100));
	} else if (ret) {
		pr_warn("noavb_houji_ota: OTA block devices still unavailable (%d)\n", ret);
	}
}

static int __init noavb_houji_init(void)
{
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(g_bl) > MAX_BASELINE_IMAGES);
	memset(g_boot, 0, sizeof(g_boot));
	memset(g_baseline, 0, sizeof(g_baseline));
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		for (int s = 0; s < 2; s++) {
			g_bl[i].bdev[s] = NULL;
			g_bl[i].dirty[s] = false;
			g_bl[i].write_end[s] = 0;
		}
	}
	WRITE_ONCE (g_bdevs_ready, false);
	WRITE_ONCE (g_lun4_disk, NULL);
	memset(g_lun4_vregs, 0, sizeof(g_lun4_vregs));
	atomic_set (&g_bdev_tries, 0);
	g_boot_owned[0] = false;
	g_boot_owned[1] = false;
	memset(g_bl_owned, 0, sizeof(g_bl_owned));
	memset(g_boot_dev, 0, sizeof(g_boot_dev));
	memset(g_bl_dev, 0, sizeof(g_bl_dev));

	INIT_DELAYED_WORK(&g_finalize_work, finalize_work_fn);
	INIT_DELAYED_WORK(&g_bdev_work, bdev_work_fn);
#ifdef NOAVB_ENABLE_SIM_OTA
	INIT_WORK(&g_sim_work, sim_ota_work_fn);
	g_sim_done = false;
#endif

	/* Must be registered before first-stage init regenerates uevents. */
	ret = register_kprobe(&g_kp_part_uevent);
	if (ret) {
		pr_err("noavb_houji_ota: register part_uevent kprobe failed: %d\n", ret);
		return ret;
	}
	g_kp_part_uevent_reg = true;

	ret = register_kprobe(&g_kp_write);
	if (ret) {
		pr_err("noavb_houji_ota: register blkdev_write_iter kprobe failed: %d\n", ret);
		goto err_part;
	}
	g_kp_write_reg = true;
	ret = register_kprobe(&g_kp_read);
	if (ret) {
		pr_err("noavb_houji_ota: register blkdev_read_iter kprobe failed: %d\n", ret);
		goto err_kp_write;
	}
	g_kp_read_reg = true;
	ret = register_kprobe(&g_kp_reboot);
	if (ret) {
		pr_warn("noavb_houji_ota: register reboot kprobe failed: %d (misc hook still active)\n", ret);
	} else {
		g_kp_reboot_reg = true;
	}
	ret = register_kretprobe(&g_krp_open);
	if (ret) {
		pr_err("noavb_houji_ota: register blkdev_open kretprobe failed: %d\n", ret);
		goto err_kp_read;
	}
	g_krp_open_reg = true;
	ret = register_kprobe(&g_kp_close);
	if (ret) {
		pr_err("noavb_houji_ota: register blkdev_close kprobe failed: %d\n", ret);
		goto err_krp_open;
	}
	g_kp_close_reg = true;
	atomic_set(&g_open_writes, 0);

	/* Module is loaded before first-stage init creates /dev/block/by-name.
	 * Defer OTA bdev opening; early vbmeta mapping is already active. */
	schedule_delayed_work(&g_bdev_work, msecs_to_jiffies(100));
	pr_info("noavb_houji_ota: loaded early (xbmeta_a -> vbmeta_a, OTA bdevs deferred)\n");
	return 0;

err_krp_open:
	if (g_krp_open_reg) {
		unregister_kretprobe(&g_krp_open);
		g_krp_open_reg = false;
	}
err_kp_read:
	if (g_kp_read_reg) {
		unregister_kprobe(&g_kp_read);
		g_kp_read_reg = false;
	}
err_kp_write:
	if (g_kp_write_reg) {
		unregister_kprobe(&g_kp_write);
		g_kp_write_reg = false;
	}
err_part:
	if (g_kp_reboot_reg) {
		unregister_kprobe(&g_kp_reboot);
		g_kp_reboot_reg = false;
	}
	if (g_kp_part_uevent_reg) {
		unregister_kprobe(&g_kp_part_uevent);
		g_kp_part_uevent_reg = false;
	}
	return ret;
}

static void __exit noavb_houji_exit(void)
{
	if (g_kp_part_uevent_reg) {
		unregister_kprobe(&g_kp_part_uevent);
		g_kp_part_uevent_reg = false;
	}
	if (g_kp_write_reg)
		unregister_kprobe(&g_kp_write);
	if (g_kp_read_reg)
		unregister_kprobe(&g_kp_read);
	if (g_kp_reboot_reg)
		unregister_kprobe(&g_kp_reboot);
	if (g_krp_open_reg)
		unregister_kretprobe(&g_krp_open);
	if (g_kp_close_reg)
		unregister_kprobe(&g_kp_close);
	cancel_delayed_work_sync(&g_bdev_work);
#ifdef NOAVB_ENABLE_SIM_OTA
	cancel_work_sync(&g_sim_work);
#endif
	cancel_delayed_work_sync(&g_finalize_work);
	mutex_lock (&g_lock);
	close_ota_bdevs();
	mutex_unlock (&g_lock);
	pr_info("noavb_houji_ota: unloaded\n");
}

module_init(noavb_houji_init);
module_exit(noavb_houji_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("noavb-houji14 PoC");
MODULE_DESCRIPTION("Houji OTA vbmeta/boot-trailing/ABL kernel guard");
MODULE_VERSION("0.1");
