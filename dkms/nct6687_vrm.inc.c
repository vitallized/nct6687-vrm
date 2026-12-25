/* Included into nct6687.c by nct6687_vrm_dkms_inject.py — not a standalone TU.
 * Relies on stock types/macros (struct nct6687_data, EC_SPACE_*, SENSOR_DEVICE_ATTR).
 */
#include <linux/hwmon-sysfs.h>
#include <linux/workqueue.h>

/* NCT6687_VRM_PMBUS_INJECT — eSIO PMBus VRM (MSI MS-7D89 / addr 0xC0) */
/*
 * Default OFF. A VRM sysfs read copies the cached PAGE sample and kicks a
 * refresh. The read does not wait on the eSIO mailbox. The refresh follows
 * the inter-read gap down to ~20 ms (1 Hz when only the fan/temp hook asked)
 * and holds only EC_io_lock — same lock as nct6687_read/write.
 * r257 dropped that mutex; the splice puts it back around those helpers.
 */
static bool vrm;
module_param(vrm, bool, 0444);
MODULE_PARM_DESC(vrm, "Enable eSIO PMBus VRM sensors (default 0=off)");

static bool vrm_gt;
module_param(vrm_gt, bool, 0444);
MODULE_PARM_DESC(vrm_gt, "Also sample PMBus PAGE 1 (GT/iGPU); default 0=CPU only");

static int vrm_addr = 0xC0;
module_param(vrm_addr, int, 0444);
MODULE_PARM_DESC(vrm_addr, "PMBus 8-bit write address (default 0xC0)");

/* Bits (see nct6687_vrm_mailbox.h): 1 = port I/O without the 0x80 pause;
 * 2 to 128 = mailbox shortcuts (keep ctrl, keep proto/addr, no CLEAR pulse,
 * one-write START, no status write, one-access START check, no clearing between
 * refreshes), which turn themselves off after one failed sample. 0 is the access pattern of every earlier release.
 */
static int vrm_fast;
module_param(vrm_fast, int, 0444);
MODULE_PARM_DESC(vrm_fast, "eSIO access bits: 1 no port pause, 2 keep ctrl, 4 keep proto/addr, 8 no CLEAR pulse, 16 one-write START, 32 no status write, 64 one-access START check, 128 no clearing between refreshes (default 0)");

/* Trial (2026-11-09): leave the SMBus master's port (0x61) and speed (0x62)
 * as the firmware set them, as HWiNFO 8.55 does, when port 0 is already
 * selected. Otherwise the refresh still forces port 0 and speed 0x03 and
 * puts the firmware's values back afterwards.
 */
static bool vrm_mux_keep;
module_param(vrm_mux_keep, bool, 0444);
MODULE_PARM_DESC(vrm_mux_keep, "Leave the SMBus master's port and speed as the firmware set them when port 0 is selected (default 0)");

/* Efficiency window: the smoothed POUT and PIN follow a change with this
 * time constant. Shorter is quicker and noisier (game load, 5 Hz samples:
 * 10 s +-3 points, 5 s +-5, 3 s +-6.5, 1 s +-10).
 */
static int vrm_eff_tau = 10;
module_param(vrm_eff_tau, int, 0444);
MODULE_PARM_DESC(vrm_eff_tau, "Efficiency averaging window, seconds (1..60, default 10)");

static int vrm_vout_exp = -10;
module_param(vrm_vout_exp, int, 0444);
MODULE_PARM_DESC(vrm_vout_exp, "Fallback LINEAR16 exp if VOUT_MODE unknown (-16..15)");

/* MSI MS-7D89 EC page-0x08 sensors (CPU SA 0x840/0x841, Water Flow 0x850/0x851).
 * Read on the 1 Hz stock scan under EC_io_lock; never touches PMBus.
 */
static int vrm_ec08 = -1;
module_param(vrm_ec08, int, 0444);
MODULE_PARM_DESC(vrm_ec08, "MSI MS-7D89 EC page-0x08 sensors (CPU SA, Water Flow): -1=auto DMI (default), 0=off, 1=force on");

static const struct dmi_system_id nct_ec08_dmi_table[] = {
    {
        .matches = {
            DMI_MATCH(DMI_BOARD_VENDOR, "Micro-Star"),
            DMI_MATCH(DMI_BOARD_NAME, "MS-7D89"),
        },
    },
    {}
};

static bool nct_ec08_should_enable(void)
{
    if (vrm_ec08 == 0)
        return false;
    if (vrm_ec08 > 0)
        return true;
    return dmi_first_match(nct_ec08_dmi_table) != NULL;
}

#include "nct6687_vrm_decode.h"

static unsigned long nct_vrm_mono_ms(void)
{
    return (unsigned long)ktime_to_ms(ktime_get());
}

static unsigned long nct_vrm_now(void)
{
    return jiffies;
}

static unsigned long nct_vrm_eff_now_ms(void)
{
    /* ktime_to_ms avoids 32-bit jiffies_to_msecs() wraparound (~5 min after boot). */
    return nct_vrm_mono_ms();
}

static void nct_vrm_ec_lock(struct nct6687_data* data)
{
    mutex_lock(&data->EC_io_lock);
}

static void nct_vrm_ec_unlock(struct nct6687_data* data)
{
    mutex_unlock(&data->EC_io_lock);
}

static void nct_vrm_warn_recover(void)
{
    pr_warn_ratelimited("VRM recover failed\n");
}

static bool nct_vrm_claim_demand(struct nct6687_data* data)
{
    return xchg(&data->vrm_demand, false);
}

static unsigned nct_vrm_fast_mode(void)
{
    /* Every NCT_VRM_FAST_* bit; the mailbox header comes later. */
    return (unsigned)vrm_fast & 0xffu;
}

static bool nct_vrm_mux_keep_fw(void)
{
    return vrm_mux_keep;
}

static unsigned long nct_vrm_eff_tau_ms(void)
{
    return (unsigned long)clamp(vrm_eff_tau, 1, 60) * 1000UL;
}

static void nct_vrm_warn_shortcuts(unsigned bits)
{
    pr_warn("VRM sample failed with vrm_fast shortcuts 0x%x; they stay off until reload\n", bits);
}

static void nct_vrm_warn_open_poll(u8 quick, u8 real)
{
    pr_info("VRM one-access START check does not follow this EC (read 0x%02x, really 0x%02x); off until reload\n",
        quick, real);
}

static void nct_vrm_note_unpublished(int metric, long val)
{
    const char* what = "reading";
    const char* unit = "";

    switch (metric) {
    case NCT_VRM_IOUT:
        what = "IOUT";
        unit = "mA";
        break;
    case NCT_VRM_IIN:
        what = "IIN";
        unit = "mA";
        break;
    case NCT_VRM_POUT:
        what = "POUT";
        unit = "uW";
        break;
    case NCT_VRM_PIN:
        what = "PIN";
        unit = "uW";
        break;
    case NCT_VRM_TEMP:
        what = "TEMP";
        unit = "mdegC";
        break;
    case NCT_VRM_NOTE_CTRL_TEMP:
        what = "CONTROLLER";
        unit = "mdegC";
        break;
    }
    pr_warn_ratelimited("VRM %s %ld %s not published\n", what, val, unit);
}

#include "nct6687_vrm_demand.h"

static void nct_vrm_warn_fail(const struct nct_vrm_fail_note* n)
{
    const char* how = n->rc == -ETIMEDOUT ? "START did not clear" :
        n->rc ? (n->sts_read ? "error status" : "port I/O failed") : "words read";
    char sts[16] = "not read";
    char regs[80] = "did not read";

    if (n->sts_read)
        snprintf(sts, sizeof(sts), "0x%02x", n->sts);
    if (n->regs_ok)
        snprintf(regs, sizeof(regs), "ctrl 0x60=0x%02x port/cfg 0x61=0x%02x speed 0x62=0x%02x",
            n->ctrl, n->cfg, n->speed);
    pr_warn_ratelimited("VRM %s failed: last PMBus cmd 0x%02x (proto 0x%02x) %s, status %s; master %s\n",
        n->stage, n->cmd, n->proto, how, sts, regs);
}
#include "nct6687_vrm_prefetch.h"

/* One refresh at a time. Sysfs does not take this lock: it copies the snap.
 * The demand flag itself is claimed with xchg, so a kick during the sample
 * is not lost.
 */
static DEFINE_MUTEX(nct_vrm_session_lock);
/* The firmware's 0x61/0x62 have been logged since load. Session lock. */
static bool nct_vrm_mux_logged;
/* When the last full sample started, and how long full samples take: the
 * prefetch's own estimate is pulled down by lite ones, which take a third as
 * long. Session lock.
 */
static unsigned long nct_vrm_full_ms;
static unsigned long nct_vrm_full_took_ms;

/* What a sysfs read is allowed to see. Published once, at the end of a
 * refresh, so a reader never waits on the mailbox and never tears a rail.
 */
struct nct_vrm_snap {
    struct nct_vrm_rail rail[2];
    unsigned long gt_at; /* jiffies, for rail[1] */
    /* The CPU rail as the last full sample read it. Everything but vrm_cpu
     * shows these, so its POUT and PIN are always from one sample, also when
     * lite samples moved rail[0] on.
     */
    long cpu_full[NCT_VRM_NMETRIC];
    bool ctrl_valid;
    bool ctrl_hist_init;
    long ctrl_mc;
    long ctrl_min;
    long ctrl_max;
    bool eff_init;
    unsigned eff_n;
    long eff_pout_uw;
    long eff_pin_uw;
    bool mos_hist_init;
    long mos_min;
    long mos_max;
    u64 sample_ns;
};

static struct nct_vrm_snap nct_vrm_snap;
static DEFINE_SPINLOCK(nct_vrm_snap_lock);
static DEFINE_SPINLOCK(nct_vrm_prefetch_lock);
static struct nct_vrm_prefetch nct_vrm_prefetch_state;
static struct nct6687_data* nct_vrm_work_data;
static void nct_vrm_now_work_fn(struct work_struct* work);
static void nct_vrm_prefetch_work_fn(struct work_struct* work);
static void nct_vrm_sensor_work_fn(struct work_struct* work);
/* Immediate sample and the timed prefetch are different work items so a
 * fan tick cannot consume the prefetch or cancel its timer.
 */
static DECLARE_WORK(nct_vrm_now_work, nct_vrm_now_work_fn);
static DECLARE_DELAYED_WORK(nct_vrm_prefetch_work, nct_vrm_prefetch_work_fn);
static DECLARE_WORK(nct_vrm_sensor_work, nct_vrm_sensor_work_fn);

/* nct6687_temp_label[2] is "VRM MOS" → hwmon temp3. */
#define NCT_VRM_MOS_CH 2
static bool nct_vrm_mos_ok;
/* Background (fan/temp reads) keeps VRM sampling at 1 Hz only while a VRM
 * attribute was read this recently. A fan daemon or desktop widget that
 * never shows VRM values then costs no PMBus traffic.
 */
#define NCT_VRM_BG_HOLD_MS 10000UL
static unsigned long nct_vrm_last_demand_ms;

/* When a kind of reader last came by, and the gap between its last two passes,
 * so that what only it needs can be read just before its next one.
 */
struct nct_vrm_visits {
    unsigned long last_ms;
    unsigned long gap_ms;
};
static struct nct_vrm_visits nct_vrm_stock_visits; /* fans, temperatures, voltages */
static struct nct_vrm_visits nct_vrm_full_visits; /* VRM values other than vrm_cpu */
static struct nct_vrm_visits nct_vrm_gt_visits; /* the iGPU rail */
/* A first pass, or one after a longer break, is taken for a 1 Hz reader. */
#define NCT_VRM_VISIT_MAX_MS 60000UL
#define NCT_VRM_VISIT_GUESS_MS 1000UL

static void nct_vrm_visit(struct nct_vrm_visits* v, unsigned long now_ms)
{
    unsigned long last = READ_ONCE(v->last_ms);
    unsigned long gap = now_ms - last;

    /* One pass reads dozens of channels; only the first one closes a gap. */
    if (now_ms > last + NCT_VRM_PREFETCH_BURST_MS)
        WRITE_ONCE(v->gap_ms, last && gap <= NCT_VRM_VISIT_MAX_MS ? gap : NCT_VRM_VISIT_GUESS_MS);
    WRITE_ONCE(v->last_ms, now_ms ? now_ms : 1);
}

/* This reader is due within lead_ms, and is still around: it has not missed two
 * passes. Two readers of one kind make short gaps, so allow at least the time
 * a 1 Hz reader would get.
 */
static bool nct_vrm_visit_ahead(const struct nct_vrm_visits* v, unsigned long lead_ms)
{
    unsigned long last = READ_ONCE(v->last_ms), gap = READ_ONCE(v->gap_ms);
    unsigned long now = nct_vrm_mono_ms();
    unsigned long gone = 2 * (gap > NCT_VRM_VISIT_GUESS_MS ? gap : NCT_VRM_VISIT_GUESS_MS);

    return last && now + lead_ms >= last + gap && now < last + gone;
}

/* The iGPU rail is read only for somebody who shows it, because it doubles the
 * bus time of a full sample. For slow readers it is part of the full sample.
 * A reader faster than this (a HUD) has no room for that, so there it gets the
 * gap after a sample that is already published.
 */
#define NCT_VRM_GT_SPLIT_MS 400UL
/* A GT value older than this is not shown: the read waits for a new one. */
#define NCT_VRM_GT_STALE_MS 3000UL

static bool nct_vrm_recent(unsigned long last_ms)
{
    return last_ms && nct_vrm_mono_ms() - last_ms <= NCT_VRM_BG_HOLD_MS;
}

/* When each stock channel was last read. A scan skips what nobody has read for
 * a minute: sensors.d can hide a channel, and each costs up to 48 us.
 */
#define NCT_STOCK_CHANNELS 16
static unsigned long nct_stock_seen_ms[4][NCT_STOCK_CHANNELS];
/* A single channel to read, for one that no scan has kept fresh. update_lock. */
static unsigned long* nct_stock_only;

static unsigned long* nct_stock_seen(enum hwmon_sensor_types type, int channel)
{
    int kind = type == hwmon_temp ? 0 : type == hwmon_in ? 1 : type == hwmon_fan ? 2 : 3;

    return &nct_stock_seen_ms[kind][channel & (NCT_STOCK_CHANNELS - 1)];
}

static bool nct_stock_fresh(const unsigned long* seen, unsigned long now_ms)
{
    unsigned long at = READ_ONCE(*seen);

    return at && now_ms - at <= NCT_VRM_VISIT_MAX_MS;
}

/* The stock update loops ask this for each channel. update_lock held. */
static bool nct6687_channel_wanted(struct nct6687_data* data, enum hwmon_sensor_types type,
    int channel)
{
    unsigned long* seen = nct_stock_seen(type, channel);

    if (nct_stock_only)
        return seen == nct_stock_only;
    /* The first scan after probe or resume reads everything. temp3 feeds the
     * driver's own low and high.
     */
    return !data->valid || nct_stock_fresh(seen, nct_vrm_mono_ms()) ||
        (type == hwmon_temp && channel == NCT_VRM_MOS_CH && nct_vrm_mos_ok);
}

static void nct_vrm_publish_snap(struct nct6687_data* data, enum nct_vrm_sample_res res)
{
    spin_lock(&nct_vrm_snap_lock);
    memcpy(nct_vrm_snap.rail, data->vrm_rail, sizeof(nct_vrm_snap.rail));
    nct_vrm_snap.gt_at = data->vrm_gt_at;
    if (res == NCT_VRM_SAMPLE_FULL)
        memcpy(nct_vrm_snap.cpu_full, data->vrm_rail[0].val, sizeof(nct_vrm_snap.cpu_full));
    nct_vrm_snap.ctrl_valid = data->vrm_ctrl_valid;
    nct_vrm_snap.ctrl_hist_init = data->vrm_ctrl_hist_init;
    nct_vrm_snap.ctrl_mc = data->vrm_ctrl_mc;
    nct_vrm_snap.ctrl_min = data->vrm_ctrl_min;
    nct_vrm_snap.ctrl_max = data->vrm_ctrl_max;
    nct_vrm_snap.eff_init = data->vrm_eff_init;
    nct_vrm_snap.eff_n = data->vrm_eff_n;
    nct_vrm_snap.eff_pout_uw = data->vrm_eff_pout_uw;
    nct_vrm_snap.eff_pin_uw = data->vrm_eff_pin_uw;
    nct_vrm_snap.mos_hist_init = data->vrm_mos_hist_init;
    nct_vrm_snap.mos_min = data->vrm_mos_min;
    nct_vrm_snap.mos_max = data->vrm_mos_max;
    if (res != NCT_VRM_SAMPLE_NONE)
        nct_vrm_snap.sample_ns = ktime_get_ns();
    else if (!data->vrm_rail[0].valid)
        nct_vrm_snap.sample_ns = 0;
    spin_unlock(&nct_vrm_snap_lock);
}

static unsigned long nct_vrm_sample_age_ms_at(ktime_t now)
{
    u64 ns;
    s64 age;

    spin_lock(&nct_vrm_snap_lock);
    ns = nct_vrm_snap.sample_ns;
    spin_unlock(&nct_vrm_snap_lock);
    if (!ns)
        return ULONG_MAX;
    age = ktime_ms_delta(now, ns_to_ktime(ns));
    if (age < 0)
        return 0;
    return (unsigned long)age;
}

static unsigned long nct_vrm_sample_age_ms(void)
{
    return nct_vrm_sample_age_ms_at(ktime_get());
}

static bool nct_vrm_snap_read_cpu(long* vout, long* iout, long* pout)
{
    bool valid;

    spin_lock(&nct_vrm_snap_lock);
    valid = nct_vrm_snap.rail[0].valid;
    if (valid) {
        *vout = nct_vrm_snap.rail[0].val[NCT_VRM_VOUT];
        *iout = nct_vrm_snap.rail[0].val[NCT_VRM_IOUT];
        *pout = nct_vrm_snap.rail[0].val[NCT_VRM_POUT];
    }
    spin_unlock(&nct_vrm_snap_lock);
    return valid;
}

static bool nct_vrm_snap_read_cpu_full(long out[NCT_VRM_NMETRIC])
{
    bool valid;

    spin_lock(&nct_vrm_snap_lock);
    valid = nct_vrm_snap.rail[0].valid;
    if (valid)
        memcpy(out, nct_vrm_snap.cpu_full, sizeof(nct_vrm_snap.cpu_full));
    spin_unlock(&nct_vrm_snap_lock);
    return valid;
}

static bool nct_vrm_snap_read_mos(bool want_max, long* val)
{
    bool ok;

    spin_lock(&nct_vrm_snap_lock);
    ok = nct_vrm_mos_ready(nct_vrm_snap.mos_hist_init);
    if (ok)
        *val = nct_vrm_mos_value(nct_vrm_snap.mos_min, nct_vrm_snap.mos_max, want_max);
    spin_unlock(&nct_vrm_snap_lock);
    return ok;
}

static void nct_vrm_cancel_works(void)
{
    cancel_work_sync(&nct_vrm_now_work);
    cancel_delayed_work_sync(&nct_vrm_prefetch_work);
    cancel_work_sync(&nct_vrm_sensor_work);
}

static void nct_vrm_disarm(void* ignored)
{
    (void)ignored;
    /* Clear before cancelling so a queued worker exits without touching the EC. */
    WRITE_ONCE(nct_vrm_work_data, NULL);
    nct_vrm_cancel_works();
}

static int nct_vrm_arm(struct nct6687_data* data, struct device* dev)
{
    int rc;

    WRITE_ONCE(nct_vrm_work_data, data);
    rc = devm_add_action_or_reset(dev, nct_vrm_disarm, NULL);
    if (rc)
        pr_warn("VRM refresh hook failed (%d)\n", rc);
    return rc;
}

static void nct_vrm_suspend(struct nct6687_data* data)
{
    (void)data;
    nct_vrm_cancel_works();
}

static void nct_vrm_resume(struct nct6687_data* data)
{
    /* nct6687_resume just cleared data->valid, so this scan is due. */
    if (READ_ONCE(nct_vrm_work_data))
        schedule_work(&nct_vrm_sensor_work);
    if (!data->vrm_enabled)
        return;
    mutex_lock(&nct_vrm_session_lock);
    nct_vrm_invalidate_smbus(data);
    data->vrm_mux_hold = false;
    data->vrm_rail[0].valid = false;
    data->vrm_rail[1].valid = false;
    data->vrm_ctrl_valid = false;
    data->vrm_last_updated = 0;
    data->vrm_full_at = 0;
    data->vrm_fail_count = 0;
    nct_vrm_eff_reset(&data->vrm_eff_init);
    data->vrm_eff_n = 0;
    nct_vrm_publish_snap(data, NCT_VRM_SAMPLE_NONE);
    mutex_unlock(&nct_vrm_session_lock);
    spin_lock(&nct_vrm_prefetch_lock);
    /* Keep the learned interval, so the same reader locks on its second read. */
    nct_vrm_prefetch_state.expect = false;
    nct_vrm_prefetch_state.burst_open = false;
    nct_vrm_prefetch_state.stable = 0;
    nct_vrm_prefetch_state.seen_n = 0;
    spin_unlock(&nct_vrm_prefetch_lock);
    if (READ_ONCE(nct_vrm_last_demand_ms) && READ_ONCE(nct_vrm_work_data)) {
        WRITE_ONCE(data->vrm_demand, true);
        schedule_work(&nct_vrm_now_work);
    }
}

static bool nct_vrm_prefetch_busy(void)
{
    return work_busy(&nct_vrm_prefetch_work.work);
}

/* Milliseconds until the armed prefetch starts: 0 if it is running or queued,
 * ~0UL if none is armed.
 */
static unsigned long nct_vrm_prefetch_timer_ms(void)
{
    unsigned busy = work_busy(&nct_vrm_prefetch_work.work);
    unsigned long at = READ_ONCE(nct_vrm_prefetch_work.timer.expires);
    unsigned long now = jiffies;

    if (!busy)
        return ~0UL;
    if ((busy & WORK_BUSY_RUNNING) || !time_after(at, now))
        return 0;
    return jiffies_to_msecs(at - now);
}

static void nct_vrm_arm_prefetch(unsigned long lead)
{
    spin_lock(&nct_vrm_prefetch_lock);
    nct_vrm_prefetch_state.arm_n++;
    nct_vrm_prefetch_state.last_delay_ms = lead;
    spin_unlock(&nct_vrm_prefetch_lock);
    mod_delayed_work(system_highpri_wq, &nct_vrm_prefetch_work, msecs_to_jiffies(lead));
}

/* demand: this read wants the 20 ms floor, not the 1 Hz background rate.
 * A steady reader prefetches. A fan hook must not cancel that timer.
 * full: the reader shows more than vrm_cpu (VOUT IOUT POUT), so the next
 * sample reads every word.
 */
static void nct_vrm_kick(struct nct6687_data* data, bool demand, bool full)
{
    struct nct_vrm_prefetch_plan plan;
    unsigned long now_ms, age_ms, timer_ms, lead = 0;
    ktime_t now;

    if (!READ_ONCE(nct_vrm_work_data))
        return;
    if (!demand) {
        if (!nct_vrm_recent(READ_ONCE(nct_vrm_last_demand_ms)))
            return;
        /* 1 Hz background only when no prefetch is already waiting.
         * Never the delayed work: that timer belongs to the hit path.
         * A pass over the stock channels lands here once per channel, so
         * do not wake a worker that would only find the sample young.
         */
        if (!nct_vrm_prefetch_busy() && nct_vrm_sample_age_ms() >= 1000)
            schedule_work(&nct_vrm_now_work);
        return;
    }
    now = ktime_get();
    now_ms = (unsigned long)ktime_to_ms(now);
    WRITE_ONCE(nct_vrm_last_demand_ms, now_ms ? now_ms : 1);
    if (full)
        nct_vrm_visit(&nct_vrm_full_visits, now_ms);
    age_ms = nct_vrm_sample_age_ms_at(now);
    timer_ms = nct_vrm_prefetch_timer_ms();
    spin_lock(&nct_vrm_prefetch_lock);
    plan = nct_vrm_prefetch_note(&nct_vrm_prefetch_state, now_ms, age_ms, timer_ms, 20);
    if (plan.delay_ms) {
        nct_vrm_prefetch_expect(&nct_vrm_prefetch_state);
        lead = nct_vrm_prefetch_lead_ms(&nct_vrm_prefetch_state, plan.delay_ms,
            plan.act == NCT_VRM_PREFETCH_NOW);
    }
    spin_unlock(&nct_vrm_prefetch_lock);
    if (lead)
        nct_vrm_arm_prefetch(lead);
    /* Never cancels the prefetch: it is a different work item. */
    if (plan.act == NCT_VRM_PREFETCH_NOW) {
        WRITE_ONCE(data->vrm_demand, true);
        schedule_work(&nct_vrm_now_work);
    }
}

static bool nct_vrm_mos_present(void);

/* Probe. nct6687_data is fresh from devm_kzalloc, so only what is not zero is
 * set here; the statics outlive a driver unbind and are cleared.
 */
static void nct_vrm_data_reset(struct nct6687_data* data, bool enabled)
{
    data->vrm_enabled = enabled;
    data->vrm_smbus_page = -1;
    data->ec08_enabled = nct_ec08_should_enable();
    nct_vrm_mos_ok = nct_vrm_mos_present();
    memset(nct_stock_seen_ms, 0, sizeof(nct_stock_seen_ms));
    nct_vrm_mux_logged = false;
    nct_vrm_last_demand_ms = 0;
    nct_vrm_stock_visits = (struct nct_vrm_visits){ 0 };
    nct_vrm_full_visits = (struct nct_vrm_visits){ 0 };
    nct_vrm_gt_visits = (struct nct_vrm_visits){ 0 };
    nct_vrm_full_ms = 0;
    nct_vrm_full_took_ms = 0;
    spin_lock(&nct_vrm_snap_lock);
    nct_vrm_snap = (struct nct_vrm_snap){ 0 };
    spin_unlock(&nct_vrm_snap_lock);
    spin_lock(&nct_vrm_prefetch_lock);
    nct_vrm_prefetch_state = (struct nct_vrm_prefetch){ 0 };
    spin_unlock(&nct_vrm_prefetch_lock);
    nct_vrm_busy_ns = 0;
    nct_vrm_busy_samples = 0;
    nct_vrm_busy_depth = 0;
    nct_vrm_start_first_us = 0;
}

/* VRM MOS: r257 stores only the current reading; min/max here are software hist
 * so sensors prints low/high.
 */
#define NCT_VRM_MOS_NR 100
#define NCT_VRM_CTRL_NR 101
#define NCT_VRM_FULL_NR 102
#define NCT_VRM_AGE_NR 103
#define NCT_VRM_AGE_AT_NR 104
#define NCT_VRM_PREFETCH_STATE_NR 105
#define NCT_VRM_BUSY_NS_NR 106

static bool nct_vrm_mos_present(void)
{
    return NCT6687_TEMP_ENABLED(NCT_VRM_MOS_CH) &&
        nct6687_temp_label[NCT_VRM_MOS_CH] &&
        !strcmp(nct6687_temp_label[NCT_VRM_MOS_CH], "VRM MOS");
}

static void nct_vrm_note_mos(struct nct6687_data* data)
{
    long mc;

    if (!nct_vrm_mos_ok)
        return;
    mc = READ_ONCE(data->temperature[NCT_VRM_MOS_CH]);
    spin_lock(&nct_vrm_snap_lock);
    nct_vrm_mos_note(&data->vrm_mos_hist_init, &data->vrm_mos_min,
        &data->vrm_mos_max, mc);
    nct_vrm_snap.mos_hist_init = data->vrm_mos_hist_init;
    nct_vrm_snap.mos_min = data->vrm_mos_min;
    nct_vrm_snap.mos_max = data->vrm_mos_max;
    spin_unlock(&nct_vrm_snap_lock);
}

/* From now until the next timed sample is done, or 0 without a rhythm. A reader
 * due within this time has to be served by the sample that starts now.
 */
static unsigned long nct_vrm_visit_lead_ms(void)
{
    unsigned long lead = 0;

    spin_lock(&nct_vrm_prefetch_lock);
    if (nct_vrm_prefetch_state.stable)
        /* The next one also starts late: 53 ms at the 95th percentile
         * under load (2026-12-24), so leave it the whole slack.
         */
        lead = nct_vrm_prefetch_state.interval_ms + NCT_VRM_PREFETCH_SLACK_MS +
            max(nct_vrm_full_took_ms, NCT_VRM_PREFETCH_DEFAULT_DUR_MS);
    spin_unlock(&nct_vrm_prefetch_lock);
    return lead;
}

/* Is the coming sample for a reader of more than vrm_cpu? A timed one is if
 * that reader is due before the next timed one is done. One started by a read
 * is if such a reader came since the last full sample. Session lock held.
 */
static bool nct_vrm_full_wanted(bool timed)
{
    unsigned long lead = timed ? nct_vrm_visit_lead_ms() : 0;

    if (lead)
        return nct_vrm_visit_ahead(&nct_vrm_full_visits, lead);
    return READ_ONCE(nct_vrm_full_visits.last_ms) >= nct_vrm_full_ms;
}

static bool nct_vrm_fast_rhythm(void)
{
    bool fast;

    spin_lock(&nct_vrm_prefetch_lock);
    fast = nct_vrm_prefetch_state.stable && nct_vrm_prefetch_state.interval_ms < NCT_VRM_GT_SPLIT_MS;
    spin_unlock(&nct_vrm_prefetch_lock);
    return fast;
}

/* Of the value readers see. ULONG_MAX: there is none. */
static unsigned long nct_vrm_gt_age_ms(void)
{
    unsigned long at;
    bool valid;

    spin_lock(&nct_vrm_snap_lock);
    valid = nct_vrm_snap.rail[1].valid;
    at = nct_vrm_snap.gt_at;
    spin_unlock(&nct_vrm_snap_lock);
    return valid ? jiffies_to_msecs(jiffies - at) : ULONG_MAX;
}

static bool nct_vrm_gt_read(struct nct6687_data* data)
{
    return nct_vrm_gt_session(data, HZ, (u8)(vrm_addr & 0xff), vrm_vout_exp);
}

/* The iGPU rail on its own. Session lock held. */
static void nct_vrm_gt_refresh(struct nct6687_data* data)
{
    nct_vrm_gt_read(data);
    nct_vrm_publish_snap(data, NCT_VRM_SAMPLE_NONE);
}

/* Next to a fast reader: after a CPU sample, if a reader of the iGPU rail is due
 * before the gap after the next one is over. Once per pass of that reader.
 */
static void nct_vrm_gt_between(struct nct6687_data* data)
{
    unsigned long gap = READ_ONCE(nct_vrm_gt_visits.gap_ms);

    if (!vrm_gt || !nct_vrm_fast_rhythm() ||
        !nct_vrm_visit_ahead(&nct_vrm_gt_visits, nct_vrm_visit_lead_ms()))
        return;
    mutex_lock(&nct_vrm_session_lock);
    if (nct_vrm_gt_age_ms() >= max(gap / 2, NCT_VRM_GT_SPLIT_MS))
        nct_vrm_gt_refresh(data);
    mutex_unlock(&nct_vrm_session_lock);
}

/* A read of the iGPU rail after nobody read it for a while. Like the stock
 * channels, it waits for a new value once (about a tenth of a second) and is not
 * shown the old one. Not while the bus or that rail is failing: then N/A at once.
 */
static void nct_vrm_gt_catch_up(struct nct6687_data* data)
{
    if (nct_vrm_gt_age_ms() <= NCT_VRM_GT_STALE_MS || READ_ONCE(data->vrm_fail_count) ||
        !nct_vrm_gt_due(data, HZ) || !READ_ONCE(nct_vrm_work_data))
        return;
    mutex_lock(&nct_vrm_session_lock);
    if (nct_vrm_gt_age_ms() > NCT_VRM_GT_STALE_MS)
        nct_vrm_gt_refresh(data);
    mutex_unlock(&nct_vrm_session_lock);
}

/* One refresh, then publish. demand: a reader or its prefetch timer wants it
 * (20 ms floor); otherwise 1 Hz, unless a read raised vrm_demand meanwhile.
 * True only when this call's EC sample ran and succeeded cleanly.
 */
static bool nct_vrm_refresh(struct nct6687_data* data, bool demand)
{
    unsigned long floor = msecs_to_jiffies(20);
    unsigned long start_ms;
    enum nct_vrm_sample_res res;

    mutex_lock(&nct_vrm_session_lock);
    if (demand)
        WRITE_ONCE(data->vrm_demand, true);
    data->vrm_want_full = nct_vrm_full_wanted(demand);
    start_ms = nct_vrm_mono_ms();
    res = nct_vrm_demand_session(data, HZ, floor ? floor : 1, (u8)(vrm_addr & 0xff),
        vrm_vout_exp);
    /* Before the publish and inside the time it took, so the prefetch leaves
     * room for both and they are equally fresh.
     */
    if (res == NCT_VRM_SAMPLE_FULL && vrm_gt && !nct_vrm_fast_rhythm() &&
        nct_vrm_recent(READ_ONCE(nct_vrm_gt_visits.last_ms)) && !nct_vrm_gt_read(data))
        res = NCT_VRM_SAMPLE_NONE;
    if (res == NCT_VRM_SAMPLE_FULL) {
        nct_vrm_full_ms = start_ms;
        nct_vrm_full_took_ms = nct_vrm_mono_ms() - start_ms;
    }
    if (data->vrm_mux_seen && !nct_vrm_mux_logged) {
        nct_vrm_mux_logged = true;
        pr_info("VRM eSIO SMBus master as the firmware left it: port/cfg 0x61=0x%02x speed 0x62=0x%02x; %s\n",
            data->vrm_mux_seen_cfg, data->vrm_mux_seen_baud,
            data->vrm_mux_kept ? "left as is (vrm_mux_keep)" : "forced to port 0, speed 0x03 for each refresh");
    }
    nct_vrm_publish_snap(data, res);
    if (res != NCT_VRM_SAMPLE_NONE)
        nct_vrm_busy_note_sample();
    mutex_unlock(&nct_vrm_session_lock);
    return res != NCT_VRM_SAMPLE_NONE;
}

/* One sample before the hwmon device is registered, so the first read is
 * not ENODATA. Same session as a demand refresh, including the stuck-START
 * budget. A miss drops the fail stamp so the next read retries at once.
 */
static void nct_vrm_prime(struct nct6687_data* data)
{
    if (!data->vrm_enabled)
        return;
    if (nct_vrm_refresh(data, true))
        return;
    data->vrm_fail_count = 0;
    data->vrm_gt_fails = 0;
    data->vrm_gt_fail_at = 0;
    data->vrm_last_updated = 0;
}

static bool nct_vrm_scan_allowed(struct nct6687_data* data);
static void nct_vrm_scan(struct nct6687_data* data);

/* prefetch: this run was the timed one, so chain the next period even if
 * the hit read never re-arms. now-work passes false and arms from the
 * read's burst instead.
 */
static void nct_vrm_run_sample(bool prefetch)
{
    struct nct6687_data* data = READ_ONCE(nct_vrm_work_data);
    unsigned long seq, lead, dur, interval;
    bool demanded, sampled;
    ktime_t t0;

    if (!data || !READ_ONCE(data->vrm_enabled))
        return;
    spin_lock(&nct_vrm_prefetch_lock);
    seq = nct_vrm_prefetch_state.burst_seq;
    if (prefetch)
        nct_vrm_prefetch_state.run_n++;
    if (prefetch && nct_vrm_prefetch_idle(&nct_vrm_prefetch_state, nct_vrm_mono_ms())) {
        nct_vrm_prefetch_state.skip_n++;
        spin_unlock(&nct_vrm_prefetch_lock);
        return;
    }
    spin_unlock(&nct_vrm_prefetch_lock);

    demanded = prefetch || READ_ONCE(data->vrm_demand);
    t0 = ktime_get();
    sampled = nct_vrm_refresh(data, prefetch);
    dur = (unsigned long)ktime_ms_delta(ktime_get(), t0);
    if (!dur)
        dur = 1;

    spin_lock(&nct_vrm_prefetch_lock);
    if (sampled)
        nct_vrm_prefetch_note_duration(&nct_vrm_prefetch_state, dur);
    else if (prefetch)
        nct_vrm_prefetch_state.skip_n++;
    /* A chained prefetch already keeps its phase. Taking the slack off that
     * too ran the chain every interval - 80 ms: at a 200 ms reader, a sample
     * every ~120 ms, two per read (measured 2026-11-08).
     */
    lead = 0;
    if (sampled && prefetch) {
        /* The read this sample was for came before it was done. Time the next
         * one from that read: keeping this one's phase missed the reads after
         * it too, 15 in a row until it was well off (2026-12-24). A fast
         * reader is back on time by itself, and the slack would cost it samples.
         */
        if (!nct_vrm_prefetch_state.expect &&
            nct_vrm_prefetch_state.interval_ms >= NCT_VRM_PREFETCH_CAREFUL_MS) {
            lead = nct_vrm_prefetch_delay_ms(&nct_vrm_prefetch_state, nct_vrm_mono_ms(), 20);
            lead = nct_vrm_prefetch_lead_ms(&nct_vrm_prefetch_state, lead, false);
        }
        if (!lead)
            lead = nct_vrm_prefetch_chain_ms(&nct_vrm_prefetch_state, dur);
    } else if (sampled && demanded && nct_vrm_prefetch_state.burst_seq == seq) {
        lead = nct_vrm_prefetch_delay_ms(&nct_vrm_prefetch_state, nct_vrm_mono_ms(), 20);
        lead = nct_vrm_prefetch_lead_ms(&nct_vrm_prefetch_state, lead, false);
    }
    if (lead)
        nct_vrm_prefetch_expect(&nct_vrm_prefetch_state);
    interval = nct_vrm_prefetch_state.interval_ms;
    spin_unlock(&nct_vrm_prefetch_lock);
    /* The prefetch work is running, so it is "busy"; it still has to arm
     * the next period. A now-work must not move a timer the read already set.
     */
    if (lead && (prefetch || !nct_vrm_prefetch_busy()))
        nct_vrm_arm_prefetch(lead);
    /* Scan the fans and temperatures too when their reader comes back before
     * the next prefetch, so they are as fresh as the VRM values and need no
     * worker of their own. Not if update_lock is taken: a fan write holds it
     * across sleeps, and the next VRM sample must not wait for that.
     */
    if (sampled && nct_vrm_scan_allowed(data) &&
        nct_vrm_visit_ahead(&nct_vrm_stock_visits, interval + NCT_VRM_PREFETCH_BURST_MS) &&
        mutex_trylock(&data->update_lock)) {
        nct_vrm_scan(data);
        mutex_unlock(&data->update_lock);
    }
    if (sampled)
        nct_vrm_gt_between(data);
}

static void nct_vrm_now_work_fn(struct work_struct* work)
{
    (void)work;
    nct_vrm_run_sample(false);
}

static void nct_vrm_prefetch_work_fn(struct work_struct* work)
{
    (void)work;
    nct_vrm_run_sample(true);
}

/* MSI MS-7D89 EC page-0x08 sensors: CPU SA (0x840/0x841) and Water Flow
 * (0x850/0x851). Piggybacks on the 1 Hz stock sensor refresh under update_lock;
 * each pair holds EC_io_lock atomically and never touches the PMBus mailbox.
 */
static void nct_ec08_update(struct nct6687_data* data)
{
    u16 hi, lo;
    long sa_mv = 0, flow_ml = 0;
    bool sa_ok, flow_ok = false;

    nct6687_read_pair(data, NCT_EC08_REG_CPU_SA, &hi, &lo);
    sa_ok = nct_ec08_decode_sa_mv(hi, lo, &sa_mv);

    if (!data->ec08_flow_hidden) {
        nct6687_read_pair(data, NCT_EC08_REG_WATER_FLOW, &hi, &lo);
        flow_ok = nct_ec08_decode_flow_ml_min(hi, lo, &flow_ml);
    }

    spin_lock(&nct_vrm_snap_lock);
    data->ec08_sa_valid = sa_ok;
    if (sa_ok)
        data->ec08_sa_mv = sa_mv;
    data->ec08_flow_valid = flow_ok;
    if (flow_ok)
        data->ec08_flow_ml_min = flow_ml;
    spin_unlock(&nct_vrm_snap_lock);
}

/* Stock scans are at least this far apart. 1 Hz, with an eighth of a second
 * of slack: a reader that polls every second comes back a few ms less than HZ
 * after the last scan finished, and a strict HZ sent it away with the old
 * values every other time. A reader seen to poll every 400 ms or slower gets
 * one scan per poll, so the limit for it is that 400 ms.
 */
#define NCT_VRM_SCAN_EVERY (HZ - HZ / 8)
#define NCT_VRM_SCAN_PER_POLL_MS 400UL

static bool nct_vrm_scan_older_than(struct nct6687_data* data, unsigned long age)
{
    return !smp_load_acquire(&data->valid) ||
        time_after(jiffies, READ_ONCE(data->last_updated) + age);
}

static bool nct_vrm_scan_allowed(struct nct6687_data* data)
{
    return nct_vrm_scan_older_than(data,
        READ_ONCE(nct_vrm_stock_visits.gap_ms) >= NCT_VRM_SCAN_PER_POLL_MS ?
            msecs_to_jiffies(NCT_VRM_SCAN_PER_POLL_MS) : NCT_VRM_SCAN_EVERY);
}

/* Fans, temperatures, voltages and the EC page-0x08 pair. Caller holds
 * update_lock. Runs on a worker so a reader never takes EC_io_lock while a
 * PAGE sample holds it.
 */
static void nct_vrm_scan(struct nct6687_data* data)
{
    nct6687_update_voltage(data);
    nct6687_update_temperatures(data);
    nct6687_update_fans(data);
    if (data->ec08_enabled)
        nct_ec08_update(data);
    if (data->vrm_enabled)
        nct_vrm_note_mos(data);
    WRITE_ONCE(data->last_updated, jiffies);
    smp_store_release(&data->valid, true);
}

static void nct_vrm_refresh_sensors(struct nct6687_data* data)
{
    mutex_lock(&data->update_lock);
    if (nct_vrm_scan_allowed(data))
        nct_vrm_scan(data);
    mutex_unlock(&data->update_lock);
}

/* For nct6687_read_hwmon: note the read, start what is due, and make sure the
 * value is one that scans keep fresh. If it is not, read it now. That can wait
 * for a VRM sample to finish, once a minute at most.
 */
static struct nct6687_data* nct6687_update_channel(struct device* dev,
    enum hwmon_sensor_types type, int channel)
{
    struct nct6687_data* data = dev_get_drvdata(dev);
    unsigned long* seen = nct_stock_seen(type, channel);
    unsigned long now_ms = nct_vrm_mono_ms();
    bool fresh = nct_stock_fresh(seen, now_ms);

    WRITE_ONCE(*seen, now_ms ? now_ms : 1);
    nct6687_update_vrm(data);
    if (fresh)
        return data;
    mutex_lock(&data->update_lock);
    nct_stock_only = seen;
    if (type == hwmon_temp)
        nct6687_update_temperatures(data);
    else if (type == hwmon_in)
        nct6687_update_voltage(data);
    else
        nct6687_update_fans(data);
    nct_stock_only = NULL;
    mutex_unlock(&data->update_lock);
    return data;
}

static void nct_vrm_sensor_work_fn(struct work_struct* work)
{
    struct nct6687_data* data = READ_ONCE(nct_vrm_work_data);

    (void)work;
    if (!data)
        return;
    nct_vrm_refresh_sensors(data);
}

static void nct_vrm_schedule_sensors(struct nct6687_data* data)
{
    if (!READ_ONCE(nct_vrm_work_data))
        return;
    nct_vrm_visit(&nct_vrm_stock_visits, nct_vrm_mono_ms());
    /* With a prefetch armed, that scans in time for the next pass. Without
     * one, this read has to start it.
     */
    if (nct_vrm_scan_older_than(data, NCT_VRM_SCAN_EVERY) ||
        (!nct_vrm_prefetch_busy() && nct_vrm_scan_allowed(data)))
        schedule_work(&nct_vrm_sensor_work);
}

static void nct6687_update_vrm(struct nct6687_data* data)
{
    /* Always, including vrm=0. The reader must not scan the EC itself. */
    nct_vrm_schedule_sensors(data);
    if (!data->vrm_enabled)
        return;

    /* Background hook. Demand flag stays clear, so the session keeps 1 Hz.
     * Do not sample here: a fan read must not block on the mailbox.
     */
    nct_vrm_kick(data, false, true);
}

/* The VRM group is registered only with vrm=1 (splice patch, probe), so none of
 * its show functions checks vrm_enabled.
 */
static ssize_t vrm_cpu_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct nct6687_data* data = dev_get_drvdata(dev);
    long vout = 0, iout = 0, pout = 0;
    bool ok;

    (void)attr;
    /* Cached PAGE sample. The refresh runs in a workqueue. Do not call
     * nct6687_update_device: that walks every fan, temp, and volt.
     */
    ok = nct_vrm_snap_read_cpu(&vout, &iout, &pout);
    nct_vrm_kick(data, true, false);
    if (!ok)
        return -ENODATA;
    return sysfs_emit(buf, "%ld %ld %ld\n", vout, iout, pout);
}

/* VOUT VIN IOUT IIN POUT PIN from the cached CPU rail. */
static ssize_t vrm_cpu_full_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct nct6687_data* data = dev_get_drvdata(dev);
    long vals[NCT_VRM_NMETRIC];
    bool ok;

    (void)attr;
    ok = nct_vrm_snap_read_cpu_full(vals);
    nct_vrm_kick(data, true, true);
    if (!ok)
        return -ENODATA;
    return nct_vrm_format_cpu_full(buf, vals);
}

/*
 * One row per hwmon channel: (PAGE, metric) into data->vrm_rail.
 * nct_vrm_show / is_visible key off SENSOR_DEVICE_ATTR_2 nr=channel,
 * index=stat. PAGE 1 rows are hidden unless vrm_gt.
 */
enum nct_vrm_stat {
    NCT_VRM_INPUT,
    NCT_VRM_MIN,
    NCT_VRM_MAX,
    NCT_VRM_LABEL,
};

enum nct_vrm_ch {
    NCT_VRM_CPU_VOUT,
    NCT_VRM_CPU_VIN,
    NCT_VRM_CPU_IOUT,
    NCT_VRM_CPU_IIN,
    NCT_VRM_CPU_POUT,
    NCT_VRM_CPU_PIN,
    NCT_VRM_CPU_EFF,
    NCT_VRM_CPU_TEMP,
    NCT_VRM_GT_VOUT,
    NCT_VRM_GT_VIN,
    NCT_VRM_GT_IOUT,
    NCT_VRM_GT_IIN,
    NCT_VRM_GT_POUT,
    NCT_VRM_GT_PIN,
    NCT_VRM_GT_TEMP,
};

struct nct_vrm_chan {
    const char* label;
    u8 page;
    u8 metric; /* enum nct_vrm_metric */
};

static const struct nct_vrm_chan nct_vrm_chans[] = {
    [NCT_VRM_CPU_VOUT] = { "VRM VOUT", 0, NCT_VRM_VOUT },
    [NCT_VRM_CPU_VIN] = { "VRM VIN", 0, NCT_VRM_VIN },
    [NCT_VRM_CPU_IOUT] = { "VRM IOUT", 0, NCT_VRM_IOUT },
    [NCT_VRM_CPU_IIN] = { "VRM IIN", 0, NCT_VRM_IIN },
    [NCT_VRM_CPU_POUT] = { "VRM POUT", 0, NCT_VRM_POUT },
    [NCT_VRM_CPU_PIN] = { "VRM PIN", 0, NCT_VRM_PIN },
    [NCT_VRM_CPU_EFF] = { "VRM EFFICIENCY", 0, NCT_VRM_EFF },
    [NCT_VRM_CPU_TEMP] = { "VRM TEMP", 0, NCT_VRM_TEMP },
    [NCT_VRM_GT_VOUT] = { "VRM GT VOUT", 1, NCT_VRM_VOUT },
    [NCT_VRM_GT_VIN] = { "VRM GT VIN", 1, NCT_VRM_VIN },
    [NCT_VRM_GT_IOUT] = { "VRM GT IOUT", 1, NCT_VRM_IOUT },
    [NCT_VRM_GT_IIN] = { "VRM GT IIN", 1, NCT_VRM_IIN },
    [NCT_VRM_GT_POUT] = { "VRM GT POUT", 1, NCT_VRM_POUT },
    [NCT_VRM_GT_PIN] = { "VRM GT PIN", 1, NCT_VRM_PIN },
    [NCT_VRM_GT_TEMP] = { "VRM GT TEMP", 1, NCT_VRM_TEMP },
};

static int nct_vrm_snap_read_chan(const struct nct_vrm_chan* ch, int stat, long* val)
{
    const struct nct_vrm_rail* r;
    int rc = 0;

    spin_lock(&nct_vrm_snap_lock);
    if (ch->metric == NCT_VRM_EFF) {
        if (stat != NCT_VRM_INPUT)
            rc = -EINVAL;
        else if (nct_vrm_snap.eff_n < NCT_VRM_EFF_MIN_N ||
            !nct_vrm_eff_publish(nct_vrm_snap.eff_init, nct_vrm_snap.eff_pout_uw,
                nct_vrm_snap.eff_pin_uw, val))
            rc = -ENODATA;
    } else {
        r = &nct_vrm_snap.rail[ch->page];
        switch (stat) {
        case NCT_VRM_INPUT:
            if (!r->valid)
                rc = -ENODATA;
            else
                *val = ch->page ? r->val[ch->metric] : nct_vrm_snap.cpu_full[ch->metric];
            break;
        case NCT_VRM_MIN:
            if (!nct_vrm_publish_hist(r->valid, nct_vrm_rail_hist_ready(r, ch->metric)))
                rc = -ENODATA;
            else
                *val = r->min[ch->metric];
            break;
        case NCT_VRM_MAX:
            if (!nct_vrm_publish_hist(r->valid, nct_vrm_rail_hist_ready(r, ch->metric)))
                rc = -ENODATA;
            else
                *val = r->max[ch->metric];
            break;
        default:
            rc = -EINVAL;
            break;
        }
    }
    spin_unlock(&nct_vrm_snap_lock);
    return rc;
}

static ssize_t nct_vrm_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct sensor_device_attribute_2* sattr = to_sensor_dev_attr_2(attr);
    const struct nct_vrm_chan* ch;
    struct nct6687_data* data;
    long val = 0;
    int rc;

    if (sattr->nr >= ARRAY_SIZE(nct_vrm_chans))
        return -EINVAL;
    ch = &nct_vrm_chans[sattr->nr];

    if (sattr->index == NCT_VRM_LABEL)
        return sysfs_emit(buf, "%s\n", ch->label);

    data = dev_get_drvdata(dev);

    /* pwm9, read-only, no _enable. This sensors divides the count by 2
     * and prints "%", so 100% is 200. pwm1–pwm8 are the fan duties.
     * libsensors 3.6.2 keeps 4 chars of a pwm name, so pwm10 would alias
     * pwm1. No GT efficiency channel.
     * The snap is one publish. eff_publish reads two smoothed powers.
     */
    if (ch->page) {
        nct_vrm_visit(&nct_vrm_gt_visits, nct_vrm_mono_ms());
        nct_vrm_gt_catch_up(data);
    }
    rc = nct_vrm_snap_read_chan(ch, sattr->index, &val);
    nct_vrm_kick(data, true, true);
    if (rc)
        return rc;
    return sysfs_emit(buf, "%ld\n", val);
}

/* Live age of the published sample. Not a demand read: no kick, no cadence. */
static ssize_t vrm_sample_age_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    unsigned long age;

    (void)dev;
    (void)attr;
    age = nct_vrm_sample_age_ms();
    if (age == ULONG_MAX)
        return -ENODATA;
    return sysfs_emit(buf, "%lu\n", age);
}

/* Age the latest demand burst saw, frozen then. A debug read does not move it. */
static ssize_t vrm_sample_age_at_read_show(struct device* dev, struct device_attribute* attr,
    char* buf)
{
    unsigned long age;
    bool valid;

    (void)dev;
    (void)attr;
    spin_lock(&nct_vrm_prefetch_lock);
    valid = nct_vrm_prefetch_state.age_at_read_valid;
    age = nct_vrm_prefetch_state.age_at_read_ms;
    spin_unlock(&nct_vrm_prefetch_lock);
    if (!valid)
        return -ENODATA;
    return sysfs_emit(buf, "%lu\n", age);
}

/* prefetch|fallback|learning and the learned interval in ms. Not a demand read. */
static ssize_t vrm_prefetch_state_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    unsigned long interval, dur, dly;
    unsigned stable, arm, run, skip;
    enum nct_vrm_prefetch_act act;
    const char* mode = "learning";

    (void)dev;
    (void)attr;
    spin_lock(&nct_vrm_prefetch_lock);
    act = nct_vrm_prefetch_state.last_act;
    interval = nct_vrm_prefetch_state.interval_ms;
    dur = nct_vrm_prefetch_state.duration_ms;
    stable = nct_vrm_prefetch_state.stable;
    arm = nct_vrm_prefetch_state.arm_n;
    run = nct_vrm_prefetch_state.run_n;
    skip = nct_vrm_prefetch_state.skip_n;
    dly = nct_vrm_prefetch_state.last_delay_ms;
    spin_unlock(&nct_vrm_prefetch_lock);
    if (act == NCT_VRM_PREFETCH_LATER)
        mode = "prefetch";
    else if (act == NCT_VRM_PREFETCH_NOW)
        mode = "fallback";
    return sysfs_emit(buf, "%s %lu dur=%lu st=%u arm=%u run=%u skip=%u dly=%lu\n",
        mode, interval, dur, stable, arm, run, skip, dly);
}

/* Cumulative busy ns, then how many refreshes that covers. Not a demand read. */
static ssize_t vrm_busy_ns_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    (void)dev;
    (void)attr;
    return sysfs_emit(buf, "%llu %llu\n",
        (unsigned long long)READ_ONCE(nct_vrm_busy_ns),
        (unsigned long long)READ_ONCE(nct_vrm_busy_samples));
}

#define NCT_VRM_ATTR(_name, _show, _ch, _stat) \
    static SENSOR_DEVICE_ATTR_2(_name, 0444, _show, NULL, _ch, _stat)
/* One hwmon channel: input, label, low, high. The low and high suffixes differ
 * for power: sensors prints input_lowest and input_highest before power min and
 * max, prints those two max-then-min, and has no power "low" label.
 */
#define NCT_VRM_CHAN(_p, _show, _ch, _lo, _hi) \
    NCT_VRM_ATTR(_p##_input, _show, _ch, NCT_VRM_INPUT); \
    NCT_VRM_ATTR(_p##_label, _show, _ch, NCT_VRM_LABEL); \
    NCT_VRM_ATTR(_p##_##_lo, _show, _ch, NCT_VRM_MIN); \
    NCT_VRM_ATTR(_p##_##_hi, _show, _ch, NCT_VRM_MAX)
#define NCT_VRM_PTR(_name) &sensor_dev_attr_##_name.dev_attr.attr
#define NCT_VRM_CHAN_PTRS(_p, _lo, _hi) \
    NCT_VRM_PTR(_p##_input), NCT_VRM_PTR(_p##_label), \
        NCT_VRM_PTR(_p##_##_lo), NCT_VRM_PTR(_p##_##_hi)

NCT_VRM_ATTR(vrm_cpu, vrm_cpu_show, NCT_VRM_CPU_VOUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(vrm_cpu_full, vrm_cpu_full_show, NCT_VRM_FULL_NR, NCT_VRM_INPUT);
NCT_VRM_ATTR(vrm_sample_age, vrm_sample_age_show, NCT_VRM_AGE_NR, NCT_VRM_INPUT);
NCT_VRM_ATTR(vrm_sample_age_at_read, vrm_sample_age_at_read_show, NCT_VRM_AGE_AT_NR, NCT_VRM_INPUT);
NCT_VRM_ATTR(vrm_prefetch_state, vrm_prefetch_state_show, NCT_VRM_PREFETCH_STATE_NR, NCT_VRM_INPUT);
NCT_VRM_ATTR(vrm_busy_ns, vrm_busy_ns_show, NCT_VRM_BUSY_NS_NR, NCT_VRM_INPUT);
NCT_VRM_CHAN(in20, nct_vrm_show, NCT_VRM_CPU_VOUT, min, max);
NCT_VRM_CHAN(in21, nct_vrm_show, NCT_VRM_CPU_VIN, min, max);
NCT_VRM_CHAN(curr1, nct_vrm_show, NCT_VRM_CPU_IOUT, min, max);
NCT_VRM_CHAN(curr3, nct_vrm_show, NCT_VRM_CPU_IIN, min, max);
NCT_VRM_CHAN(power1, nct_vrm_show, NCT_VRM_CPU_POUT, input_lowest, input_highest);
NCT_VRM_CHAN(power3, nct_vrm_show, NCT_VRM_CPU_PIN, input_lowest, input_highest);
NCT_VRM_ATTR(pwm9, nct_vrm_show, NCT_VRM_CPU_EFF, NCT_VRM_INPUT);
NCT_VRM_ATTR(pwm9_label, nct_vrm_show, NCT_VRM_CPU_EFF, NCT_VRM_LABEL);
NCT_VRM_CHAN(temp20, nct_vrm_show, NCT_VRM_CPU_TEMP, min, max);
NCT_VRM_CHAN(in22, nct_vrm_show, NCT_VRM_GT_VOUT, min, max);
NCT_VRM_CHAN(in23, nct_vrm_show, NCT_VRM_GT_VIN, min, max);
NCT_VRM_CHAN(curr2, nct_vrm_show, NCT_VRM_GT_IOUT, min, max);
NCT_VRM_CHAN(curr4, nct_vrm_show, NCT_VRM_GT_IIN, min, max);
NCT_VRM_CHAN(power2, nct_vrm_show, NCT_VRM_GT_POUT, input_lowest, input_highest);
NCT_VRM_CHAN(power4, nct_vrm_show, NCT_VRM_GT_PIN, input_lowest, input_highest);
NCT_VRM_CHAN(temp21, nct_vrm_show, NCT_VRM_GT_TEMP, min, max);

static int nct_vrm_snap_read_ctrl(int stat, long* val)
{
    int rc = 0;

    spin_lock(&nct_vrm_snap_lock);
    switch (stat) {
    case NCT_VRM_INPUT:
        if (!nct_vrm_snap.ctrl_valid)
            rc = -ENODATA;
        else
            *val = nct_vrm_snap.ctrl_mc;
        break;
    case NCT_VRM_MIN:
    case NCT_VRM_MAX:
        if (!nct_vrm_publish_hist(nct_vrm_snap.ctrl_valid, nct_vrm_snap.ctrl_hist_init))
            rc = -ENODATA;
        else
            *val = stat == NCT_VRM_MAX ? nct_vrm_snap.ctrl_max : nct_vrm_snap.ctrl_min;
        break;
    default:
        rc = -EINVAL;
        break;
    }
    spin_unlock(&nct_vrm_snap_lock);
    return rc;
}

static ssize_t nct_vrm_ctrl_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct sensor_device_attribute_2* sattr = to_sensor_dev_attr_2(attr);
    struct nct6687_data* data;
    long val = 0;
    int rc;

    if (sattr->index == NCT_VRM_LABEL)
        return sysfs_emit(buf, "VRM CONTROLLER\n");

    data = dev_get_drvdata(dev);
    rc = nct_vrm_snap_read_ctrl(sattr->index, &val);
    nct_vrm_kick(data, true, true);
    if (rc)
        return rc;
    return sysfs_emit(buf, "%ld\n", val);
}

NCT_VRM_CHAN(temp22, nct_vrm_ctrl_show, NCT_VRM_CTRL_NR, min, max);

static struct nct6687_data* nct6687_update_device(struct device* dev);

static ssize_t nct_vrm_mos_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct sensor_device_attribute_2* sattr = to_sensor_dev_attr_2(attr);
    long val = 0;

    /* Stock scan, then the cached thermistor hist. Not a VRM demand. */
    nct6687_update_device(dev);
    if (!nct_vrm_snap_read_mos(sattr->index == NCT_VRM_MAX, &val))
        return -ENODATA;
    return sysfs_emit(buf, "%ld\n", val);
}

NCT_VRM_ATTR(temp3_min, nct_vrm_mos_show, NCT_VRM_MOS_NR, NCT_VRM_MIN);
NCT_VRM_ATTR(temp3_max, nct_vrm_mos_show, NCT_VRM_MOS_NR, NCT_VRM_MAX);

static umode_t nct6687_vrm_attr_is_visible(struct kobject* kobj,
    struct attribute* attr, int idx)
{
    struct sensor_device_attribute_2* sattr =
        container_of(attr, struct sensor_device_attribute_2, dev_attr.attr);

    (void)kobj;
    (void)idx;
    if (sattr->nr == NCT_VRM_MOS_NR)
        return nct_vrm_mos_present() ? 0444 : 0;
    if (sattr->nr >= ARRAY_SIZE(nct_vrm_chans))
        return 0444;
    if (nct_vrm_chans[sattr->nr].page == 1 && !vrm_gt)
        return 0;
    return 0444;
}

static struct attribute* nct6687_vrm_attrs[] = {
    NCT_VRM_PTR(vrm_cpu),
    NCT_VRM_PTR(vrm_cpu_full),
    NCT_VRM_PTR(vrm_sample_age),
    NCT_VRM_PTR(vrm_sample_age_at_read),
    NCT_VRM_PTR(vrm_prefetch_state),
    NCT_VRM_PTR(vrm_busy_ns),
    NCT_VRM_CHAN_PTRS(in20, min, max),
    NCT_VRM_CHAN_PTRS(in21, min, max),
    NCT_VRM_CHAN_PTRS(curr1, min, max),
    NCT_VRM_CHAN_PTRS(curr3, min, max),
    NCT_VRM_CHAN_PTRS(power1, input_lowest, input_highest),
    NCT_VRM_CHAN_PTRS(power3, input_lowest, input_highest),
    NCT_VRM_PTR(pwm9),
    NCT_VRM_PTR(pwm9_label),
    NCT_VRM_CHAN_PTRS(temp20, min, max),
    NCT_VRM_CHAN_PTRS(temp22, min, max),
    NCT_VRM_PTR(temp3_min),
    NCT_VRM_PTR(temp3_max),
    NCT_VRM_CHAN_PTRS(in22, min, max),
    NCT_VRM_CHAN_PTRS(in23, min, max),
    NCT_VRM_CHAN_PTRS(curr2, min, max),
    NCT_VRM_CHAN_PTRS(curr4, min, max),
    NCT_VRM_CHAN_PTRS(power2, input_lowest, input_highest),
    NCT_VRM_CHAN_PTRS(power4, input_lowest, input_highest),
    NCT_VRM_CHAN_PTRS(temp21, min, max),
    NULL,
};

static const struct attribute_group nct6687_vrm_group = {
    .attrs = nct6687_vrm_attrs,
    .is_visible = nct6687_vrm_attr_is_visible,
};

/* MSI MS-7D89 EC page-0x08 sysfs group:
 *   in24_input / in24_label   "CPU SA"     (mV, standard hwmon voltage)
 *   flow1_input / flow1_label "Water Flow" (mL/min, custom hwmon-style attr)
 * Lives in its own extra_groups slot so it works independently of vrm=0/1.
 */
enum nct_ec08_ch {
    NCT_EC08_CPU_SA,
    NCT_EC08_WATER_FLOW,
};

static ssize_t nct_ec08_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct sensor_device_attribute_2* sattr = to_sensor_dev_attr_2(attr);
    struct nct6687_data* data;
    bool valid = false;
    long val = 0;

    if (sattr->index == NCT_VRM_LABEL) {
        if (sattr->nr == NCT_EC08_CPU_SA)
            return sysfs_emit(buf, "CPU SA\n");
        if (sattr->nr == NCT_EC08_WATER_FLOW)
            return sysfs_emit(buf, "Water Flow\n");
        return -EINVAL;
    }

    /* Stock 1 Hz scan, not a VRM PMBus demand. */
    data = nct6687_update_device(dev);
    if (!data->ec08_enabled)
        return -ENODATA;

    spin_lock(&nct_vrm_snap_lock);
    if (sattr->nr == NCT_EC08_CPU_SA) {
        valid = data->ec08_sa_valid;
        val = data->ec08_sa_mv;
    } else if (sattr->nr == NCT_EC08_WATER_FLOW) {
        valid = data->ec08_flow_valid;
        val = data->ec08_flow_ml_min;
    }
    spin_unlock(&nct_vrm_snap_lock);

    if (!valid)
        return -ENODATA;
    return sysfs_emit(buf, "%ld\n", val);
}

NCT_VRM_ATTR(in24_input, nct_ec08_show, NCT_EC08_CPU_SA, NCT_VRM_INPUT);
NCT_VRM_ATTR(in24_label, nct_ec08_show, NCT_EC08_CPU_SA, NCT_VRM_LABEL);
NCT_VRM_ATTR(flow1_input, nct_ec08_show, NCT_EC08_WATER_FLOW, NCT_VRM_INPUT);
NCT_VRM_ATTR(flow1_label, nct_ec08_show, NCT_EC08_WATER_FLOW, NCT_VRM_LABEL);

static struct attribute* nct6687_ec08_attrs[] = {
    NCT_VRM_PTR(in24_input),
    NCT_VRM_PTR(in24_label),
    NCT_VRM_PTR(flow1_input),
    NCT_VRM_PTR(flow1_label),
    NULL,
};

static umode_t nct6687_ec08_attr_is_visible(struct kobject* kobj,
    struct attribute* attr, int idx)
{
    struct device* dev = kobj_to_dev(kobj);
    struct nct6687_data* data = dev_get_drvdata(dev);
    struct sensor_device_attribute_2* sattr =
        container_of(attr, struct sensor_device_attribute_2, dev_attr.attr);

    (void)idx;
    if (!data || !data->ec08_enabled)
        return 0;
    /* Hide Water Flow when probe saw raw13 == 0x1FFF (0xFF/0xF8..0xFF, unattached). */
    if (sattr->nr == NCT_EC08_WATER_FLOW && !data->ec08_flow_valid) {
        data->ec08_flow_hidden = true;
        return 0;
    }
    return 0444;
}

static const struct attribute_group nct6687_ec08_group = {
    .attrs = nct6687_ec08_attrs,
    .is_visible = nct6687_ec08_attr_is_visible,
};
