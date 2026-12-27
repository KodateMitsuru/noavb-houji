// SPDX-License-Identifier: GPL-2.0
/*
 * noavb_partition_redirect - kernel-side OTA protection/mapping for Xiaomi 14 (houji)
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
 */

#include "noavb_houji_internal.h"
#include <linux/kobject.h>

struct boot_state g_boot[2];
struct bl_group g_bl[NOAVB_BL_COUNT] = {
	{
		.name = "abl",
		.path = { "/dev/block/by-name/abl_a", "/dev/block/by-name/abl_b" },
		.optional = false,
		.default_size = 307200,
	},
};

struct baseline_state g_baseline[2];

DEFINE_MUTEX(g_lock);
DEFINE_MUTEX(g_gpt_lock);
struct gendisk *g_lun4_disk;
struct lun4_virt_region g_lun4_vregs[LUN4_MAX_VREGS];

atomic_t g_dirty_count = ATOMIC_INIT(0);
atomic_t g_unsafe_count = ATOMIC_INIT(0);
atomic_t g_open_writes = ATOMIC_INIT(0);

struct delayed_work g_finalize_work;
struct delayed_work g_bdev_work;
bool g_bdevs_ready;
atomic_t g_bdev_tries = ATOMIC_INIT(0);

static bool g_boot_owned[2];
static bool g_bl_owned[MAX_BASELINE_IMAGES][2];
dev_t g_boot_dev[2];
dev_t g_bl_dev[MAX_BASELINE_IMAGES][2];

static struct block_device *open_bdev_dev(dev_t dev)
{
	struct block_device *bdev;

	if (!dev)
		return NULL;
	bdev = blkdev_get_by_dev(dev, FMODE_READ | FMODE_WRITE, NULL);
	if (IS_ERR(bdev)) {
		pr_debug("noavb_partition_redirect: blkdev_get_by_dev(%u:%u) failed: %ld\n",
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
void close_ota_bdevs(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(g_bl); i++) {
		for (int s = 0; s < 2; s++) {
			if (g_bl_owned[i][s]) {
				close_bdev(&g_bl[i].bdev[s]);
				g_bl_owned[i][s] = false;
			}
		}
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

int open_ota_bdevs(void)
{
	int ret = 0;

	if (READ_ONCE(g_bdevs_ready))
		return 0;
	mutex_lock(&g_lock);
	if (READ_ONCE(g_bdevs_ready)) {
		mutex_unlock(&g_lock);
		return 0;
	}

	for (int s = 0; s < 2; s++) {
		if (!g_boot[s].bdev) {
			g_boot[s].bdev = open_bdev_dev(READ_ONCE(g_boot_dev[s]));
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
				g_bl[i].bdev[s] = open_bdev_dev(READ_ONCE(g_bl_dev[i][s]));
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
	WRITE_ONCE(g_bdevs_ready, true);
	pr_info("noavb_partition_redirect: OTA block devices ready\n");
	mutex_unlock(&g_lock);
	return 0;

not_ready:
	close_ota_bdevs();
	mutex_unlock(&g_lock);
	return ret;
}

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
	if (ret && atomic_read(&g_bdev_tries) < 100) {
		atomic_inc(&g_bdev_tries);
		schedule_delayed_work(&g_bdev_work, msecs_to_jiffies(100));
	} else if (ret) {
		pr_warn("noavb_partition_redirect: OTA block devices still unavailable (%d)\n", ret);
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
	WRITE_ONCE(g_bdevs_ready, false);
	WRITE_ONCE(g_lun4_disk, NULL);
	memset(g_lun4_vregs, 0, sizeof(g_lun4_vregs));
	atomic_set(&g_bdev_tries, 0);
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

	ret = noavb_hooks_register();
	if (ret)
		return ret;
	atomic_set(&g_open_writes, 0);

	/* Module is loaded before first-stage init creates /dev/block/by-name.
	 * Defer OTA bdev opening; early vbmeta mapping is already active. */
	schedule_delayed_work(&g_bdev_work, msecs_to_jiffies(100));
	pr_info("noavb_partition_redirect: loaded early (xbmeta_a -> vbmeta_a, OTA bdevs deferred)\n");
	kobject_del(&THIS_MODULE->mkobj.kobj);
	return 0;
}

static void __exit noavb_houji_exit(void)
{
	noavb_hooks_unregister();
	cancel_delayed_work_sync(&g_bdev_work);
#ifdef NOAVB_ENABLE_SIM_OTA
	cancel_work_sync(&g_sim_work);
#endif
	cancel_delayed_work_sync(&g_finalize_work);
	mutex_lock(&g_lock);
	close_ota_bdevs();
	mutex_unlock(&g_lock);
	pr_info("noavb_partition_redirect: unloaded\n");
}

module_init(noavb_houji_init);
module_exit(noavb_houji_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("KodateMitsuru");
MODULE_DESCRIPTION("Houji OTA vbmeta/boot-trailing/ABL kernel guard");
MODULE_VERSION("0.1");
