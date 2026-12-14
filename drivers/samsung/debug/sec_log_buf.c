// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/samsung/debug/sec_log_buf.c
 *
 * Samsung "sec_log" RAM log buffer for the Galaxy Tab S4 (MSM8998).
 *
 * Based on Samsung's drivers/samsung/debug/sec_log_buf.c (console based,
 * no printk changes), but using the buffer layout the T835 bootloader and
 * its 4.4 kernel (kernel/printk/printk.c, CONFIG_SEC_DEBUG) use:
 *
 *   sec_log=<size>@<phys> on the command line (from the bootloader)
 *   +0x0  unused
 *   +0x4  magic "LOGM" (0x4d474f4c)
 *   +0x8  u32 running write index
 *   +0xc  text ring of (size - 0xc) bytes, dmesg formatted
 *
 * The newer Samsung struct (boot_cnt/magic/idx/prev_idx, text at +0x10)
 * does not match this bootloader.
 *
 * After an abnormal reset the bootloader saves the ring to the "debug"
 * partition; a 4.4 kernel (e.g. recovery) shows it as /proc/reset_klog,
 * and as /proc/last_kmsg straight from RAM after a warm reset. This kernel
 * provides /proc/last_kmsg for the previous boot as well.
 *
 * The region is mapped uncached so that nothing is left in the CPU caches
 * when the board resets, and it must be a no-map reservation (arm64 can't
 * ioremap RAM in the linear map); on this board that's sec_debug_region.
 */
#define pr_fmt(fmt) "sec_log_buf: " fmt

#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#define SEC_LOG_MAGIC		0x4d474f4c	/* "LOGM" */

struct sec_log_buf {
	u32 reserved;
	u32 magic;
	u32 idx;
	char buf[];
};

static phys_addr_t sec_log_paddr __initdata;
static size_t sec_log_size __initdata;

static struct sec_log_buf __iomem *s_log_buf;
static u32 sec_log_buf_size __read_mostly;
static DEFINE_RAW_SPINLOCK(sec_log_lock);

unsigned int get_sec_log_idx(void)
{
	return s_log_buf ? readl_relaxed(&s_log_buf->idx) : 0;
}
EXPORT_SYMBOL(get_sec_log_idx);

static int __init sec_log_setup(char *str)
{
	unsigned long long size, base;

	size = memparse(str, &str);
	if (!size || *str != '@' || kstrtoull(str + 1, 0, &base))
		goto err;
	if (size <= offsetof(struct sec_log_buf, buf) || size > SZ_256M)
		goto err;

	sec_log_paddr = base;
	sec_log_size = size;
	return 0;
err:
	pr_err("ignoring bad sec_log=\n");
	return 0;
}
early_param("sec_log", sec_log_setup);

/* console write: may be called from any context, including NMI-safe flush */
static void sec_log_buf_write(struct console *con, const char *s,
			      unsigned int count)
{
	unsigned long flags;
	u32 idx, i;

	raw_spin_lock_irqsave(&sec_log_lock, flags);
	idx = readl_relaxed(&s_log_buf->idx);
	/* byte stores: the region is device memory */
	for (i = 0; i < count; i++)
		writeb_relaxed(s[i], &s_log_buf->buf[idx++ % sec_log_buf_size]);
	writel_relaxed(idx, &s_log_buf->idx);
	raw_spin_unlock_irqrestore(&sec_log_lock, flags);
}

static struct console sec_log_console = {
	.name	= "sec_log_buf",
	.write	= sec_log_buf_write,
	/* CON_PRINTBUFFER replays everything logged before registration */
	.flags	= CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME,
	.index	= -1,
};

#ifdef CONFIG_SEC_LOG_LAST_KMSG
static char *last_log_buf;
static size_t last_log_buf_size;

/* copy the previous boot's ring out before this boot starts writing */
static void __init sec_last_kmsg_save(void)
{
	u32 idx = readl_relaxed(&s_log_buf->idx);
	u32 head, i;

	last_log_buf_size = min(idx, sec_log_buf_size);
	if (!last_log_buf_size)
		return;

	last_log_buf = vmalloc(last_log_buf_size);
	if (!last_log_buf) {
		last_log_buf_size = 0;
		return;
	}

	head = idx - last_log_buf_size;
	for (i = 0; i < last_log_buf_size; i++)
		last_log_buf[i] = readb_relaxed(
			&s_log_buf->buf[(head + i) % sec_log_buf_size]);
}

static ssize_t sec_last_kmsg_read(struct file *file, char __user *buf,
				  size_t len, loff_t *offset)
{
	return simple_read_from_buffer(buf, len, offset, last_log_buf,
				       last_log_buf_size);
}

static const struct file_operations sec_last_kmsg_fops = {
	.owner	= THIS_MODULE,
	.read	= sec_last_kmsg_read,
	.llseek	= default_llseek,
};

static int __init sec_last_kmsg_init(void)
{
	struct proc_dir_entry *entry;

	if (!last_log_buf)
		return 0;

	entry = proc_create("last_kmsg", 0444, NULL, &sec_last_kmsg_fops);
	if (!entry)
		return -ENOMEM;
	proc_set_size(entry, last_log_buf_size);
	return 0;
}
late_initcall(sec_last_kmsg_init);
#else
static inline void sec_last_kmsg_save(void) { }
#endif

static int __init sec_log_buf_init(void)
{
	if (!sec_log_paddr) {
		pr_info("no sec_log= from the bootloader\n");
		return 0;
	}

	s_log_buf = ioremap(sec_log_paddr, sec_log_size);
	if (!s_log_buf) {
		pr_err("can't map %zu bytes at %pa (not a no-map region?)\n",
		       sec_log_size, &sec_log_paddr);
		return -ENOMEM;
	}
	sec_log_buf_size = sec_log_size - offsetof(struct sec_log_buf, buf);

	if (readl_relaxed(&s_log_buf->magic) != SEC_LOG_MAGIC) {
		writel_relaxed(0, &s_log_buf->idx);
		writel_relaxed(SEC_LOG_MAGIC, &s_log_buf->magic);
	} else {
		sec_last_kmsg_save();
	}

	register_console(&sec_log_console);
	pr_info("logging to %zu bytes at %pa\n", sec_log_size,
		&sec_log_paddr);
	return 0;
}
/* early, so a crash during driver probing is captured */
core_initcall_sync(sec_log_buf_init);
