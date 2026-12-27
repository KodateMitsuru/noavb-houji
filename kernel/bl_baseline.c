// SPDX-License-Identifier: GPL-2.0
/*
 * Bootloader (ABL) HBL1 baseline archive, restore, and OTA finalize pipeline.
 */

#include "noavb_houji_internal.h"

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
	if (!ret)
		*out_size = min_t(u64, g->default_size, MAX_BL_IMAGE_SIZE);
out:
	kfree(buf);
	return ret;
}

/* Save only dirty BL partitions into the existing baseline archive.
 * Non-dirty baseline images are preserved; dirty target images are saved
 * before restore_bl_locked() replaces them with the other slot. */
int baseline_save_dirty_locked(int slot)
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

		pr_warn("noavb_partition_redirect: boot_%c front payload_end=%llu overlaps baseline area at 0x%llx; copying stage2 front\n",
			slot ? 'b' : 'a', front_end, BOOT_BASELINE_OFFSET);
		if (!g_boot[other].bdev)
			return -ENODEV;
		{
			u32 other_hv = 0;
			u64 other_end = 0;

			ret = parse_boot_header_at(g_boot[other].bdev, 0, &other_hv, &other_end);
			if (ret || other_end > BOOT_BASELINE_OFFSET) {
				pr_err("noavb_partition_redirect: source boot_%c front invalid (%llu > %llu)\n",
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
			pr_err("noavb_partition_redirect: boot_%c front still invalid after copy (%llu > %llu)\n",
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
				pr_err("noavb_partition_redirect: %s_%c baseline size invalid: %d\n",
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
	if (!any)
		return 0;
	baseline_compute_offsets(&bs);
	if (bs.hdr.total_size > BOOT_BASELINE_SIZE) {
		pr_err("noavb_partition_redirect: baseline archive %u exceeds %llu\n",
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
			pr_info("noavb_partition_redirect: saved %s_%c stock baseline (%u bytes crc=%08x)\n",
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
		pr_info("noavb_partition_redirect: boot_%c baseline archive updated (total=%u)\n",
			slot ? 'b' : 'a', bs.hdr.total_size);
	}
out:
	kfree(hblk);
	kfree(buf);
	if (images)
		vfree(images);
	return ret;
}

void baseline_load(int slot)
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
			pr_warn("noavb_partition_redirect: baseline slot %d image %d out of range\n",
				slot, i);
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
			pr_warn("noavb_partition_redirect: baseline slot %d image %d crc mismatch (%08x/%08x)\n",
				slot, i, ~crc, bs.hdr.crcs[i]);
			return;
		}
	}
	kfree(buf);
	bs.valid = true;
	g_baseline[slot] = bs;
	pr_info("noavb_partition_redirect: boot_%c baseline loaded (abl=%u)\n",
		slot ? 'b' : 'a', bs.hdr.sizes[0]);
}

int restore_bl_locked(int group_idx, int slot)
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
		pr_err("noavb_partition_redirect: restore %s_%c from %s_%c failed: %d\n",
		       g->name, slot ? 'b' : 'a', g->name, other ? 'b' : 'a', ret);
		return ret;
	}
	pr_info("noavb_partition_redirect: restored %s_%c from %s_%c (%lld bytes)\n",
		g->name, slot ? 'b' : 'a', g->name, other ? 'b' : 'a', len);
	return 0;
}

int finalize_all_pending(void)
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

void finalize_work_fn(struct work_struct *work)
{
	int ret;

	(void)work;
	if (atomic_read(&g_open_writes) > 0) {
		mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(5000));
		return;
	}
	ret = finalize_all_pending();
	if (ret)
		pr_warn("noavb_partition_redirect: deferred finalize failed: %d\n", ret);
}

int bl_write_chunk(struct bl_group *g, int slot,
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

int bl_read_chunk(struct bl_group *g, int slot,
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

ssize_t bl_write(struct bl_group *g, int slot,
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

ssize_t bl_read(struct bl_group *g, int slot,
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
