/* SPDX-License-Identifier: GPL-2.0 */
/*
 * include/linux/sec_class.h
 *
 * Copyright (c) 2011 Samsung Electronics
 */
#ifndef __SEC_CLASS_H__
#define __SEC_CLASS_H__

#include <linux/device.h>

/* /sys/class/sec. Older drivers use it directly with device_create(). */
extern struct class *sec_class;

/* /sys/class/sec/sec_key, where the hall sensor drivers add attributes */
extern struct device *sec_key;

/* Newer API: devices get a unique devt from sec_class itself */
struct device *___sec_device_create(void *drvdata, const char *fmt);
#define sec_device_create(drvdata, fmt) ___sec_device_create(drvdata, fmt)
void sec_device_destroy(dev_t devt);
struct device *sec_dev_get_by_name(char *name);

#endif /* __SEC_CLASS_H__ */
