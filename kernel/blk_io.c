// SPDX-License-Identifier: GPL-2.0
/*
 * Raw BIO block I/O and partition name helpers for noavb_partition_redirect.
 */

#include "noavb_houji_internal.h"

#define HOUJI_BIO_PAGES 16U

const char *bdev_name(struct block_device *bdev)
{
	if (!bdev)
		return NULL;
	if (bdev->bd_meta_info && bdev->bd_meta_info->volname[0])
		return (const char *)bdev->bd_meta_info->volname;
	if (bdev->bd_disk)
		return bdev->bd_disk->disk_name;
	return NULL;
}

int slot_from_name(const char *name, const char *base)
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

bool is_boot_name(const char *name)
{
	return !strcmp(name, "boot_a") || !strcmp(name, "boot_b");
}

bool is_protected_write_name(const char *name)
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

bool is_protected_read_name(const char *name)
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

struct bl_group *bl_group_from_name(const char *name, int *slot)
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

u32 standard_crc32_update(u32 crc, const void *buf, size_t len)
{
	return crc32_le(crc, (const unsigned char *)buf, len);
}

u64 read_be64_local(const u8 *p)
{
	u64 v = 0;

	for (int i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

/* Raw block I/O via bio: safe from our hook (does not call blkdev_*_iter). */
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

int phys_read(struct block_device *bdev, loff_t off, void *buf, size_t len)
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

int flush_bdev(struct block_device *bdev)
{
	int ret;

	if (!bdev)
		return -ENODEV;
	ret = blkdev_issue_flush(bdev);
	if (ret)
		pr_warn("noavb_partition_redirect: blkdev_issue_flush failed: %d\n", ret);
	return ret;
}

int phys_write(struct block_device *bdev, loff_t off, const void *buf, size_t len)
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

int copy_bdev_range(struct block_device *src, loff_t src_off,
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

ssize_t bdev_raw_write(struct block_device *bdev, struct kiocb *iocb,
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

ssize_t bdev_raw_read(struct block_device *bdev, struct kiocb *iocb,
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
