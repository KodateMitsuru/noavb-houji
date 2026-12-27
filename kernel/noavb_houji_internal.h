/* SPDX-License-Identifier: GPL-2.0 */
/*
 * noavb_partition_redirect - internal shared definitions for Xiaomi 14 (houji)
 */

#ifndef _NOAVB_HOUJI_INTERNAL_H
#define _NOAVB_HOUJI_INTERNAL_H

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/bio.h>
#include <linux/uio.h>
#include <linux/kprobes.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/crc32.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/atomic.h>
#include <linux/ptrace.h>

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
#define NOAVB_BL_COUNT        1U

#define NOAVB_TRAILING_BOOT_MAGIC   0x54424150U /* on-disk 'PABT' ABI */
#define NOAVB_TRAILING_BOOT_VERSION 1U
#define NOAVB_TB_FLAG_AVB_STRIPPED  0x00000001U

#define HOUJI_IO_CHUNK (64U * 1024U)
#define HOUJI_SECTOR   512U
#define HOUJI_BLOCK    4096U

#define LUN4_VREG_BOOT 1U
#define LUN4_VREG_BL   2U
#define LUN4_MAX_VREGS (2 + MAX_BASELINE_IMAGES * 2)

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

struct lun4_virt_region {
	struct gendisk *disk;
	u64 start;
	u64 len;
	u8 kind;
	u8 idx;
	u8 slot;
	bool valid;
};

/* Global state defined in main.c */
extern struct boot_state g_boot[2];
extern struct bl_group g_bl[NOAVB_BL_COUNT];
extern struct baseline_state g_baseline[2];
extern struct mutex g_lock;
extern struct mutex g_gpt_lock;
extern struct gendisk *g_lun4_disk;
extern struct lun4_virt_region g_lun4_vregs[LUN4_MAX_VREGS];
extern atomic_t g_dirty_count;
extern atomic_t g_unsafe_count;
extern atomic_t g_open_writes;
extern struct delayed_work g_finalize_work;
extern struct delayed_work g_bdev_work;
extern bool g_bdevs_ready;
extern atomic_t g_bdev_tries;
extern dev_t g_boot_dev[2];
extern dev_t g_bl_dev[MAX_BASELINE_IMAGES][2];

/* main.c */
int open_ota_bdevs(void);
void close_ota_bdevs(void);

/* blk_io.c */
const char *bdev_name(struct block_device *bdev);
int slot_from_name(const char *name, const char *base);
bool is_boot_name(const char *name);
bool is_protected_write_name(const char *name);
bool is_protected_read_name(const char *name);
struct bl_group *bl_group_from_name(const char *name, int *slot);
int phys_read(struct block_device *bdev, loff_t off, void *buf, size_t len);
int phys_write(struct block_device *bdev, loff_t off, const void *buf, size_t len);
int flush_bdev(struct block_device *bdev);
int copy_bdev_range(struct block_device *src, loff_t src_off,
		    struct block_device *dst, loff_t dst_off, loff_t len);
ssize_t bdev_raw_write(struct block_device *bdev, struct kiocb *iocb,
		       struct iov_iter *from);
ssize_t bdev_raw_read(struct block_device *bdev, struct kiocb *iocb,
		      struct iov_iter *to);
u32 standard_crc32_update(u32 crc, const void *buf, size_t len);
u64 read_be64_local(const u8 *p);

/* boot_trailing.c */
int parse_boot_header_at(struct block_device *bdev, loff_t off,
			 u32 *out_version, u64 *out_end);
void load_meta_footer(int slot, struct block_device *bdev);
void clear_dirty_count(bool was_dirty);
void mark_unsafe(int slot);
void clear_unsafe(int slot);
int finalize_boot_locked(int slot);
int boot_write_chunk(int slot, struct block_device *bdev,
		     loff_t cur, const u8 *kbuf, size_t chunk);
int boot_read_chunk(int slot, struct block_device *bdev,
		    loff_t cur, u8 *kbuf, size_t chunk);
ssize_t boot_write(int slot, struct block_device *caller_bdev,
		   struct kiocb *iocb, struct iov_iter *from);
ssize_t boot_read(int slot, struct block_device *caller_bdev,
		  struct kiocb *iocb, struct iov_iter *to);

/* bl_baseline.c */
int baseline_save_dirty_locked(int slot);
void baseline_load(int slot);
int restore_bl_locked(int group_idx, int slot);
int finalize_all_pending(void);
void finalize_work_fn(struct work_struct *work);
int bl_write_chunk(struct bl_group *g, int slot,
		   struct block_device *bdev,
		   loff_t cur, const u8 *kbuf, size_t chunk);
int bl_read_chunk(struct bl_group *g, int slot,
		  struct block_device *bdev,
		  loff_t cur, u8 *kbuf, size_t chunk);
ssize_t bl_write(struct bl_group *g, int slot,
		 struct block_device *caller_bdev,
		 struct kiocb *iocb, struct iov_iter *from);
ssize_t bl_read(struct bl_group *g, int slot,
		struct block_device *caller_bdev,
		struct kiocb *iocb, struct iov_iter *to);

/* lun4_gpt.c */
bool is_lun4_virt_access(struct block_device *bdev, loff_t pos, size_t len);
void record_lun4_vreg(int vidx, struct block_device *bdev,
		      u8 kind, u8 idx, u8 slot);
noinline ssize_t hook_lun4_virt_read(struct kiocb *iocb, struct iov_iter *to);
noinline ssize_t hook_lun4_virt_write(struct kiocb *iocb, struct iov_iter *from);

/* hooks.c */
int noavb_hooks_register(void);
void noavb_hooks_unregister(void);

#ifdef NOAVB_ENABLE_SIM_OTA
extern struct work_struct g_sim_work;
extern bool g_simulate_ota;
extern bool g_sim_done;
void sim_ota_work_fn(struct work_struct *work);
#endif

#endif /* _NOAVB_HOUJI_INTERNAL_H */
