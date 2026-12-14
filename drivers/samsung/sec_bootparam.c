// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung boot parameters used by the imported gts4l drivers.
 *
 * Samsung's 4.4 kernel parsed these in init/main.c (is_boot_recovery) and
 * arch/arm64/kernel/setup.c (system_rev). Keep them in one place here.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/errno.h>

/* androidboot.boot_recovery=1 when booting into recovery */
unsigned int is_boot_recovery;
EXPORT_SYMBOL(is_boot_recovery);

static int __init sec_boot_recovery_setup(char *str)
{
	int temp = 0;

	if (get_option(&str, &temp)) {
		is_boot_recovery = temp;
		pr_info("%s: is_boot_recovery=%u\n", __func__, is_boot_recovery);
		return 0;
	}

	return -EINVAL;
}
early_param("androidboot.boot_recovery", sec_boot_recovery_setup);

/* androidboot.revision: board hardware revision */
unsigned int system_rev;
EXPORT_SYMBOL(system_rev);

static int __init sec_hw_rev_setup(char *p)
{
	system_rev = memparse(p, NULL);
	pr_info("%s: androidboot.revision=%x\n", __func__, system_rev);
	return 0;
}
early_param("androidboot.revision", sec_hw_rev_setup);
