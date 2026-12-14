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
 *
 * The console is registered at core_initcall_sync. To also capture a hang
 * before that, boot with earlycon=seclog,<phys> (the sec_log address, e.g.
 * earlycon=seclog,0x85200000): an early console then writes into the first
 * 256 KiB of the same buffer from setup_arch() on, linearly (no wrap, so
 * readers using the full ring size see a normal log). The main console
 * continues from the same index; the boot console is dropped on handover.
 *
 * The bootloader only saves the buffer to reset_klog after an abnormal
 * reset (not after a manual key reset), and it writes its own log into
 * the region on every boot. For hangs, earlycon=ramoops,<console zone>
 * (0x84f40000 on gts4l) instead writes the early log into the pstore
 * ramoops console zone in persistent_ram format, so the next kernel (a 4.4
 * recovery) shows it as /sys/fs/pstore/console-ramoops after any reset
 * that keeps RAM, without the bootloader's help. Once this kernel's
 * ramoops driver probes it takes the zone over (pstore console).
 */
#define pr_fmt(fmt) "sec_log_buf: " fmt

#include <linux/console.h>
#include <linux/serial_core.h>
#include <asm/early_ioremap.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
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

#ifdef CONFIG_SERIAL_EARLYCON
static struct sec_log_buf __iomem *early_buf;
static unsigned long early_map_size;
static u32 early_buf_size;
static bool early_used;
static bool main_live;		/* protected by sec_log_lock */

static void sec_log_early_write(struct console *con, const char *s,
				unsigned int count)
{
	unsigned long flags;
	u32 idx, i;

	raw_spin_lock_irqsave(&sec_log_lock, flags);
	if (main_live)
		goto out;
	idx = readl_relaxed(&early_buf->idx);
	/* linear only: stop at the end of the early mapping */
	for (i = 0; i < count && idx < early_buf_size; i++)
		writeb_relaxed(s[i], &early_buf->buf[idx++]);
	writel_relaxed(idx, &early_buf->idx);
out:
	raw_spin_unlock_irqrestore(&sec_log_lock, flags);
}

static int __init sec_log_early_setup(struct earlycon_device *dev,
				      const char *opt)
{
	phys_addr_t pa = dev->port.mapbase;

	if (!pa)
		return -ENODEV;

	/* early_ioremap() maps at most 256 KiB, page offset included */
	early_map_size = SZ_256K - offset_in_page(pa);
	early_buf = early_ioremap(pa, early_map_size);
	if (!early_buf)
		return -ENOMEM;
	early_buf_size = early_map_size - offsetof(struct sec_log_buf, buf);

	/* new log for this boot (the previous one is lost) */
	writel_relaxed(0, &early_buf->idx);
	writel_relaxed(SEC_LOG_MAGIC, &early_buf->magic);
	early_used = true;

	dev->con->write = sec_log_early_write;
	return 0;
}
EARLYCON_DECLARE(seclog, sec_log_early_setup);

/*
 * earlycon=ramoops,<phys>: early log in the ramoops console zone.
 * Layout (fs/pstore/ram_core.c, same in 4.4 and 4.19): u32 sig
 * (PERSISTENT_RAM_SIG ^ 0 for the console zone), u32 start, u32 size,
 * then a ring of (zone size - 12) bytes; no ECC on this board.
 * gts4l: ramoops@84f00000, 1 MiB, record/console/ftrace/pmsg 256 KiB each,
 * zones dump|console|ftrace|pmsg -> console zone at 0x84f40000, 256 KiB.
 */
#define PERSISTENT_RAM_SIG	0x43474244	/* "DBGC" */

struct prz_buf {
	u32 sig;
	u32 start;
	u32 size;
	u8 data[];
};

static struct prz_buf __iomem *early_prz;
static unsigned long early_prz_map_size;
static u32 early_prz_size;
static bool early_stop;		/* protected by sec_log_lock */

static void sec_log_ramoops_write(struct console *con, const char *s,
				  unsigned int count)
{
	unsigned long flags;
	u32 start, size, i;

	raw_spin_lock_irqsave(&sec_log_lock, flags);
	if (early_stop)
		goto out;
	start = readl_relaxed(&early_prz->start);
	size = readl_relaxed(&early_prz->size);
	for (i = 0; i < count; i++) {
		writeb_relaxed(s[i], &early_prz->data[start]);
		if (++start == early_prz_size)
			start = 0;
	}
	size = min(size + count, early_prz_size);
	writel_relaxed(start, &early_prz->start);
	writel_relaxed(size, &early_prz->size);
out:
	raw_spin_unlock_irqrestore(&sec_log_lock, flags);
}

static int __init sec_log_ramoops_setup(struct earlycon_device *dev,
					const char *opt)
{
	phys_addr_t pa = dev->port.mapbase;

	if (!pa)
		return -ENODEV;

	early_prz_map_size = SZ_256K - offset_in_page(pa);
	early_prz = early_ioremap(pa, early_prz_map_size);
	if (!early_prz)
		return -ENOMEM;
	early_prz_size = early_prz_map_size - offsetof(struct prz_buf, data);

	writel_relaxed(0, &early_prz->start);
	writel_relaxed(0, &early_prz->size);
	writel_relaxed(PERSISTENT_RAM_SIG, &early_prz->sig);

	dev->con->write = sec_log_ramoops_write;
	return 0;
}
EARLYCON_DECLARE(ramoops, sec_log_ramoops_setup);

/*
 * Stop the ramoops early console before this kernel's ramoops driver takes
 * the zone over, whether or not the sec_log console is registered.
 */
static void __init sec_log_ramoops_stop(void)
{
	unsigned long flags;

	if (!early_prz)
		return;

	raw_spin_lock_irqsave(&sec_log_lock, flags);
	early_stop = true;
	raw_spin_unlock_irqrestore(&sec_log_lock, flags);

	early_iounmap(early_prz, early_prz_map_size);
	early_prz = NULL;
}

/* hand over from the early console: called with the full buffer mapped */
static bool __init sec_log_early_handover(void)
{
	unsigned long flags;

	if (!early_used)
		return false;

	raw_spin_lock_irqsave(&sec_log_lock, flags);
	main_live = true;
	raw_spin_unlock_irqrestore(&sec_log_lock, flags);

	early_iounmap(early_buf, early_map_size);
	early_buf = NULL;
	return true;
}
#else
static inline bool sec_log_early_handover(void) { return false; }
static inline void sec_log_ramoops_stop(void) { }
#endif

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
	sec_log_ramoops_stop();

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

	if (sec_log_early_handover()) {
		/* the early console started this boot's log; continue it */
	} else if (readl_relaxed(&s_log_buf->magic) != SEC_LOG_MAGIC) {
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
