// SPDX-License-Identifier: GPL-2.0
/*
 * Kprobe / kretprobe hooks for block I/O, reboot guard, and early uevent mapping.
 */

#include "noavb_houji_internal.h"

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
		pr_err("noavb_partition_redirect: blocking reboot with pending/unsafe OTA state (dirty=%d unsafe=%d)\n",
		       atomic_read(&g_dirty_count), atomic_read(&g_unsafe_count));
		regs->regs[0] = (unsigned long)(long)-EIO;
		regs->pc = regs->regs[30];
		return 1;
	}
	return 0;
}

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

	if (data->counted && regs_return_value(regs) != 0) {
		if (atomic_dec_if_positive(&g_open_writes) == 0 &&
		    atomic_read(&g_dirty_count) > 0) {
			mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(500));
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
	if (atomic_dec_if_positive(&g_open_writes) == 0 &&
	    atomic_read(&g_dirty_count) > 0) {
		mod_delayed_work(system_wq, &g_finalize_work, msecs_to_jiffies(500));
	}
	return 0;
}

/*
 * Android's first-stage init and libavb hardcode the top-level vbmeta
 * partition name "vbmeta" (=> vbmeta_a).  Stage 1 renamed the GPT entry to
 * xbmeta_a.  Rewrite the kernel partition metadata before FirstStageMount
 * regenerates uevents so the block layer natively exposes vbmeta_a.
 */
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
	if (found && !READ_ONCE(g_bdevs_ready)) {
		atomic_set(&g_bdev_tries, 0);
		mod_delayed_work(system_wq, &g_bdev_work, 0);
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
static struct kprobe g_kp_part_uevent = {
	.symbol_name = "part_uevent",
	.pre_handler = part_uevent_pre_handler,
};

static bool g_kp_part_uevent_reg;
static bool g_kp_write_reg;
static bool g_kp_read_reg;
static bool g_kp_reboot_reg;
static bool g_krp_open_reg;
static bool g_kp_close_reg;

int noavb_hooks_register(void)
{
	int ret;

	/* Must be registered before first-stage init regenerates uevents. */
	ret = register_kprobe(&g_kp_part_uevent);
	if (ret) {
		pr_err("noavb_partition_redirect: register part_uevent kprobe failed: %d\n", ret);
		return ret;
	}
	g_kp_part_uevent_reg = true;

	ret = register_kprobe(&g_kp_write);
	if (ret) {
		pr_err("noavb_partition_redirect: register blkdev_write_iter kprobe failed: %d\n", ret);
		goto err;
	}
	g_kp_write_reg = true;

	ret = register_kprobe(&g_kp_read);
	if (ret) {
		pr_err("noavb_partition_redirect: register blkdev_read_iter kprobe failed: %d\n", ret);
		goto err;
	}
	g_kp_read_reg = true;

	ret = register_kprobe(&g_kp_reboot);
	if (ret)
		pr_warn("noavb_partition_redirect: register reboot kprobe failed: %d (misc hook still active)\n", ret);
	else
		g_kp_reboot_reg = true;

	ret = register_kretprobe(&g_krp_open);
	if (ret) {
		pr_err("noavb_partition_redirect: register blkdev_open kretprobe failed: %d\n", ret);
		goto err;
	}
	g_krp_open_reg = true;

	ret = register_kprobe(&g_kp_close);
	if (ret) {
		pr_err("noavb_partition_redirect: register blkdev_close kprobe failed: %d\n", ret);
		goto err;
	}
	g_kp_close_reg = true;

	return 0;

err:
	noavb_hooks_unregister();
	return ret;
}

void noavb_hooks_unregister(void)
{
	if (g_kp_close_reg) {
		unregister_kprobe(&g_kp_close);
		g_kp_close_reg = false;
	}
	if (g_krp_open_reg) {
		unregister_kretprobe(&g_krp_open);
		g_krp_open_reg = false;
	}
	if (g_kp_reboot_reg) {
		unregister_kprobe(&g_kp_reboot);
		g_kp_reboot_reg = false;
	}
	if (g_kp_read_reg) {
		unregister_kprobe(&g_kp_read);
		g_kp_read_reg = false;
	}
	if (g_kp_write_reg) {
		unregister_kprobe(&g_kp_write);
		g_kp_write_reg = false;
	}
	if (g_kp_part_uevent_reg) {
		unregister_kprobe(&g_kp_part_uevent);
		g_kp_part_uevent_reg = false;
	}
}
