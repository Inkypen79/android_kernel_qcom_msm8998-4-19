/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Compatibility shim for the Android wakelock API removed after 4.9.
 *
 * Samsung drivers imported from the 4.4 kernel (touchscreen, e-pen, MUIC,
 * display) still use wake_lock_*(). Map those calls onto wakeup sources so
 * the drivers build unchanged. New code should use <linux/pm_wakeup.h>.
 */
#ifndef _LINUX_WAKELOCK_H
#define _LINUX_WAKELOCK_H

#include <linux/jiffies.h>
#include <linux/pm_wakeup.h>

enum {
	WAKE_LOCK_SUSPEND,
	WAKE_LOCK_TYPE_COUNT
};

struct wake_lock {
	struct wakeup_source *ws;
};

static inline void wake_lock_init(struct wake_lock *lock, int type,
				  const char *name)
{
	lock->ws = wakeup_source_register(NULL, name);
}

static inline void wake_lock_destroy(struct wake_lock *lock)
{
	wakeup_source_unregister(lock->ws);
	lock->ws = NULL;
}

static inline void wake_lock(struct wake_lock *lock)
{
	__pm_stay_awake(lock->ws);
}

static inline void wake_lock_timeout(struct wake_lock *lock, long timeout)
{
	__pm_wakeup_event(lock->ws, jiffies_to_msecs(timeout));
}

static inline void wake_unlock(struct wake_lock *lock)
{
	__pm_relax(lock->ws);
}

static inline int wake_lock_active(struct wake_lock *lock)
{
	return lock->ws ? lock->ws->active : 0;
}

#endif /* _LINUX_WAKELOCK_H */
