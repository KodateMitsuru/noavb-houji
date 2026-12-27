// SPDX-License-Identifier: GPL-2.0
/*
 * Trailing boot image virtualization, PABT metadata, and boot_a/boot_b I/O.
 */

#include "noavb_houji_internal.h"

int parse_boot_header_at(struct block_device *bdev, loff_t off,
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

static int compute_payload_crc(struct block_device *bdev, u64 payload_end,
			       u32 *out_crc)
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
		pr_err("noavb_partition_redirect: boot_%c payload_end=%llu > trailing %llu; overflow not safely removable\n",
		       slot ? 'b' : 'a', payload_end, BOOT_TRAILING_SIZE);
		return false;
	}
	if (!temp)
		return true;
	for (i = 0; i < BOOT_TEMP_SIZE; i++) {
		if (temp[i]) {
			nonzero++;
			if (i < BOOT_TEMP_SIZE - 64)
				nonzero_outside_footer++;
		}
	}
	footer_magic = (memcmp(temp + BOOT_TEMP_SIZE - 64, "AVBf", 4) == 0);
	if (nonzero_outside_footer) {
		pr_err("noavb_partition_redirect: boot_%c temp overflow has %zu non-zero bytes outside AVB footer; cannot safely remove\n",
		       slot ? 'b' : 'a', nonzero_outside_footer);
		return false;
	}
	if (nonzero && !footer_magic) {
		pr_err("noavb_partition_redirect: boot_%c temp overflow has non-zero tail without AVBf footer; cannot safely remove\n",
		       slot ? 'b' : 'a');
		return false;
	}
	if (nonzero)
		pr_info("noavb_partition_redirect: boot_%c temp overflow is zero padding + AVBf footer (%zu bytes), safe to remove\n",
			slot ? 'b' : 'a', nonzero);
	else
		pr_info("noavb_partition_redirect: boot_%c temp 8MiB overflow is all zero, safe to remove\n",
			slot ? 'b' : 'a');
	return true;
}

void clear_dirty_count(bool was_dirty)
{
	if (was_dirty)
		atomic_dec(&g_dirty_count);
}

void mark_unsafe(int slot)
{
	if (!g_boot[slot].unsafe) {
		g_boot[slot].unsafe = true;
		atomic_inc(&g_unsafe_count);
	}
}

void clear_unsafe(int slot)
{
	if (g_boot[slot].unsafe) {
		g_boot[slot].unsafe = false;
		atomic_dec(&g_unsafe_count);
	}
}

void load_meta_footer(int slot, struct block_device *bdev)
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
		pr_warn("noavb_partition_redirect: load_meta_footer slot %d read failed\n", slot);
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
			pr_info("noavb_partition_redirect: boot_%c saved AVB footer loaded\n",
				slot ? 'b' : 'a');
		} else {
			pr_warn("noavb_partition_redirect: load_meta_footer slot %d bad meta magic=%x ver=%x crc=%x/%x\n",
				slot, m->magic, m->version, crc, m->meta_crc32);
		}
	}
	kfree(blk);
}

int finalize_boot_locked(int slot)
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
			pr_err("noavb_partition_redirect: source boot_%c front invalid (%llu > %llu)\n",
			       other ? 'b' : 'a', other_end, BOOT_BASELINE_OFFSET);
			return -EINVAL;
		}
	}
	ret = copy_bdev_range(g_boot[other].bdev, 0, g_boot[slot].bdev, 0,
			      BOOT_BASELINE_OFFSET);
	if (ret) {
		pr_err("noavb_partition_redirect: copy front %c -> %c failed: %d\n",
		       other ? 'b' : 'a', slot ? 'b' : 'a', ret);
		return ret;
	}

	/* Save the newly-written stock abl into the target front padding
	 * before restore_bl_locked() puts the old ABL back. */
	ret = baseline_save_dirty_locked(slot);
	if (ret) {
		pr_err("noavb_partition_redirect: boot_%c baseline save failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	ret = parse_boot_payload_end(g_boot[slot].bdev, &header_version, &payload_end);
	if (ret) {
		pr_err("noavb_partition_redirect: boot_%c header parse failed: %d\n",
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
			pr_err("noavb_partition_redirect: boot_%c AVBf bounds invalid (orig=%llu raw=%llu off=%llu sz=%llu)\n",
			       slot ? 'b' : 'a', orig_sz, raw_payload_end, vbm_off, vbm_size);
			mark_unsafe(slot);
			return -EINVAL;
		}
		if (phys_read(g_boot[slot].bdev, BOOT_PAYLOAD_OFFSET + vbm_off,
			      vbm_magic, sizeof(vbm_magic)) != 0 ||
		    memcmp(vbm_magic, "AVB0", 4) != 0) {
			pr_err("noavb_partition_redirect: boot_%c AVB0 magic missing at vbmeta_offset=0x%llx\n",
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
		pr_err("noavb_partition_redirect: boot_%c payload CRC failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	/* Flush front and trailing payload before committing PABT metadata. */
	ret = flush_bdev(g_boot[slot].bdev);
	if (ret) {
		pr_err("noavb_partition_redirect: boot_%c pre-PABT flush failed: %d\n",
		       slot ? 'b' : 'a', ret);
		mark_unsafe(slot);
		return ret;
	}

	ret = write_pabt_meta(slot, header_version, payload_end, payload_crc,
			      footer, has_footer,
			      has_footer ? read_be64_local(footer + 20) : 0);
	if (ret) {
		pr_err("noavb_partition_redirect: boot_%c PABT meta write failed: %d\n",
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
		pr_info("noavb_partition_redirect: boot_%c temp 8MiB overflow removed after safe check\n",
			slot ? 'b' : 'a');
	}
	clear_unsafe(slot);
	pr_info("noavb_partition_redirect: boot_%c finalized: payload_end=%llu hv=%u crc=%08x footer=%s\n",
		slot ? 'b' : 'a', payload_end, header_version, payload_crc,
		has_footer ? "saved" : "none");
	return 0;
}

int boot_write_chunk(int slot, struct block_device *bdev,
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

ssize_t boot_write(int slot, struct block_device *caller_bdev,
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

int boot_read_chunk(int slot, struct block_device *bdev,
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

ssize_t boot_read(int slot, struct block_device *caller_bdev,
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
