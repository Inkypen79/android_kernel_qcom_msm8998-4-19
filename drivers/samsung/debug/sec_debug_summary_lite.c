// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/samsung/debug/sec_debug_summary_lite.c
 *
 * Minimal Samsung debug summary for bring-up without the full sec_debug.
 *
 * Samsung's 4.4 kernel (sec_debug_summary.c) allocates SMEM item
 * SMEM_ID_VENDOR2 as a struct sec_debug_summary shared with the RPM, the
 * modem and the bootloader, fills in the physical addresses of each
 * subsystem's area, and writes four magic numbers. Samsung's modem
 * firmware records its crash details (type, task, file, line, message) in
 * its area, and the bootloader prints them on the next boot
 * ("smem_get_modem_addr: fail to get SMEM_ID_VENDOR2" when it's missing).
 *
 * This allocates the same structure with only the header and the
 * per-subsystem pointers filled in, and prints the modem's area when the
 * modem crashes (SUBSYS_SOC_RESET / SUBSYS_RAMDUMP_NOTIFICATION), so the
 * reason appears in the kernel log. All the AP-side debug data the full
 * driver adds (kallsyms, sched logs, ...) is left zero.
 */
#define pr_fmt(fmt) "sec_dbg_summary: " fmt

#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/notifier.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/types.h>
#include <soc/qcom/subsystem_notif.h>
#include <linux/qcom/sec_debug_summary.h>

/* SMEM item number from the 4.4 <soc/qcom/smem.h> enum */
#define SMEM_ID_VENDOR2		136

static struct sec_debug_summary *summary;

static u64 summary_pa(void *p)
{
	/* the 4.4 driver stores the low 32 bits of the physical address */
	return (u64)qcom_smem_virt_to_phys(p) & 0xffffffff;
}

static void print_field(const char *what, const char *s, size_t len)
{
	if (s[0])
		pr_err("modem %s: %.*s\n", what, (int)strnlen(s, len), s);
}

static int modem_notify(struct notifier_block *nb, unsigned long code,
			void *data)
{
	struct sec_debug_summary_data_modem *m;

	if (code != SUBSYS_SOC_RESET && code != SUBSYS_RAMDUMP_NOTIFICATION &&
	    code != SUBSYS_BEFORE_SHUTDOWN)
		return NOTIFY_DONE;

	if (!summary)
		return NOTIFY_DONE;

	m = &summary->priv.modem;
	pr_err("modem summary (code %lu): magic %#x\n", code, m->magic);
	print_field("name", m->name, sizeof(m->name));
	print_field("state", m->state, sizeof(m->state));
	print_field("excp type", m->excp.type, sizeof(m->excp.type));
	print_field("excp task", m->excp.task, sizeof(m->excp.task));
	if (m->excp.file[0])
		pr_err("modem excp at: %.*s:%d\n",
		       (int)strnlen(m->excp.file, sizeof(m->excp.file)),
		       m->excp.file, m->excp.line);
	print_field("excp msg", m->excp.msg, sizeof(m->excp.msg));
	return NOTIFY_DONE;
}

static struct notifier_block modem_nb = {
	.notifier_call = modem_notify,
};

static int __init sec_debug_summary_lite_init(void)
{
	struct sec_debug_summary_data_apss *apss;
	size_t size;
	void *p;
	int ret;

	ret = qcom_smem_alloc(QCOM_SMEM_HOST_ANY, SMEM_ID_VENDOR2,
			      sizeof(*summary));
	if (ret && ret != -EEXIST) {
		pr_err("can't allocate SMEM_ID_VENDOR2: %d\n", ret);
		return ret;
	}

	p = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_ID_VENDOR2, &size);
	if (IS_ERR(p)) {
		pr_err("can't get SMEM_ID_VENDOR2: %ld\n", PTR_ERR(p));
		return PTR_ERR(p);
	}
	if (size < sizeof(*summary)) {
		pr_err("SMEM_ID_VENDOR2 is %zu bytes, need %zu\n", size,
		       sizeof(*summary));
		return -EINVAL;
	}

	summary = p;
	memset(summary, 0, sizeof(*summary));

	summary->_apss = summary_pa(&summary->priv.apss);
	summary->_rpm = summary_pa(&summary->priv.rpm);
	summary->_modem = summary_pa(&summary->priv.modem);
	summary->_dsps = summary_pa(&summary->priv.dsps);

	apss = &summary->priv.apss;
	strscpy(apss->name, "APSS", sizeof(apss->name));
	strscpy(apss->state, "Init", sizeof(apss->state));
	apss->nr_cpus = CONFIG_NR_CPUS;

	/* magic last, as in the 4.4 driver, so readers see complete data */
	wmb();
	summary->magic[0] = SEC_DEBUG_SUMMARY_MAGIC0;
	summary->magic[1] = SEC_DEBUG_SUMMARY_MAGIC1;
	summary->magic[2] = SEC_DEBUG_SUMMARY_MAGIC2;
	summary->magic[3] = SEC_DEBUG_SUMMARY_MAGIC3;
	wmb();

	if (IS_ERR_OR_NULL(subsys_notif_register_notifier("modem", &modem_nb)))
		pr_warn("can't register for modem notifications\n");

	pr_info("SMEM_ID_VENDOR2: %zu bytes, modem area at %#llx\n",
		sizeof(*summary), summary->_modem);
	return 0;
}
/*
 * SMEM is a platform driver and may still be deferring at device_initcall;
 * the modem is only booted later, from userspace.
 */
late_initcall(sec_debug_summary_lite_init);
