// SPDX-License-Identifier: GPL-2.0
/*
 * Raw LUN4 whole-disk virtualization:
 *   - GPT xbmeta_a <-> vbmeta_a name rewrite + CRC recomputation
 *   - Virtualized boot_a/b and abl_a/b partition region dispatch
 */

#include "noavb_houji_internal.h"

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

void record_lun4_vreg(int vidx, struct block_device *bdev,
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

bool is_lun4_virt_access(struct block_device *bdev, loff_t pos, size_t len)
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
	pr_info("noavb_partition_redirect: LUN4 GPT write @0x%llx (%zuB) hdr=0x%llx preserved xbmeta_a + CRCs\n",
		w_pos, w_len, hdr_off);
out:
	kvfree(ents);
	kfree(hdr);
	return ret;
}

static int write_non_gpt_ranges(struct block_device *bdev, u64 base_pos,
				const u8 *buf, size_t len,
				const u64 cov_off[4], const size_t cov_len[4])
{
	size_t cur = 0;

	while (cur < len) {
		u64 abs_off = base_pos + cur;
		size_t skip = 0;
		size_t chunk = len - cur;
		int ret;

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
			cur += min(skip, len - cur);
			continue;
		}
		ret = phys_write(bdev, abs_off, buf + cur, chunk);
		if (ret)
			return ret;
		cur += chunk;
	}
	return 0;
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

	if (atomic_read(&g_open_writes) == 0 && atomic_read(&g_dirty_count) > 0) {
		ret = finalize_all_pending();
		if (ret)
			return ret;
	}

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
	if (!ret)
		ret = write_non_gpt_ranges(bdev, (u64)pos, wbuf, copied,
					   cov_off, cov_len);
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

noinline ssize_t hook_lun4_virt_read(struct kiocb *iocb,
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

noinline ssize_t hook_lun4_virt_write(struct kiocb *iocb,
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
			if (!ret)
				ret = write_non_gpt_ranges(bdev, cur, kbuf, copied,
							   cov_off, cov_len);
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
