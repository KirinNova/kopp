// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lightweight, SELinux-Enforcing-safe kernel kmsg ring-buffer dumper for
 * Redmi K40 (alioth) ACK 6.18.
 *
 * Captures and freezes the early boot kmsg snapshot 8 seconds after boot via
 * delayed_work so async/deferred probes (msm_drm, dsi, panel, KernelSU,
 * alioth-init-wrap) are preserved even after dmesg wraps later in Android boot.
 */
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#define ALIOTH_DIAG_BUF_SZ (256 * 1024)

static char *alioth_diag_buf;
static size_t alioth_diag_len;
static bool alioth_diag_frozen;
static DEFINE_SPINLOCK(alioth_diag_lock);

static void alioth_diag_capture_kmsg(void)
{
	struct kmsg_dump_iter iter;
	size_t total = 0, len = 0;
	unsigned long flags;

	if (!alioth_diag_buf)
		return;

	spin_lock_irqsave(&alioth_diag_lock, flags);
	kmsg_dump_rewind(&iter);
	while (total + 512 < ALIOTH_DIAG_BUF_SZ &&
	       kmsg_dump_get_line(&iter, true, alioth_diag_buf + total,
				  ALIOTH_DIAG_BUF_SZ - total - 1, &len)) {
		total += len;
	}
	alioth_diag_buf[total] = '\0';
	smp_wmb();
	WRITE_ONCE(alioth_diag_len, total);
	spin_unlock_irqrestore(&alioth_diag_lock, flags);
}

static void alioth_diag_freeze_work_fn(struct work_struct *work)
{
	alioth_diag_capture_kmsg();
	smp_wmb();
	WRITE_ONCE(alioth_diag_frozen, true);
	pr_info("alioth-ack618: boot kmsg snapshot frozen (%zuB)\n",
		READ_ONCE(alioth_diag_len));
}

static DECLARE_DELAYED_WORK(alioth_diag_freeze_work, alioth_diag_freeze_work_fn);

static void alioth_diag_kmsg_dump(struct kmsg_dumper *dumper,
				  struct kmsg_dump_detail *detail)
{
	alioth_diag_capture_kmsg();
}

static struct kmsg_dumper alioth_diag_dumper = {
	.dump = alioth_diag_kmsg_dump,
};

static int alioth_diag_proc_show(struct seq_file *m, void *v)
{
	char *snap;
	size_t len;
	unsigned long flags;

	if (!alioth_diag_buf)
		return 0;

	if (!READ_ONCE(alioth_diag_frozen))
		alioth_diag_capture_kmsg();

	snap = vmalloc(ALIOTH_DIAG_BUF_SZ);
	if (!snap)
		return -ENOMEM;

	spin_lock_irqsave(&alioth_diag_lock, flags);
	len = min_t(size_t, READ_ONCE(alioth_diag_len), ALIOTH_DIAG_BUF_SZ - 1);
	if (len)
		memcpy(snap, alioth_diag_buf, len);
	spin_unlock_irqrestore(&alioth_diag_lock, flags);

	if (len)
		seq_write(m, snap, len);
	vfree(snap);
	return 0;
}

static int __init alioth_diag_kmsg_init(void)
{
	alioth_diag_buf = vzalloc(ALIOTH_DIAG_BUF_SZ);
	if (!alioth_diag_buf)
		return -ENOMEM;

	kmsg_dump_register(&alioth_diag_dumper);
	if (!proc_create_single("alioth_boot_kmsg", 0444, NULL, alioth_diag_proc_show))
		pr_warn("alioth-ack618: failed to create /proc/alioth_boot_kmsg\n");
	schedule_delayed_work(&alioth_diag_freeze_work, msecs_to_jiffies(8000));
	pr_info("alioth-ack618: diagnostic kmsg dumper ready (/proc/alioth_boot_kmsg, freeze=+8s)\n");
	return 0;
}
late_initcall(alioth_diag_kmsg_init);
