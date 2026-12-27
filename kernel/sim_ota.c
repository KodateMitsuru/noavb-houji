// SPDX-License-Identifier: GPL-2.0
/*
 * Optional internal A->B OTA self-test (enabled with NOAVB_SIM_OTA=1).
 */

#include "noavb_houji_internal.h"

#ifdef NOAVB_ENABLE_SIM_OTA

struct work_struct g_sim_work;
bool g_simulate_ota;
bool g_sim_done;
module_param_named(simulate_ota, g_simulate_ota, bool, 0444);
MODULE_PARM_DESC(simulate_ota, "run internal A->B OTA simulation after bdevs ready");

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

void sim_ota_work_fn(struct work_struct *work)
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
			pr_err("noavb_partition_redirect: SIM_OTA abl read failed\n");
			ret = -EIO;
			goto out;
		}
		memcpy(buf, orig, len);
		buf[0] ^= 0x5A;
		buf[len / 2] ^= 0x3C;
		buf[len - 1] ^= 0xA5;
		if (sim_bl_rw(0, 1, true, 0, buf, len) != (ssize_t)len) {
			pr_err("noavb_partition_redirect: SIM_OTA abl write failed\n");
			ret = -EIO;
			goto out;
		}
		finalize_all_pending();
		memset(cmp, 0, len);
		if (sim_bl_rw(0, 1, false, 0, cmp, len) != (ssize_t)len ||
		    memcmp(buf, cmp, len) != 0) {
			pr_err("noavb_partition_redirect: SIM_OTA abl_b logical readback mismatch\n");
			ret = -EIO;
			goto out;
		}
		if (phys_read(g_bl[0].bdev[1], 0, cmp, len) != 0 ||
		    memcmp(orig, cmp, len) != 0) {
			pr_err("noavb_partition_redirect: SIM_OTA abl_b physical restore mismatch\n");
			ret = -EIO;
			goto out;
		}
		pr_info("noavb_partition_redirect: SIM_OTA abl_b PASS\n");
	}

	/* 2. boot_b: read stock boot_a logical image, write boot_b, finalize, verify. */
	{
		loff_t pos;

		for (pos = 0; pos < BOOT_PART_SIZE; pos += HOUJI_IO_CHUNK) {
			size_t n = min_t(loff_t, BOOT_PART_SIZE - pos, HOUJI_IO_CHUNK);

			if (sim_boot_rw(0, false, pos, buf, n) != (ssize_t)n ||
			    sim_boot_rw(1, true, pos, buf, n) != (ssize_t)n) {
				pr_err("noavb_partition_redirect: SIM_OTA boot write failed pos=%lld\n", pos);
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
				pr_err("noavb_partition_redirect: SIM_OTA boot_b readback mismatch pos=%lld\n", pos);
				ret = -EIO;
				goto out;
			}
		}
		pr_info("noavb_partition_redirect: SIM_OTA boot_b PASS\n");
	}

	/* 3. Additional bootloader groups (if configured). */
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
			pr_err("noavb_partition_redirect: SIM_OTA %s read failed\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		memcpy(buf, orig, len);
		buf[0] ^= 0x5A;
		buf[len / 2] ^= 0x3C;
		buf[len - 1] ^= 0xA5;
		if (sim_bl_rw(group, 1, true, 0, buf, len) != (ssize_t)len) {
			pr_err("noavb_partition_redirect: SIM_OTA %s write failed\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		finalize_all_pending();
		memset(cmp, 0, len);
		if (sim_bl_rw(group, 1, false, 0, cmp, len) != (ssize_t)len ||
		    memcmp(buf, cmp, len) != 0) {
			pr_err("noavb_partition_redirect: SIM_OTA %s_b logical readback mismatch\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		if (phys_read(g_bl[group].bdev[1], 0, cmp, len) != 0 ||
		    memcmp(orig, cmp, len) != 0) {
			pr_err("noavb_partition_redirect: SIM_OTA %s_b physical restore mismatch\n", g_bl[group].name);
			ret = -EIO;
			goto out;
		}
		pr_info("noavb_partition_redirect: SIM_OTA %s_b PASS\n", g_bl[group].name);
	}

	pr_info("noavb_partition_redirect: SIM_OTA PASS\n");
out:
	if (ret)
		pr_err("noavb_partition_redirect: SIM_OTA FAIL ret=%d\n", ret);
	if (buf)
		vfree(buf);
	if (cmp)
		vfree(cmp);
	if (orig)
		vfree(orig);
	g_sim_done = true;
}

#endif
