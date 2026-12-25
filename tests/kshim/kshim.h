/* Just enough kernel to run dkms/nct6687_vrm.inc.c in userspace.
 *
 * One thread, one virtual clock (sim_ns). Port I/O, udelay and usleep_range
 * move the clock; nothing really sleeps, so a minute of driver time takes
 * milliseconds. While the driver sleeps, kshim_sleep_hook lets the harness
 * deliver sysfs reads, which is what happens on a real machine: reads never
 * wait for the refresh.
 *
 * The locks check what lockdep would: no recursive mutex, no sleep under a
 * spinlock, and session_lock before EC_io_lock.
 */
#ifndef KSHIM_H
#define KSHIM_H

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef unsigned short umode_t;
typedef s64 ktime_t;

#define KSHIM_BUG(...) \
	do { \
		fprintf(stderr, "kshim: " __VA_ARGS__); \
		fprintf(stderr, " (%s:%d)\n", __FILE__, __LINE__); \
		abort(); \
	} while (0)

/* ---- clock ---- */
#define HZ 1000
#define SIM_START_MS 100000ULL
static u64 sim_ns = SIM_START_MS * 1000000ULL;
#define jiffies ((unsigned long)(sim_ns / 1000000ULL))
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define jiffies_to_msecs(j) ((unsigned)(j))
static inline ktime_t ktime_get(void) { return (ktime_t)sim_ns; }
static inline u64 ktime_get_ns(void) { return sim_ns; }
#define ktime_to_ms(kt) ((s64)(kt) / 1000000)
#define ns_to_ktime(ns) ((ktime_t)(ns))
#define ktime_ms_delta(a, b) (((s64)(a) - (s64)(b)) / 1000000)

/* ---- memory order: one thread, so only the types matter ---- */
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
#define xchg(p, v) ({ __typeof__(*(p)) old_ = *(p); *(p) = (v); old_; })
#define max(a, b) ((a) > (b) ? (a) : (b))
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, t, m) ((t*)((char*)(p) - offsetof(t, m)))

/* ---- locks ---- */
struct mutex {
	const char* name;
	bool held;
};
typedef struct {
	bool held;
} spinlock_t;
#define DEFINE_MUTEX(m) struct mutex m = { #m, false }
#define DEFINE_SPINLOCK(l) spinlock_t l
static int kshim_spin_depth;
static struct mutex* kshim_ec_lock; /* the harness points this at EC_io_lock */
static u64 kshim_ec_since, kshim_ec_held_max;

static inline void mutex_lock(struct mutex* m)
{
	if (kshim_spin_depth)
		KSHIM_BUG("mutex_lock(%s) under a spinlock", m->name);
	if (m->held)
		KSHIM_BUG("deadlock on %s", m->name);
	if (kshim_ec_lock && m != kshim_ec_lock && kshim_ec_lock->held)
		KSHIM_BUG("%s taken inside EC_io_lock", m->name);
	m->held = true;
	if (m == kshim_ec_lock)
		kshim_ec_since = sim_ns;
}
static inline bool mutex_trylock(struct mutex* m)
{
	if (m->held)
		return false;
	mutex_lock(m);
	return true;
}
static inline void mutex_unlock(struct mutex* m)
{
	if (!m->held)
		KSHIM_BUG("unlock of a free %s", m->name);
	if (m == kshim_ec_lock && sim_ns - kshim_ec_since > kshim_ec_held_max)
		kshim_ec_held_max = sim_ns - kshim_ec_since;
	m->held = false;
}
static inline void spin_lock(spinlock_t* l)
{
	if (l->held)
		KSHIM_BUG("recursive spinlock");
	l->held = true;
	kshim_spin_depth++;
}
static inline void spin_unlock(spinlock_t* l)
{
	l->held = false;
	kshim_spin_depth--;
}

/* ---- delays ---- */
static void (*kshim_sleep_hook)(u64 until_ns);
static inline void udelay(unsigned long us) { sim_ns += us * 1000ULL; }
static inline void usleep_range(unsigned long min_us, unsigned long max_us)
{
	u64 until = sim_ns + max_us * 1000ULL; /* the kernel sleeps to the top */

	(void)min_us;
	if (kshim_spin_depth)
		KSHIM_BUG("usleep_range under a spinlock");
	if (kshim_sleep_hook)
		kshim_sleep_hook(until);
	if (sim_ns < until)
		sim_ns = until;
}

/* ---- port I/O: the harness owns the fake EC ---- */
static u8 kshim_in(u16 port);
static void kshim_out(u8 val, u16 port);
#define KSHIM_PORT_NS 700ULL
static inline void outb(u8 v, u16 p) { sim_ns += KSHIM_PORT_NS; kshim_out(v, p); }
static inline u8 inb(u16 p) { sim_ns += KSHIM_PORT_NS; return kshim_in(p); }
static inline void outb_p(u8 v, u16 p) { sim_ns += KSHIM_PORT_NS; outb(v, p); }
static inline u8 inb_p(u16 p) { sim_ns += KSHIM_PORT_NS; return inb(p); }

/* ---- workqueues: queued here, run by the harness loop ---- */
struct work_struct {
	void (*func)(struct work_struct*);
	bool pending;
	bool running;
};
struct timer_list {
	unsigned long expires;
};
struct delayed_work {
	struct work_struct work;
	struct timer_list timer;
	bool timer_armed;
};
struct workqueue_struct {
	int unused;
};
static struct workqueue_struct* system_highpri_wq __attribute__((unused));
#define DECLARE_WORK(n, f) struct work_struct n = { .func = (f) }
#define DECLARE_DELAYED_WORK(n, f) struct delayed_work n = { .work = { .func = (f) } }
static unsigned kshim_queued; /* schedule_work calls that queued something */
static inline bool schedule_work(struct work_struct* w)
{
	if (w->pending)
		return false;
	w->pending = true;
	kshim_queued++;
	return true;
}
static inline bool mod_delayed_work(struct workqueue_struct* wq, struct delayed_work* d,
	unsigned long delay)
{
	bool was = d->work.pending;

	(void)wq;
	d->work.pending = true; /* as in the kernel: set while the timer runs */
	d->timer.expires = jiffies + delay;
	d->timer_armed = true;
	return was;
}
#define WORK_BUSY_PENDING 1
#define WORK_BUSY_RUNNING 2
static inline unsigned work_busy(struct work_struct* w)
{
	return (w->pending ? WORK_BUSY_PENDING : 0) | (w->running ? WORK_BUSY_RUNNING : 0);
}
#define delayed_work_pending(d) ((d)->work.pending)
static inline bool cancel_work_sync(struct work_struct* w)
{
	bool was = w->pending;

	w->pending = false;
	return was;
}
static inline bool cancel_delayed_work_sync(struct delayed_work* d)
{
	d->timer_armed = false;
	return cancel_work_sync(&d->work);
}

/* ---- logging ---- */
static unsigned kshim_log_lines;
static char kshim_last_log[256];
static inline __attribute__((format(printf, 1, 2))) void kshim_log(const char* fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(kshim_last_log, sizeof(kshim_last_log), fmt, ap);
	va_end(ap);
	kshim_log_lines++;
}
#define pr_info kshim_log
#define pr_warn kshim_log
#define pr_warn_ratelimited kshim_log

/* ---- module, DMI, device, sysfs ---- */
#define module_param(n, t, p) struct kshim_unused_##n
#define MODULE_PARM_DESC(n, d) struct kshim_unused_desc_##n
#define DMI_BOARD_VENDOR 0
#define DMI_BOARD_NAME 1
#define DMI_MATCH(s, v) { s, v }
struct dmi_system_id {
	struct {
		int slot;
		const char* val;
	} matches[2];
};
static bool kshim_dmi_hit;
static inline const struct dmi_system_id* dmi_first_match(const struct dmi_system_id* t)
{
	return kshim_dmi_hit ? t : NULL;
}

enum hwmon_sensor_types {
	hwmon_chip,
	hwmon_temp,
	hwmon_in,
	hwmon_curr,
	hwmon_power,
	hwmon_energy,
	hwmon_humidity,
	hwmon_fan,
	hwmon_pwm,
};

struct kobject {
	int unused;
};
struct device {
	struct kobject kobj;
	void* drvdata;
};
#define dev_get_drvdata(d) ((d)->drvdata)
#define kobj_to_dev(k) container_of(k, struct device, kobj)
static void (*kshim_devm_action)(void*);
static int kshim_devm_rc;
static inline int devm_add_action_or_reset(struct device* dev, void (*fn)(void*), void* arg)
{
	(void)dev;
	if (kshim_devm_rc) {
		fn(arg);
		return kshim_devm_rc;
	}
	kshim_devm_action = fn;
	return 0;
}

struct attribute {
	const char* name;
	umode_t mode;
};
struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device*, struct device_attribute*, char*);
	void* store;
};
struct attribute_group {
	struct attribute** attrs;
	umode_t (*is_visible)(struct kobject*, struct attribute*, int);
};
struct sensor_device_attribute_2 {
	struct device_attribute dev_attr;
	u8 index;
	u8 nr;
};
#define to_sensor_dev_attr_2(a) container_of(a, struct sensor_device_attribute_2, dev_attr)
#define SENSOR_DEVICE_ATTR_2(n, m, s, st, nr_, idx_) \
	struct sensor_device_attribute_2 sensor_dev_attr_##n = { \
		.dev_attr = { { #n, m }, s, st }, .index = idx_, .nr = nr_ }
#define PAGE_SIZE 4096
static inline __attribute__((format(printf, 2, 3))) int sysfs_emit(char* buf, const char* fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, PAGE_SIZE, fmt, ap);
	va_end(ap);
	return n;
}

#endif
