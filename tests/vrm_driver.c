/* The real dkms/nct6687_vrm.inc.c, run against a fake EC and a virtual clock.
 *
 *   cc -Wall -Werror -Wno-unused-function -Itests/kshim -o vrm_driver tests/vrm_driver.c
 *   vrm_driver [options] run MS WARM_MS KIND:PERIOD_MS:START_MS[:STOP_MS]...
 *   vrm_driver [options] suspend | teardown | attrs | hidden
 * Options: --vrm=0  --gt  --ec08  --mux-keep  --fast=BITS  --word=CMD:RAW  --fail=FROM_MS:TO_MS
 *   --jitter=MS   each read comes up to MS late (timer slack, a busy CPU)
 *   --latency=MS  each worker starts up to MS late
 *   --chaos=N:TO_MS  until TO_MS, N in 1000 transactions go wrong: a nonzero
 *                 status, a START that hangs for 30-250 ms, or a PAGE write
 *                 that reports success and does nothing
 *   --seed=N      for the three above
 *   --open=live|latched|done|blocks  what 0x60 does while the window stays open:
 *                 follows the START bit (default); keeps what was written; reads
 *                 as finished at once; stops the EC from working at all
 *   --hidden      readers leave out the channels the owner's sensors.d hides
 *   --word-us=MIN:MAX  how long a word takes (default 4400)
 *   --ramp        every word of a sample is that sample's number, so values
 *                 taken from two samples show
 *   --gt-off      every PAGE 1 word is 0, an iGPU that is powered down
 *   --stuck=FROM_MS:TO_MS  the page port never reads back idle
 * Times are from probe. The WARM_MS before the counters start is for lock-in.
 *
 * tests/test_vrm_driver.py asserts on the key=value output. What the other
 * harnesses cannot see lives here: when a read queues work, when the timer
 * fires, how old the value a reader gets is, and what suspend leaves behind.
 *
 * Reader kinds: c = vrm_cpu only (a HUD), f = every stock and VRM channel
 * (sensors, hwinfo), s = stock channels only (a fan daemon).
 */
#include "kshim/kshim.h"

/* ---- what the spliced nct6687.c provides ---- */
#define EC_SPACE_PAGE_REGISTER_OFFSET 4
#define EC_SPACE_INDEX_REGISTER_OFFSET 5
#define EC_SPACE_DATA_REGISTER_OFFSET 6
#define NCT6687_REG_TEMP(x) (0x100 + (x) * 2)
#define NCT6687_TEMP_ENABLED(x) ((0x7f >> (x)) & 1)
#define NUM_TEMP 7
#define NUM_VOLT 14
#define NUM_FAN 8

struct nct6687_data {
	int addr;
	struct mutex update_lock;
	struct mutex EC_io_lock;
	bool valid;
	unsigned long last_updated;
	int temperature[NUM_TEMP];
#include "../dkms/nct6687_vrm_data.h"
};

static const char* const nct6687_temp_label[NUM_TEMP] = {
	"CPU", "System", "VRM MOS", "PCH", "CPU Socket", "PCIe x1", "M2_1",
};
static int vrm_fast;
/* Virtual ms at which the values the stock channels show were read. */
static unsigned long stock_stamp_ms;
static unsigned stock_scans;

static unsigned long now_ms(void)
{
	return (unsigned long)(sim_ns / 1000000ULL);
}

static u16 ec_read_nolock(struct nct6687_data* data, u16 reg)
{
	outb(0xff, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb(reg >> 8, data->addr + EC_SPACE_PAGE_REGISTER_OFFSET);
	outb(reg & 0xff, data->addr + EC_SPACE_INDEX_REGISTER_OFFSET);
	return inb(data->addr + EC_SPACE_DATA_REGISTER_OFFSET);
}

static void nct6687_read_pair(struct nct6687_data* data, u16 reg, u16* first, u16* second)
{
	mutex_lock(&data->EC_io_lock);
	*first = ec_read_nolock(data, reg);
	*second = ec_read_nolock(data, reg + 1);
	mutex_unlock(&data->EC_io_lock);
}

static bool nct6687_channel_wanted(struct nct6687_data* data, enum hwmon_sensor_types type,
	int channel);

/* When each channel's value was read: [type][channel]. */
static unsigned long chan_stamp_ms[hwmon_pwm + 1][NUM_VOLT];

static void stock_read(struct nct6687_data* data, enum hwmon_sensor_types type, int n, u16 reg)
{
	u16 a, b;
	int i;

	for (i = 0; i < n; i++) {
		if (!nct6687_channel_wanted(data, type, i))
			continue;
		if (type == hwmon_pwm) {
			mutex_lock(&data->EC_io_lock);
			ec_read_nolock(data, reg);
			mutex_unlock(&data->EC_io_lock);
		} else {
			nct6687_read_pair(data, reg + i * 2, &a, &b);
		}
		if (type == hwmon_temp)
			data->temperature[i] = a * 1000 + (b >> 7) * 500;
		chan_stamp_ms[type][i] = now_ms();
	}
}

static void nct6687_update_voltage(struct nct6687_data* data)
{
	/* A read of one channel is not a scan. */
	if (nct6687_channel_wanted(data, hwmon_temp, 2)) {
		stock_scans++;
		stock_stamp_ms = now_ms();
	}
	stock_read(data, hwmon_in, NUM_VOLT, 0x120);
}

static void nct6687_update_temperatures(struct nct6687_data* data)
{
	stock_read(data, hwmon_temp, NUM_TEMP, NCT6687_REG_TEMP(0));
}

static void nct6687_update_fans(struct nct6687_data* data)
{
	stock_read(data, hwmon_fan, NUM_FAN, 0x140);
	mutex_lock(&data->EC_io_lock);
	ec_read_nolock(data, 0xa00);
	mutex_unlock(&data->EC_io_lock);
	stock_read(data, hwmon_pwm, NUM_FAN, 0x160);
}

static void nct6687_update_vrm(struct nct6687_data* data);

#include "../dkms/nct6687_vrm.inc.c"

static struct nct6687_data* nct6687_update_device(struct device* dev)
{
	struct nct6687_data* data = dev_get_drvdata(dev);

	nct6687_update_vrm(data);
	return data;
}

/* xorshift: the same numbers on every machine. */
/* --late-once=AT:MS: the first worker after AT starts MS late. */
static unsigned long sim_late_at = ~0UL, sim_late_ms;
static u32 sim_seed = 1, sim_jitter_ms, sim_latency_ms, sim_chaos;
static unsigned long sim_chaos_to;

static u32 rnd(u32 n)
{
	sim_seed ^= sim_seed << 13;
	sim_seed ^= sim_seed >> 17;
	sim_seed ^= sim_seed << 5;
	return sim_seed % n;
}

static u64 up_to_ms(u32 ms)
{
	return ms ? (u64)rnd(ms * 1000) * 1000ULL : 0;
}

/* ---- fake EC: stock pages answer at once, a PMBus word takes ~4.4 ms ---- */
static u8 ec_page = 0xff, ec_index;
/* As measured on the board: a page is taken only after 0xFF, an index only once
 * per page, and the open register can then be read or written again.
 */
static bool ec_index_open;
static enum { OPEN_LIVE, OPEN_LATCHED, OPEN_DONE, OPEN_BLOCKS } ec_open_mode;
static bool ec_written; /* the open register was written, not only selected */
static u8 ec_latch;
static unsigned long ec_early_fetch;
/* 0x61, 0x62: what MS-7D89 firmware leaves, but a speed the driver never picks. */
static u8 ec_smb[256] = { [0x61] = 0x04, [0x62] = 0x31 };
static u8 vr_page;
static bool vr_gt_off, vr_gt_dead, vr_ramp, vr_master_on;
static unsigned long vr_gt_idle_from = ~0UL;
static u16 vr_ramp_n;
static u32 vr_word_min_us = 4400, vr_word_max_us = 4400;
static unsigned long ec_stuck_from, ec_stuck_to;
static u16 ec_words[256] = {
	[0x8b] = 1200, /* VOUT, mV */
	[0x88] = 1210, /* VIN, 10 mV */
	[0x8c] = 400, /* IOUT, 0.1 A */
	[0x89] = 455, /* IIN, 0.01 A */
	[0x96] = 48, /* POUT, W */
	[0x97] = 55, /* PIN, W */
	[0x8d] = 45, /* TEMP */
	[0x8e] = 40, /* controller */
};
static u64 ec_done_ns;
static unsigned ec_page_writes, ec_words_read;
static unsigned long ec_gt_words;
/* Fail every transaction while the clock is inside this window. */
static unsigned long ec_fail_from, ec_fail_to;
static u64 ec_block_ns; /* START written, window still open */

static unsigned ec_chaos_hits;
/* Port accesses, the unit of CPU cost here: [0] inside a VRM session, [1] outside. */
static unsigned long ec_ports[2];
static unsigned long ec_wakeups; /* usleep_range calls: one hrtimer wakeup each */

static void ec_start(void)
{
	u8 cmd = ec_smb[0x66];
	bool drop_page = false;
	u16 word;

	if (sim_ns < ec_done_ns)
		KSHIM_BUG("START while cmd 0x%02x is on the bus", cmd);
	if (ec_smb[0x61] & 3)
		KSHIM_BUG("transaction on SMBus port %d", ec_smb[0x61] & 3);
	if (ec_smb[0x65] != 0xc0)
		KSHIM_BUG("address 0x%02x", ec_smb[0x65]);
	ec_done_ns = sim_ns + (ec_smb[0x63] != NCT_VRM_PROTO_RW ? 2600000ULL :
		(vr_word_min_us + (vr_word_max_us > vr_word_min_us ? rnd(vr_word_max_us - vr_word_min_us) : 0)) * 1000ULL);
	/* Write-to-clear: an old error stays until somebody clears it. */
	ec_smb[0x03] |= now_ms() >= ec_fail_from && now_ms() < ec_fail_to;
	ec_smb[0x03] |= vr_gt_dead && vr_page && ec_smb[0x63] == NCT_VRM_PROTO_RW;
	if (now_ms() < sim_chaos_to && rnd(1000) < sim_chaos) {
		ec_chaos_hits++;
		switch (rnd(3)) {
		case 0:
			ec_smb[0x03] |= 1 + rnd(255);
			break;
		case 1:
			ec_done_ns = sim_ns + (30 + rnd(220)) * 1000000ULL;
			break;
		case 2:
			drop_page = true;
			break;
		}
	}
	switch (ec_smb[0x63]) {
	case NCT_VRM_PROTO_WBR:
		ec_page_writes++;
		if (!ec_smb[0x03] && !drop_page)
			vr_page = ec_smb[0x70];
		break;
	case NCT_VRM_PROTO_RB:
		ec_smb[0xb0] = cmd == 0x20 ? 0x40 : vr_page;
		break;
	case NCT_VRM_PROTO_RW:
		ec_words_read++;
		ec_gt_words += vr_page;
		/* Every GT word is the CPU's plus 100; the controller has no PAGE. */
		word = vr_ramp ? vr_ramp_n : ec_words[cmd];
		if (vr_page && cmd != 0x8e)
			word = vr_gt_off ? 0 : word + 100;
		/* Idle iGPU on MS-7D89: 1.1 V, and a current sense just below zero. */
		if (vr_page && now_ms() >= vr_gt_idle_from && (cmd == 0x8c || cmd == 0x89 || cmd == 0x96 || cmd == 0x97))
			word = cmd == 0x96 ? 0x07fe : (u16)-8;
		if (ec_smb[0x03])
			word = 0x3fff; /* what a failed read leaves must not be used */
		ec_smb[0xb0] = word & 0xff;
		ec_smb[0xb1] = word >> 8;
		break;
	}
}

static void kshim_out(u8 val, u16 port)
{
	ec_ports[!nct_vrm_win.session]++;
	switch (port & 7) {
	case EC_SPACE_PAGE_REGISTER_OFFSET:
		if (val != 0xff && ec_page != 0xff && now_ms() >= ec_stuck_to)
			KSHIM_BUG("page 0x%02x selected while 0x%02x is open", val, ec_page);
		if (val == 0xff && ec_open_mode == OPEN_BLOCKS && ec_block_ns) {
			ec_done_ns += sim_ns - ec_block_ns;
			ec_block_ns = 0;
		}
		ec_page = val;
		ec_index_open = false;
		ec_written = false;
		break;
	case EC_SPACE_INDEX_REGISTER_OFFSET:
		if (!ec_index_open)
			ec_index = val;
		ec_index_open = true;
		break;
	case EC_SPACE_DATA_REGISTER_OFFSET:
		if (ec_page != 4)
			KSHIM_BUG("write to page 0x%02x", ec_page);
		ec_smb[ec_index] = val;
		ec_written = true;
		ec_latch = val;
		if (ec_index == 0x60) {
			if ((val & NCT_VRM_SMB_EN) && !vr_master_on)
				vr_ramp_n = 10 + (vr_ramp_n + 1) % 900;
			vr_master_on = val & NCT_VRM_SMB_EN;
		}
		/* Turning the master off drops whatever it was doing. */
		if (ec_index == 0x60 && !(val & NCT_VRM_SMB_EN))
			ec_done_ns = 0;
		if (ec_index == 0x60 && (val & NCT_VRM_SMB_START)) {
			ec_start();
			ec_block_ns = sim_ns;
		}
		if ((ec_index == 0x03 || ec_index == 0x04) && val == 0xff)
			ec_smb[ec_index] = 0;
		break;
	}
}

static u8 kshim_in(u16 port)
{
	ec_ports[!nct_vrm_win.session]++;
	switch (port & 7) {
	case EC_SPACE_PAGE_REGISTER_OFFSET:
		return now_ms() >= ec_stuck_from && now_ms() < ec_stuck_to ? 0 : ec_page;
	case EC_SPACE_DATA_REGISTER_OFFSET:
		if (ec_page == 4) {
			if (ec_index == 0x60 && sim_ns >= ec_done_ns &&
				!(ec_open_mode == OPEN_BLOCKS && ec_written))
				ec_smb[0x60] &= ~NCT_VRM_SMB_START;
			/* Fetching the payload of a word that is still running. */
			if (ec_index >= 0xb0 && sim_ns < ec_done_ns)
				ec_early_fetch++;
			if (ec_index == 0x60 && ec_written && ec_open_mode == OPEN_LATCHED)
				return ec_latch;
			if (ec_index == 0x60 && ec_written && ec_open_mode == OPEN_DONE)
				return NCT_VRM_SMB_EN;
			return ec_smb[ec_index];
		}
		if (ec_page == 1)
			/* temp3 climbs a degree a minute, up to 50 C. */
			return ec_index & 1 ? 0x80 : ec_index == 4 ?
				(now_ms() - SIM_START_MS >= 720000 ? 50 : 38 + (now_ms() - SIM_START_MS) / 60000) : 38;
		if (ec_page == 8) /* CPU SA 1.200 V; Water Flow unattached */
			return ec_index == 0x40 ? 0x96 : ec_index >= 0x50 ? 0xff : 0;
		return 0x10;
	}
	return 0;
}

/* ---- the machine: one device, its readers, and the two workqueues ---- */
static struct nct6687_data dev_data;
static struct device dev = { .drvdata = &dev_data };

#define MAX_READS 20000
struct reader {
	char kind;
	unsigned long period, start, stop;
	unsigned long waited_ms;
	u64 base_ns; /* the reader's own timer */
	u64 next_ns; /* when the read lands: base plus jitter */
	unsigned n, nodata, no_new_scan;
	unsigned long last_stamp;
	unsigned long vrm_age[MAX_READS], stock_age_max;
};
static struct reader readers[4];
static int nreaders;
static u64 warm_ns;

static long show(struct sensor_device_attribute_2* a)
{
	static char buf[PAGE_SIZE];
	ssize_t n = a->dev_attr.show(&dev, &a->dev_attr, buf);

	return n < 0 ? n : strtol(buf, NULL, 0);
}

/* The words are constant, so every published value and every min and max is
 * known. Anything else came from a failed read or from the other PAGE.
 */
static unsigned bad_values;
/* Reads that found the EC free but the master on, or its port or speed changed. */
static unsigned left_armed;
/* --ramp: a full reader got POUT and PIN from two samples. */
static unsigned torn;
/* Age of the full sample a full reader was shown, at worst. */
static unsigned long full_age_max;
/* Age of the iGPU values a reader of them was shown, at worst. */
static unsigned long gt_age_max;
/* A read of the iGPU rail that waits for a sample. */
static unsigned long gt_wait_max;

static void check_rail(int page)
{
	static const u8 cmds[NCT_VRM_NMETRIC] = {
		[NCT_VRM_VOUT] = 0x8b, [NCT_VRM_VIN] = 0x88, [NCT_VRM_IOUT] = 0x8c, [NCT_VRM_POUT] = 0x96,
		[NCT_VRM_TEMP] = 0x8d, [NCT_VRM_IIN] = 0x89, [NCT_VRM_PIN] = 0x97,
	};
	static const long scale[NCT_VRM_NMETRIC] = {
		[NCT_VRM_VOUT] = 1, [NCT_VRM_VIN] = 10, [NCT_VRM_IOUT] = 100, [NCT_VRM_POUT] = 1000000,
		[NCT_VRM_TEMP] = 1000, [NCT_VRM_IIN] = 10, [NCT_VRM_PIN] = 1000000,
	};
	const struct nct_vrm_rail* r = &nct_vrm_snap.rail[page];
	int m;

	for (m = 0; r->valid && !vr_ramp && m < NCT_VRM_NMETRIC; m++) {
		if (page && vr_gt_idle_from != ~0UL && m != NCT_VRM_VOUT && m != NCT_VRM_VIN && m != NCT_VRM_TEMP)
			continue;
		long want = (page && vr_gt_off ? 0 : ec_words[cmds[m]] + (page ? 100 : 0)) * scale[m];

		if (r->val[m] != want || r->min[m] != want || r->max[m] != want)
			bad_values++;
	}
}

/* in5-in8, in10, temp6, temp7: `ignore` lines in the owner's sensors.d. */
static bool hide;

static void read_stock_channels(void)
{
	int i;

	for (i = 0; i < NUM_VOLT; i++)
		if (!hide || !((i >= 5 && i <= 8) || i == 10))
			nct6687_update_channel(&dev, hwmon_in, i);
	for (i = 0; i < NUM_TEMP; i++)
		if (!hide || i < 5)
			nct6687_update_channel(&dev, hwmon_temp, i);
	for (i = 0; i < NUM_FAN; i++) {
		nct6687_update_channel(&dev, hwmon_fan, i);
		nct6687_update_channel(&dev, hwmon_pwm, i);
	}
}

static void reader_pass(struct reader* r)
{
	/* Age before this pass's own kick: what the reader is about to be shown. */
	unsigned long age = nct_vrm_sample_age_ms();
	bool warm = sim_ns >= warm_ns;

	check_rail(0);
	check_rail(1);
	if (!dev_data.EC_io_lock.held && !(now_ms() >= ec_stuck_from && now_ms() < ec_stuck_to) &&
		((ec_smb[0x60] & NCT_VRM_SMB_EN) || ec_smb[0x61] != 0x04 || ec_smb[0x62] != 0x31))
		left_armed++;
	if (r->kind != 'c') {
		unsigned long stamp = stock_stamp_ms;

		read_stock_channels();
		if (warm) {
			if (stamp == r->last_stamp)
				r->no_new_scan++;
			if (now_ms() - stamp > r->stock_age_max)
				r->stock_age_max = now_ms() - stamp;
		}
		r->last_stamp = stamp;
	}
	if (r->kind == 'f' && warm && nct_vrm_mono_ms() - nct_vrm_full_ms > full_age_max)
		full_age_max = nct_vrm_mono_ms() - nct_vrm_full_ms;
	if (r->kind == 'c') {
		if (show(&sensor_dev_attr_vrm_cpu) == -ENODATA && warm)
			r->nodata++;
	} else if (r->kind == 'f' || r->kind == 'n') {
		if (show(&sensor_dev_attr_in20_input) == -ENODATA && warm)
			r->nodata++;
		if (show(&sensor_dev_attr_power1_input) != show(&sensor_dev_attr_power3_input) && vr_ramp)
			torn++;
		show(&sensor_dev_attr_temp22_input);
		if (vrm_gt && r->kind == 'f') {
			unsigned long t0 = now_ms();

			if (show(&sensor_dev_attr_in22_input) == -ENODATA && warm)
				r->nodata++;
			if (now_ms() - t0 > gt_wait_max)
				gt_wait_max = now_ms() - t0;
			if (warm && nct_vrm_gt_age_ms() > gt_age_max)
				gt_age_max = nct_vrm_gt_age_ms();
		}
	}
	if (warm && r->n < MAX_READS)
		r->vrm_age[r->n++] = age;
}

/* Deliver every read due by until_ns. Also the usleep_range hook. */
static struct reader* next_reader(void)
{
	struct reader* best = NULL;
	int i;

	for (i = 0; i < nreaders; i++)
		if (readers[i].next_ns != ~0ULL && (!best || readers[i].next_ns < best->next_ns))
			best = &readers[i];
	return best;
}

/* The first read of a channel nobody read lately waits for EC_io_lock. Only one
 * thread here, so a reader that would wait for the running sample comes again
 * when that is done.
 */
static unsigned long wait_ms_max;

static bool must_wait(struct reader* r)
{
	if (r->kind != 'c' && dev_data.EC_io_lock.held &&
		!nct_stock_fresh(nct_stock_seen(hwmon_in, 0), now_ms()))
		return true;
	return vrm_gt && r->kind == 'f' && nct_vrm_session_lock.held &&
		nct_vrm_gt_age_ms() > NCT_VRM_GT_STALE_MS;
}

static void deliver(struct reader* r)
{
	if (sim_ns < r->next_ns)
		sim_ns = r->next_ns;
	if (must_wait(r)) {
		r->next_ns = sim_ns + 1000000ULL;
		if (++r->waited_ms > wait_ms_max)
			wait_ms_max = r->waited_ms;
		return;
	}
	r->waited_ms = 0;
	/* A read that waits lets the others run, but not itself again. */
	r->next_ns = ~0ULL;
	reader_pass(r);
	r->base_ns += r->period * 1000000ULL;
	r->next_ns = r->base_ns + up_to_ms(sim_jitter_ms);
	if (r->stop && r->next_ns >= (SIM_START_MS + r->stop) * 1000000ULL)
		r->next_ns = ~0ULL;
}

static void deliver_until(u64 until_ns)
{
	struct reader* r;

	while ((r = next_reader()) && r->next_ns <= until_ns)
		deliver(r);
}

static void on_sleep(u64 until_ns)
{
	ec_wakeups++;
	deliver_until(until_ns);
}

static bool run_work(struct work_struct* w)
{
	u64 start;

	if (!w->pending)
		return false;
	start = sim_ns + up_to_ms(sim_latency_ms);
	if (now_ms() >= sim_late_at) {
		start += sim_late_ms * 1000000ULL;
		sim_late_at = ~0UL;
	}
	deliver_until(start);
	if (sim_ns < start)
		sim_ns = start;
	w->pending = false;
	w->running = true;
	w->func(w);
	w->running = false;
	return true;
}

static void run_until(u64 end_ns)
{
	struct delayed_work* d = &nct_vrm_prefetch_work;

	while (sim_ns < end_ns) {
		struct reader* r;
		u64 timer;

		if (d->timer_armed && jiffies >= d->timer.expires)
			d->timer_armed = false;
		if ((!d->timer_armed && run_work(&d->work)) || run_work(&nct_vrm_now_work) || run_work(&nct_vrm_sensor_work))
			continue;
		r = next_reader();
		timer = d->timer_armed ? (u64)d->timer.expires * 1000000ULL : ~0ULL;
		if (timer >= end_ns && (!r || r->next_ns >= end_ns))
			break;
		if (r && r->next_ns < timer)
			deliver(r);
		else if (sim_ns < timer)
			sim_ns = timer;
	}
	if (sim_ns < end_ns)
		sim_ns = end_ns;
}

static void run_ms(unsigned long ms)
{
	run_until(sim_ns + ms * 1000000ULL);
}

static void probe(void)
{
	dev_data.addr = 0xa20;
	dev_data.update_lock.name = "update_lock";
	dev_data.EC_io_lock.name = "EC_io_lock";
	kshim_ec_lock = &dev_data.EC_io_lock;
	kshim_sleep_hook = on_sleep;
	/* Same order as the splice patch's probe hunk. */
	nct_vrm_data_reset(&dev_data, vrm);
	nct_vrm_refresh_sensors(&dev_data);
	if (nct_vrm_arm(&dev_data, &dev))
		return;
	nct_vrm_prime(&dev_data);
}

static int cmp_ul(const void* a, const void* b)
{
	unsigned long x = *(const unsigned long*)a, y = *(const unsigned long*)b;

	return (x > y) - (x < y);
}

static int any_work(void)
{
	return nct_vrm_now_work.pending || nct_vrm_sensor_work.pending ||
		delayed_work_pending(&nct_vrm_prefetch_work);
}

/* Suspend and unload must cope with any of them in flight. */
static void queue_all_work(void)
{
	schedule_work(&nct_vrm_now_work);
	schedule_work(&nct_vrm_sensor_work);
	mod_delayed_work(system_highpri_wq, &nct_vrm_prefetch_work, 100);
}

static void print_attrs(const struct attribute_group* g)
{
	int i;

	for (i = 0; g->attrs[i]; i++)
		if (g->is_visible(&dev.kobj, g->attrs[i], i))
			printf("%s\n", g->attrs[i]->name);
}

static int cmd_run(int argc, char** argv)
{
	unsigned long ms, samples0, words0, scans0, queued0, vrm0, stock0, wake0;
	int i;

	ms = strtoul(argv[0], NULL, 0);
	warm_ns = sim_ns + strtoul(argv[1], NULL, 0) * 1000000ULL;
	for (i = 2; i < argc && nreaders < 4; i++) {
		struct reader* r = &readers[nreaders++];

		if (sscanf(argv[i], "%c:%lu:%lu:%lu", &r->kind, &r->period, &r->start, &r->stop) < 3)
			return 2;
		r->base_ns = r->next_ns = (SIM_START_MS + r->start) * 1000000ULL;
	}
	run_until(warm_ns);
	samples0 = nct_vrm_busy_samples;
	words0 = ec_words_read;
	scans0 = stock_scans;
	queued0 = kshim_queued;
	vrm0 = ec_ports[0];
	stock0 = ec_ports[1];
	wake0 = ec_wakeups;
	run_until((SIM_START_MS + ms) * 1000000ULL);
	printf("samples=%lu\n", (unsigned long)nct_vrm_busy_samples - samples0);
	printf("words=%lu\n", ec_words_read - words0);
	printf("scans=%lu\n", stock_scans - scans0);
	printf("queued=%lu\n", kshim_queued - queued0);
	printf("vrm_ports=%lu\n", ec_ports[0] - vrm0);
	printf("stock_ports=%lu\n", ec_ports[1] - stock0);
	printf("wakeups=%lu\n", ec_wakeups - wake0);
	printf("log_lines=%u\n", kshim_log_lines);
	printf("interval=%lu\n", nct_vrm_prefetch_state.interval_ms);
	printf("idle=%d\n", !any_work());
	printf("pwm9=%ld\n", show(&sensor_dev_attr_pwm9));
	printf("bad_values=%u\n", bad_values);
	printf("chaos_hits=%u\n", ec_chaos_hits);
	printf("full_age_max=%lu\n", full_age_max);
	printf("gt_age_max=%ld\n", vrm_gt ? (long)gt_age_max : -1);
	printf("gt_wait_max=%lu\n", gt_wait_max);
	printf("gt_words=%lu\n", ec_gt_words);
	printf("gt_iout=%ld\n", (long)nct_vrm_snap.rail[1].val[NCT_VRM_IOUT]);
	printf("vr_page=%d\n", vr_page);
	printf("mos=%ld\n", (long)dev_data.temperature[NCT_VRM_MOS_CH]);
	printf("mos_min=%ld\n", show(&sensor_dev_attr_temp3_min));
	printf("mos_max=%ld\n", show(&sensor_dev_attr_temp3_max));
	printf("wait_ms_max=%lu\n", wait_ms_max);
	printf("early_fetch=%lu\n", ec_early_fetch);
	printf("open_dead=%d\n", nct_vrm_win.open_dead);
	printf("open_proof=%d\n", nct_vrm_win.open_busy >= NCT_VRM_OPEN_PROOF_BUSY &&
		nct_vrm_win.open_done >= NCT_VRM_OPEN_PROOF_DONE);
	printf("torn=%u\n", torn);
	printf("left_armed=%u\n", left_armed);
	printf("shortcuts_dead=%d\n", nct_vrm_win.shortcuts_dead);
	printf("lock_ms_max=%lu\n", (unsigned long)(kshim_ec_held_max / 1000000ULL));
	for (i = 0; i < nreaders; i++) {
		struct reader* r = &readers[i];

		printf("r%d_n=%u\n", i, r->n);
		printf("r%d_nodata=%u\n", i, r->nodata);
		printf("r%d_no_new_scan=%u\n", i, r->no_new_scan);
		printf("r%d_stock_age_max=%lu\n", i, r->stock_age_max);
		if (!r->n)
			continue;
		printf("r%d_first_ages=", i);
		for (unsigned k = 0; k < r->n && k < 12; k++)
			printf("%s%lu", k ? "," : "", r->vrm_age[k]);
		printf("\n");
		qsort(r->vrm_age, r->n, sizeof(r->vrm_age[0]), cmp_ul);
		/* Reads that missed the sample meant for them. */
		unsigned old = 0;
		for (unsigned k = 0; k < r->n; k++)
			old += r->vrm_age[k] > r->period / 2;
		printf("r%d_old=%u\n", i, old);
		printf("r%d_age_p50=%lu\n", i, r->vrm_age[r->n / 2]);
		printf("r%d_age_p95=%lu\n", i, r->vrm_age[(r->n - 1) * 95 / 100]);
		printf("r%d_age_max=%lu\n", i, r->vrm_age[r->n - 1]);
	}
	return 0;
}

static int cmd_suspend(void)
{
	unsigned writes, scans;
	struct reader* r = &readers[nreaders++];

	*r = (struct reader){ .kind = 'f', .period = 1000, .base_ns = sim_ns, .next_ns = sim_ns };
	run_ms(10000);
	/* User space is frozen from here to the end of resume. */
	r->next_ns = ~0ULL;
	queue_all_work();
	nct_vrm_suspend(&dev_data);
	printf("work_after_suspend=%d\n", any_work());
	writes = ec_page_writes;
	scans = stock_scans;
	dev_data.valid = false; /* nct6687_resume does this first */
	nct_vrm_resume(&dev_data);
	printf("stale_read=%ld\n", show(&sensor_dev_attr_in20_input));
	printf("age_after_resume=%d\n", nct_vrm_sample_age_ms() != ULONG_MAX);
	run_ms(100);
	printf("fresh_read=%ld\n", show(&sensor_dev_attr_in20_input));
	printf("page_rewritten=%d\n", ec_page_writes > writes);
	printf("stock_rescanned=%d\n", stock_scans > scans);
	printf("hist_kept=%d\n", dev_data.vrm_rail[0].hist_init);
	return 0;
}

/* A channel nobody reads is not scanned. The first read of it must still be new. */
static int cmd_hidden(void)
{
	unsigned scans;

	hide = true;
	readers[nreaders++] = (struct reader){ .kind = 'f', .period = 1000, .base_ns = sim_ns, .next_ns = sim_ns };
	run_ms(300000);
	printf("in5_scanned_s_ago=%lu\n", (now_ms() - chan_stamp_ms[hwmon_in][5]) / 1000);
	printf("in0_scanned_s_ago=%lu\n", (now_ms() - chan_stamp_ms[hwmon_in][0]) / 1000);
	scans = stock_scans;
	nct6687_update_channel(&dev, hwmon_in, 5);
	printf("in5_age_ms=%lu\n", now_ms() - chan_stamp_ms[hwmon_in][5]);
	printf("in6_scanned_s_ago=%lu\n", (now_ms() - chan_stamp_ms[hwmon_in][6]) / 1000);
	printf("whole_scans=%u\n", stock_scans - scans);
	run_ms(3000);
	/* Now somebody reads it, so scans keep it fresh. */
	printf("in5_kept_fresh=%d\n", now_ms() - chan_stamp_ms[hwmon_in][5] < 1100);
	run_ms(70000);
	printf("in5_dropped_again=%d\n", now_ms() - chan_stamp_ms[hwmon_in][5] > 5000);
	return 0;
}

static int cmd_teardown(void)
{
	unsigned before;

	readers[nreaders++] = (struct reader){ .kind = 'f', .period = 1000, .base_ns = sim_ns, .next_ns = sim_ns };
	run_ms(5000);
	readers[0].next_ns = ~0ULL;
	queue_all_work();
	kshim_devm_action(NULL);
	before = ec_words_read;
	printf("work_left=%d\n", any_work());
	nct6687_update_vrm(&dev_data);
	run_ms(5000);
	printf("ec_touched=%d\n", ec_words_read != before);
	return 0;
}

int main(int argc, char** argv)
{
	int i = 1;

	vrm = true;
	vrm_fast = 31;
	for (; i < argc && argv[i][0] == '-'; i++) {
		int cmd, val;

		if (!strcmp(argv[i], "--vrm=0"))
			vrm = false;
		else if (!strcmp(argv[i], "--gt"))
			vrm_gt = true;
		else if (!strcmp(argv[i], "--ec08"))
			kshim_dmi_hit = true;
		else if (sscanf(argv[i], "--word=%i:%i", &cmd, &val) == 2)
			ec_words[cmd & 0xff] = (u16)val;
		else if (sscanf(argv[i], "--jitter=%u", &sim_jitter_ms) == 1 ||
			sscanf(argv[i], "--latency=%u", &sim_latency_ms) == 1 ||
			sscanf(argv[i], "--seed=%u", &sim_seed) == 1)
			continue;
		else if (sscanf(argv[i], "--word-us=%u:%u", &vr_word_min_us, &vr_word_max_us) == 2)
			continue;
		else if (sscanf(argv[i], "--late-once=%lu:%lu", &sim_late_at, &sim_late_ms) == 2)
			sim_late_at += SIM_START_MS;
		else if (!strcmp(argv[i], "--hidden"))
			hide = true;
		else if (!strncmp(argv[i], "--open=", 7))
			ec_open_mode = !strcmp(argv[i] + 7, "latched") ? OPEN_LATCHED :
				!strcmp(argv[i] + 7, "done") ? OPEN_DONE :
				!strcmp(argv[i] + 7, "blocks") ? OPEN_BLOCKS : OPEN_LIVE;
		else if (!strcmp(argv[i], "--ramp"))
			vr_ramp = true;
		else if (!strcmp(argv[i], "--gt-off"))
			vrm_gt = vr_gt_off = true;
		else if (!strcmp(argv[i], "--gt-dead"))
			vrm_gt = vr_gt_dead = true;
		else if (sscanf(argv[i], "--gt-idle=%lu", &vr_gt_idle_from) == 1) {
			vrm_gt = true;
			vr_gt_idle_from += SIM_START_MS;
		}
		else if (sscanf(argv[i], "--stuck=%lu:%lu", &ec_stuck_from, &ec_stuck_to) == 2) {
			ec_stuck_from += SIM_START_MS;
			ec_stuck_to += SIM_START_MS;
		} else if (!strcmp(argv[i], "--mux-keep"))
			vrm_mux_keep = true;
		else if (sscanf(argv[i], "--fast=%d", &vrm_fast) == 1)
			continue;
		else if (sscanf(argv[i], "--chaos=%u:%lu", &sim_chaos, &sim_chaos_to) == 2)
			sim_chaos_to += SIM_START_MS;
		else if (sscanf(argv[i], "--fail=%lu:%lu", &ec_fail_from, &ec_fail_to) == 2) {
			ec_fail_from += SIM_START_MS;
			ec_fail_to += SIM_START_MS;
		} else {
			return 2;
		}
	}
	if (i >= argc)
		return 2;
	probe();
	if (!strcmp(argv[i], "run") && argc - i >= 3)
		return cmd_run(argc - i - 1, argv + i + 1);
	if (!strcmp(argv[i], "suspend"))
		return cmd_suspend();
	if (!strcmp(argv[i], "teardown"))
		return cmd_teardown();
	if (!strcmp(argv[i], "hidden"))
		return cmd_hidden();
	if (!strcmp(argv[i], "attrs")) {
		print_attrs(&nct6687_vrm_group);
		print_attrs(&nct6687_ec08_group);
		return 0;
	}
	return 2;
}
