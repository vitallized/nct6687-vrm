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
 * 2, 4, 8, 16 = mailbox shortcuts (keep ctrl, keep proto/addr, no CLEAR
 * pulse, one-write START), which turn themselves off after one failed
 * sample. 0 is the access pattern of every earlier release.
 */
static int vrm_fast;
module_param(vrm_fast, int, 0444);
MODULE_PARM_DESC(vrm_fast, "eSIO access bits: 1 no port pause, 2 keep ctrl, 4 keep proto/addr, 8 no CLEAR pulse, 16 one-write START (default 0)");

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

static bool nct_vrm_claim_full(struct nct6687_data* data)
{
    return xchg(&data->vrm_demand_full, false);
}

static unsigned nct_vrm_fast_mode(void)
{
    /* NOPAUSE | KEEP_CTRL | KEEP_SETUP | NO_CLEAR | ONE_START; the mailbox header comes later. */
    return (unsigned)vrm_fast & 0x1fu;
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

/* What a sysfs read is allowed to see. Published once, at the end of a
 * refresh, so a reader never waits on the mailbox and never tears a rail.
 */
struct nct_vrm_snap {
    struct nct_vrm_rail rail[2];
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

static bool nct_vrm_mos_ok;
/* Background (fan/temp reads) keeps VRM sampling at 1 Hz only while a VRM
 * attribute was read this recently. A fan daemon or desktop widget that
 * never shows VRM values then costs no PMBus traffic.
 */
#define NCT_VRM_BG_HOLD_MS 10000UL
static unsigned long nct_vrm_last_demand_ms;

static void nct_vrm_publish_snap(struct nct6687_data* data, bool stamped)
{
    spin_lock(&nct_vrm_snap_lock);
    memcpy(nct_vrm_snap.rail, data->vrm_rail, sizeof(nct_vrm_snap.rail));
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
    if (stamped)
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
        memcpy(out, nct_vrm_snap.rail[0].val, sizeof(nct_vrm_snap.rail[0].val));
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
    if (READ_ONCE(nct_vrm_work_data)) {
        /* Force a fresh 1 Hz stock + EC page-0x08 scan after resume. */
        WRITE_ONCE(data->valid, false);
        schedule_work(&nct_vrm_sensor_work);
    }
    if (!data->vrm_enabled)
        return;
    mutex_lock(&nct_vrm_session_lock);
    nct_vrm_invalidate_smbus(data);
    data->vrm_mux_hold = false;
    data->vrm_rail[0].valid = false;
    data->vrm_rail[1].valid = false;
    data->vrm_ctrl_valid = false;
    data->vrm_last_updated = 0;
    data->vrm_last_read = 0;
    data->vrm_full_at = 0;
    data->vrm_fail_count = 0;
    nct_vrm_eff_reset(&data->vrm_eff_init);
    data->vrm_eff_n = 0;
    nct_vrm_publish_snap(data, false);
    mutex_unlock(&nct_vrm_session_lock);
    spin_lock(&nct_vrm_prefetch_lock);
    nct_vrm_prefetch_state.expect = false;
    nct_vrm_prefetch_state.burst_open = false;
    nct_vrm_prefetch_state.have_burst = false;
    spin_unlock(&nct_vrm_prefetch_lock);
    if (READ_ONCE(nct_vrm_last_demand_ms) && READ_ONCE(nct_vrm_work_data)) {
        WRITE_ONCE(data->vrm_demand, true);
        schedule_work(&nct_vrm_now_work);
    }
}

/* Timer plus a highpri queue still lands late. Start this much sooner than
 * the 40 ms margin so the sample is done before the next poll, then the
 * early-arrival correction pulls a prompt timer back in.
 */
#define NCT_VRM_PREFETCH_SLACK_MS 80UL

static bool nct_vrm_prefetch_busy(void)
{
    return delayed_work_pending(&nct_vrm_prefetch_work) ||
        work_busy(&nct_vrm_prefetch_work.work);
}

/* chain: the prefetch that just ran arms the next one interval - duration
 * after it finished, which already keeps its phase. Taking the slack off
 * that too ran the chain every interval - 80 ms: at a 200 ms reader, a
 * sample every ~120 ms, two per read (measured 2026-11-08).
 */
static void nct_vrm_arm_prefetch(unsigned long delay_ms, bool chain)
{
    unsigned long lead = delay_ms;

    if (!chain && lead > NCT_VRM_PREFETCH_SLACK_MS)
        lead -= NCT_VRM_PREFETCH_SLACK_MS;
    spin_lock(&nct_vrm_prefetch_lock);
    nct_vrm_prefetch_state.arm_n++;
    nct_vrm_prefetch_state.last_delay_ms = lead;
    spin_unlock(&nct_vrm_prefetch_lock);
    mod_delayed_work(system_highpri_wq, &nct_vrm_prefetch_work, msecs_to_jiffies(lead));
}

static void nct_vrm_arm_now(void)
{
    /* Do not cancel the prefetch timer. A fallback read used to kill the
     * sample that was about to make the next read fresh.
     */
    schedule_work(&nct_vrm_now_work);
}

/* demand: this read wants the 20 ms floor, not the 1 Hz background rate.
 * A steady reader prefetches. A fan hook must not cancel that timer.
 * full: the reader shows more than vrm_cpu (VOUT IOUT POUT), so the next
 * sample reads every word.
 */
static void nct_vrm_kick(struct nct6687_data* data, bool demand, bool full)
{
    struct nct_vrm_prefetch_plan plan;
    unsigned long now_ms, age_ms;
    ktime_t now;

    if (!READ_ONCE(nct_vrm_work_data))
        return;
    if (!demand) {
        unsigned long last = READ_ONCE(nct_vrm_last_demand_ms);

        if (!last || nct_vrm_mono_ms() - last > NCT_VRM_BG_HOLD_MS)
            return;
        /* 1 Hz background only when no prefetch is already waiting.
         * Never the delayed work: that timer belongs to the hit path.
         */
        if (!nct_vrm_prefetch_busy())
            schedule_work(&nct_vrm_now_work);
        return;
    }
    now = ktime_get();
    now_ms = (unsigned long)ktime_to_ms(now);
    WRITE_ONCE(nct_vrm_last_demand_ms, now_ms ? now_ms : 1);
    if (full)
        WRITE_ONCE(data->vrm_demand_full, true);
    WRITE_ONCE(data->vrm_demand, true);
    age_ms = nct_vrm_sample_age_ms_at(now);
    spin_lock(&nct_vrm_prefetch_lock);
    plan = nct_vrm_prefetch_note(&nct_vrm_prefetch_state, now_ms, age_ms, 20);
    if (plan.delay_ms)
        nct_vrm_prefetch_expect(&nct_vrm_prefetch_state);
    spin_unlock(&nct_vrm_prefetch_lock);
    if (plan.act == NCT_VRM_PREFETCH_NONE)
        return;
    /* A fallback read used to mod_delayed_work the timer that was about
     * to publish, which pushed it past this poll forever. Leave it.
     */
    if (plan.act != NCT_VRM_PREFETCH_LATER && nct_vrm_prefetch_busy())
        return;
    if (plan.delay_ms)
        nct_vrm_arm_prefetch(plan.delay_ms, false);
    if (plan.act != NCT_VRM_PREFETCH_LATER)
        nct_vrm_arm_now();
}

static bool nct_vrm_mos_present(void);
static void nct_vrm_note_mos(struct nct6687_data* data);

static void nct_vrm_data_reset(struct nct6687_data* data, bool enabled)
{
    data->vrm_enabled = enabled;
    data->vrm_demand = false;
    data->vrm_demand_full = false;
    data->vrm_full_at = 0;
    data->vrm_full_asked_at = 0;
    nct_vrm_last_demand_ms = 0;
    data->vrm_last_updated = 0;
    data->vrm_last_read = 0;
    nct_vrm_eff_reset(&data->vrm_eff_init);
    data->vrm_eff_pout_uw = 0;
    data->vrm_eff_n = 0;
    data->vrm_eff_pin_uw = 0;
    data->vrm_eff_at_ms = 0;
    data->vrm_read_gap = 0;
    data->vrm_fail_count = 0;
    data->vrm_gt_fails = 0;
    data->vrm_gt_fail_at = 0;
    data->vrm_mux_hold = false;
    data->vrm_mux_cfg = 0;
    data->vrm_mux_baud = 0;
    data->vrm_mux_kept = false;
    data->vrm_mux_seen = false;
    data->vrm_mux_seen_cfg = 0;
    data->vrm_mux_seen_baud = 0;
    nct_vrm_mux_logged = false;
    data->vrm_smbus_page = -1;
    data->vrm_vout_mode_valid[0] = false;
    data->vrm_vout_mode_valid[1] = false;
    memset(data->vrm_rail, 0, sizeof(data->vrm_rail));
    data->vrm_mos_hist_init = false;
    data->vrm_mos_read_at = 0;
    data->vrm_mos_min = 0;
    data->vrm_mos_max = 0;
    data->vrm_ctrl_valid = false;
    data->vrm_ctrl_hist_init = false;
    data->vrm_ctrl_mc = 0;
    data->vrm_ctrl_min = 0;
    data->vrm_ctrl_max = 0;
    data->ec08_enabled = nct_ec08_should_enable();
    data->ec08_sa_valid = false;
    data->ec08_sa_mv = 0;
    data->ec08_flow_valid = false;
    data->ec08_flow_ml_min = 0;
    nct_vrm_mos_ok = nct_vrm_mos_present();
    nct_vrm_publish_snap(data, false);
    if (enabled && data->valid) {
        nct_vrm_note_mos(data);
        WRITE_ONCE(data->vrm_mos_read_at, READ_ONCE(data->last_updated));
    }
    spin_lock(&nct_vrm_prefetch_lock);
    nct_vrm_prefetch_state = (struct nct_vrm_prefetch){ 0 };
    spin_unlock(&nct_vrm_prefetch_lock);
    nct_vrm_busy_ns = 0;
    nct_vrm_busy_samples = 0;
    nct_vrm_busy_depth = 0;
    nct_vrm_start_first_us = 0;
}

/* nct6687_temp_label[2] is "VRM MOS" → hwmon temp3. r257 stores only the
 * current reading; min/max here are software hist so sensors prints low/high.
 */
#define NCT_VRM_MOS_CH 2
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

/* Two registers, same decode as nct6687_update_temperatures. Not the full scan. */
static void nct_vrm_sample_mos(struct nct6687_data* data)
{
    unsigned long now, hold;
    u16 whole, frac;

    if (!nct_vrm_mos_ok)
        return;
    now = jiffies;
    hold = msecs_to_jiffies(20);
    if (!hold)
        hold = 1;
    if (READ_ONCE(data->vrm_mos_hist_init) &&
        time_before(now, READ_ONCE(data->vrm_mos_read_at) + hold))
        return;
    /* One EC_io_lock for both bytes. Two nct6687_read calls drop it between them. */
    nct6687_read_pair(data, NCT6687_REG_TEMP(NCT_VRM_MOS_CH), &whole, &frac);
    WRITE_ONCE(data->temperature[NCT_VRM_MOS_CH], nct_vrm_mos_milli(whole, frac));
    WRITE_ONCE(data->vrm_mos_read_at, now);
    nct_vrm_note_mos(data);
}

/* Caller holds nct_vrm_session_lock until nct_vrm_session_leave.
 * Only full demand samples refresh the thermistor here; lite vrm_cpu ticks
 * and skipped/failed sessions leave it to the 1 Hz sensor scan.
 */
static void nct_vrm_session_enter(struct nct6687_data* data, bool demand, bool force_floor,
    enum nct_vrm_sample_res* res)
{
    unsigned long floor;
    bool want_demand;
    enum nct_vrm_sample_res r;

    mutex_lock(&nct_vrm_session_lock);
    want_demand = demand || READ_ONCE(data->vrm_demand);
    if (demand)
        data->vrm_demand = true;
    floor = msecs_to_jiffies(20);
    if (!floor)
        floor = 1;
    r = nct_vrm_demand_session(data, HZ, floor, (u8)(vrm_addr & 0xff), vrm_vout_exp,
        vrm_gt, force_floor);
    if (r == NCT_VRM_SAMPLE_FULL && want_demand &&
        time_after(jiffies, READ_ONCE(data->last_updated)))
        nct_vrm_sample_mos(data);
    if (data->vrm_mux_seen && !nct_vrm_mux_logged) {
        nct_vrm_mux_logged = true;
        pr_info("VRM eSIO SMBus master as the firmware left it: port/cfg 0x61=0x%02x speed 0x62=0x%02x; %s\n",
            data->vrm_mux_seen_cfg, data->vrm_mux_seen_baud,
            data->vrm_mux_kept ? "left as is (vrm_mux_keep)" : "forced to port 0, speed 0x03 for each refresh");
    }
    *res = r;
}

static void nct_vrm_session_leave(struct nct6687_data* data, bool sampled)
{
    nct_vrm_publish_snap(data, sampled);
    if (sampled)
        nct_vrm_busy_note_sample();
    mutex_unlock(&nct_vrm_session_lock);
}

/* page0, when non-NULL, receives the CPU rail under this lock. -ENODATA if invalid.
 * sampled is true only when this call's EC sample ran and succeeded cleanly.
 */
static int nct_vrm_locked(struct nct6687_data* data, bool demand, long* page0, bool* sampled,
    bool force_floor)
{
    enum nct_vrm_sample_res res = NCT_VRM_SAMPLE_NONE;
    bool ok;
    int rc = 0;

    nct_vrm_session_enter(data, demand, force_floor, &res);
    if (page0) {
        if (!data->vrm_rail[0].valid)
            rc = -ENODATA;
        else
            memcpy(page0, data->vrm_rail[0].val, sizeof(data->vrm_rail[0].val));
    }
    ok = res != NCT_VRM_SAMPLE_NONE;
    if (sampled)
        *sampled = ok;
    nct_vrm_session_leave(data, ok);
    return rc;
}

/* One sample before the hwmon device is registered, so the first read is
 * not ENODATA. Same session as a demand refresh, including the stuck-START
 * budget. A miss drops the fail stamp so the next read retries at once.
 */
static void nct_vrm_prime(struct nct6687_data* data)
{
    if (!data->vrm_enabled)
        return;
    nct_vrm_locked(data, true, NULL, NULL, false);
    if (data->vrm_rail[0].valid)
        return;
    data->vrm_fail_count = 0;
    data->vrm_gt_fails = 0;
    data->vrm_gt_fail_at = 0;
    data->vrm_last_updated = 0;
    data->vrm_last_read = 0;
    data->vrm_demand = false;
    nct_vrm_publish_snap(data, false);
}

/* prefetch: this run was the timed one, so chain the next period even if
 * the hit read never re-arms. now-work passes false and arms from the
 * read's burst instead.
 */
static void nct_vrm_run_sample(bool prefetch)
{
    struct nct6687_data* data = READ_ONCE(nct_vrm_work_data);
    unsigned long seq, delay, dur;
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

    /* The read that armed this timer already consumed vrm_demand.
     * The 1 Hz background gate, and the demand gap rule, both drop a
     * prefetch: it starts just under 1 s after the kick, and the cache
     * is one sample younger than that gap. force_floor keeps the 20 ms
     * floor and the fail backoff, and lets this run publish.
     */
    if (prefetch)
        WRITE_ONCE(data->vrm_demand, true);
    demanded = READ_ONCE(data->vrm_demand);
    t0 = ktime_get();
    nct_vrm_locked(data, prefetch, NULL, &sampled, prefetch);
    dur = (unsigned long)ktime_ms_delta(ktime_get(), t0);
    if (!dur)
        dur = 1;

    spin_lock(&nct_vrm_prefetch_lock);
    if (sampled)
        nct_vrm_prefetch_note_duration(&nct_vrm_prefetch_state, dur);
    else if (prefetch)
        nct_vrm_prefetch_state.skip_n++;
    delay = 0;
    if (sampled && prefetch)
        delay = nct_vrm_prefetch_chain_ms(&nct_vrm_prefetch_state, dur);
    else if (sampled && demanded && nct_vrm_prefetch_state.burst_seq == seq)
        delay = nct_vrm_prefetch_delay_ms(&nct_vrm_prefetch_state, nct_vrm_mono_ms(), 20);
    if (delay)
        nct_vrm_prefetch_expect(&nct_vrm_prefetch_state);
    spin_unlock(&nct_vrm_prefetch_lock);
    /* The prefetch work is running, so it is "busy"; it still has to arm
     * the next period. A now-work must not move a timer the read already set.
     */
    if (delay && (prefetch || !nct_vrm_prefetch_busy()))
        nct_vrm_arm_prefetch(delay, sampled && prefetch);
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
    bool sa_ok, flow_ok;

    nct6687_read_pair(data, NCT_EC08_REG_CPU_SA, &hi, &lo);
    sa_ok = nct_ec08_decode_sa_mv(hi, lo, &sa_mv);

    nct6687_read_pair(data, NCT_EC08_REG_WATER_FLOW, &hi, &lo);
    flow_ok = nct_ec08_decode_flow_ml_min(hi, lo, &flow_ml);

    spin_lock(&nct_vrm_snap_lock);
    data->ec08_sa_valid = sa_ok;
    if (sa_ok)
        data->ec08_sa_mv = sa_mv;
    data->ec08_flow_valid = flow_ok;
    if (flow_ok)
        data->ec08_flow_ml_min = flow_ml;
    spin_unlock(&nct_vrm_snap_lock);
}

/* 1 Hz fan/temp/volt scan. Runs on a worker so a reader never takes
 * EC_io_lock while a PAGE sample holds it. update_lock stays inside this
 * function; the VRM sample does not take it.
 */
static void nct_vrm_refresh_sensors(struct nct6687_data* data)
{
    mutex_lock(&data->update_lock);
    if (time_after(jiffies, data->last_updated + HZ) || !data->valid) {
        nct6687_update_voltage(data);
        nct6687_update_temperatures(data);
        nct6687_update_fans(data);
        if (data->ec08_enabled)
            nct_ec08_update(data);
        if (data->vrm_enabled) {
            nct_vrm_note_mos(data);
            WRITE_ONCE(data->vrm_mos_read_at, jiffies);
        }
        WRITE_ONCE(data->last_updated, jiffies);
        smp_store_release(&data->valid, true);
    }
    mutex_unlock(&data->update_lock);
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
    if (smp_load_acquire(&data->valid) &&
        !time_after(jiffies, READ_ONCE(data->last_updated) + HZ))
        return;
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

static ssize_t vrm_cpu_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct nct6687_data* data = dev_get_drvdata(dev);
    long vout = 0, iout = 0, pout = 0;
    bool ok;

    (void)attr;
    /* Cached PAGE sample. The refresh runs in a workqueue. Do not call
     * nct6687_update_device: that walks every fan, temp, and volt.
     */
    if (!data->vrm_enabled)
        return -ENODATA;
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
    if (!data->vrm_enabled)
        return -ENODATA;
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
                *val = r->val[ch->metric];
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
    if (!data->vrm_enabled)
        return -ENODATA;

    /* pwm9, read-only, no _enable. This sensors divides the count by 2
     * and prints "%", so 100% is 200. pwm1–pwm8 are the fan duties.
     * libsensors 3.6.2 keeps 4 chars of a pwm name, so pwm10 would alias
     * pwm1. No GT efficiency channel.
     * The snap is one publish. eff_publish reads two smoothed powers.
     */
    rc = nct_vrm_snap_read_chan(ch, sattr->index, &val);
    nct_vrm_kick(data, true, true);
    if (rc)
        return rc;
    return sysfs_emit(buf, "%ld\n", val);
}

/* Live age of the published sample. Not a demand read: no kick, no cadence. */
static ssize_t vrm_sample_age_show(struct device* dev, struct device_attribute* attr, char* buf)
{
    struct nct6687_data* data = dev_get_drvdata(dev);
    unsigned long age;

    (void)attr;
    if (!data->vrm_enabled)
        return -ENODATA;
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
    struct nct6687_data* data = dev_get_drvdata(dev);

    (void)attr;
    if (!data->vrm_enabled)
        return -ENODATA;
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
    struct nct6687_data* data = dev_get_drvdata(dev);
    const char* mode = "learning";

    (void)attr;
    if (!data->vrm_enabled)
        return -ENODATA;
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
    struct nct6687_data* data = dev_get_drvdata(dev);

    (void)attr;
    if (!data->vrm_enabled)
        return -ENODATA;
    return sysfs_emit(buf, "%llu %llu\n",
        (unsigned long long)READ_ONCE(nct_vrm_busy_ns),
        (unsigned long long)READ_ONCE(nct_vrm_busy_samples));
}

#define NCT_VRM_ATTR(_name, _ch, _stat) \
    static SENSOR_DEVICE_ATTR_2(_name, 0444, nct_vrm_show, NULL, _ch, _stat)

static SENSOR_DEVICE_ATTR_2(vrm_cpu, 0444, vrm_cpu_show, NULL,
    NCT_VRM_CPU_VOUT, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(vrm_cpu_full, 0444, vrm_cpu_full_show, NULL,
    NCT_VRM_FULL_NR, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(vrm_sample_age, 0444, vrm_sample_age_show, NULL,
    NCT_VRM_AGE_NR, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(vrm_sample_age_at_read, 0444, vrm_sample_age_at_read_show, NULL,
    NCT_VRM_AGE_AT_NR, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(vrm_prefetch_state, 0444, vrm_prefetch_state_show, NULL,
    NCT_VRM_PREFETCH_STATE_NR, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(vrm_busy_ns, 0444, vrm_busy_ns_show, NULL,
    NCT_VRM_BUSY_NS_NR, NCT_VRM_INPUT);
NCT_VRM_ATTR(in20_input, NCT_VRM_CPU_VOUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(in20_label, NCT_VRM_CPU_VOUT, NCT_VRM_LABEL);
NCT_VRM_ATTR(in20_min, NCT_VRM_CPU_VOUT, NCT_VRM_MIN);
NCT_VRM_ATTR(in20_max, NCT_VRM_CPU_VOUT, NCT_VRM_MAX);
NCT_VRM_ATTR(in21_input, NCT_VRM_CPU_VIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(in21_label, NCT_VRM_CPU_VIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(in21_min, NCT_VRM_CPU_VIN, NCT_VRM_MIN);
NCT_VRM_ATTR(in21_max, NCT_VRM_CPU_VIN, NCT_VRM_MAX);
NCT_VRM_ATTR(curr1_input, NCT_VRM_CPU_IOUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(curr1_label, NCT_VRM_CPU_IOUT, NCT_VRM_LABEL);
NCT_VRM_ATTR(curr1_min, NCT_VRM_CPU_IOUT, NCT_VRM_MIN);
NCT_VRM_ATTR(curr1_max, NCT_VRM_CPU_IOUT, NCT_VRM_MAX);
NCT_VRM_ATTR(curr3_input, NCT_VRM_CPU_IIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(curr3_label, NCT_VRM_CPU_IIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(curr3_min, NCT_VRM_CPU_IIN, NCT_VRM_MIN);
NCT_VRM_ATTR(curr3_max, NCT_VRM_CPU_IIN, NCT_VRM_MAX);
NCT_VRM_ATTR(power1_input, NCT_VRM_CPU_POUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(power1_label, NCT_VRM_CPU_POUT, NCT_VRM_LABEL);
/* input_lowest/highest: sensors prints those before power min/max, and
 * power min/max print max-then-min. There is no power "low" label.
 */
NCT_VRM_ATTR(power1_input_lowest, NCT_VRM_CPU_POUT, NCT_VRM_MIN);
NCT_VRM_ATTR(power1_input_highest, NCT_VRM_CPU_POUT, NCT_VRM_MAX);
NCT_VRM_ATTR(power3_input, NCT_VRM_CPU_PIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(power3_label, NCT_VRM_CPU_PIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(power3_input_lowest, NCT_VRM_CPU_PIN, NCT_VRM_MIN);
NCT_VRM_ATTR(power3_input_highest, NCT_VRM_CPU_PIN, NCT_VRM_MAX);
NCT_VRM_ATTR(pwm9, NCT_VRM_CPU_EFF, NCT_VRM_INPUT);
NCT_VRM_ATTR(pwm9_label, NCT_VRM_CPU_EFF, NCT_VRM_LABEL);
NCT_VRM_ATTR(temp20_input, NCT_VRM_CPU_TEMP, NCT_VRM_INPUT);
NCT_VRM_ATTR(temp20_label, NCT_VRM_CPU_TEMP, NCT_VRM_LABEL);
NCT_VRM_ATTR(temp20_min, NCT_VRM_CPU_TEMP, NCT_VRM_MIN);
NCT_VRM_ATTR(temp20_max, NCT_VRM_CPU_TEMP, NCT_VRM_MAX);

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
    if (!data->vrm_enabled)
        return -ENODATA;
    rc = nct_vrm_snap_read_ctrl(sattr->index, &val);
    nct_vrm_kick(data, true, true);
    if (rc)
        return rc;
    return sysfs_emit(buf, "%ld\n", val);
}

static SENSOR_DEVICE_ATTR_2(temp22_input, 0444, nct_vrm_ctrl_show, NULL,
    NCT_VRM_CTRL_NR, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(temp22_label, 0444, nct_vrm_ctrl_show, NULL,
    NCT_VRM_CTRL_NR, NCT_VRM_LABEL);
static SENSOR_DEVICE_ATTR_2(temp22_min, 0444, nct_vrm_ctrl_show, NULL,
    NCT_VRM_CTRL_NR, NCT_VRM_MIN);
static SENSOR_DEVICE_ATTR_2(temp22_max, 0444, nct_vrm_ctrl_show, NULL,
    NCT_VRM_CTRL_NR, NCT_VRM_MAX);
NCT_VRM_ATTR(in22_input, NCT_VRM_GT_VOUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(in22_label, NCT_VRM_GT_VOUT, NCT_VRM_LABEL);
NCT_VRM_ATTR(in22_min, NCT_VRM_GT_VOUT, NCT_VRM_MIN);
NCT_VRM_ATTR(in22_max, NCT_VRM_GT_VOUT, NCT_VRM_MAX);
NCT_VRM_ATTR(in23_input, NCT_VRM_GT_VIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(in23_label, NCT_VRM_GT_VIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(in23_min, NCT_VRM_GT_VIN, NCT_VRM_MIN);
NCT_VRM_ATTR(in23_max, NCT_VRM_GT_VIN, NCT_VRM_MAX);
NCT_VRM_ATTR(curr2_input, NCT_VRM_GT_IOUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(curr2_label, NCT_VRM_GT_IOUT, NCT_VRM_LABEL);
NCT_VRM_ATTR(curr2_min, NCT_VRM_GT_IOUT, NCT_VRM_MIN);
NCT_VRM_ATTR(curr2_max, NCT_VRM_GT_IOUT, NCT_VRM_MAX);
NCT_VRM_ATTR(curr4_input, NCT_VRM_GT_IIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(curr4_label, NCT_VRM_GT_IIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(curr4_min, NCT_VRM_GT_IIN, NCT_VRM_MIN);
NCT_VRM_ATTR(curr4_max, NCT_VRM_GT_IIN, NCT_VRM_MAX);
NCT_VRM_ATTR(power2_input, NCT_VRM_GT_POUT, NCT_VRM_INPUT);
NCT_VRM_ATTR(power2_label, NCT_VRM_GT_POUT, NCT_VRM_LABEL);
NCT_VRM_ATTR(power2_input_lowest, NCT_VRM_GT_POUT, NCT_VRM_MIN);
NCT_VRM_ATTR(power2_input_highest, NCT_VRM_GT_POUT, NCT_VRM_MAX);
NCT_VRM_ATTR(power4_input, NCT_VRM_GT_PIN, NCT_VRM_INPUT);
NCT_VRM_ATTR(power4_label, NCT_VRM_GT_PIN, NCT_VRM_LABEL);
NCT_VRM_ATTR(power4_input_lowest, NCT_VRM_GT_PIN, NCT_VRM_MIN);
NCT_VRM_ATTR(power4_input_highest, NCT_VRM_GT_PIN, NCT_VRM_MAX);
NCT_VRM_ATTR(temp21_input, NCT_VRM_GT_TEMP, NCT_VRM_INPUT);
NCT_VRM_ATTR(temp21_label, NCT_VRM_GT_TEMP, NCT_VRM_LABEL);
NCT_VRM_ATTR(temp21_min, NCT_VRM_GT_TEMP, NCT_VRM_MIN);
NCT_VRM_ATTR(temp21_max, NCT_VRM_GT_TEMP, NCT_VRM_MAX);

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

static SENSOR_DEVICE_ATTR_2(temp3_min, 0444, nct_vrm_mos_show, NULL,
    NCT_VRM_MOS_NR, NCT_VRM_MIN);
static SENSOR_DEVICE_ATTR_2(temp3_max, 0444, nct_vrm_mos_show, NULL,
    NCT_VRM_MOS_NR, NCT_VRM_MAX);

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
    &sensor_dev_attr_vrm_cpu.dev_attr.attr,
    &sensor_dev_attr_vrm_cpu_full.dev_attr.attr,
    &sensor_dev_attr_vrm_sample_age.dev_attr.attr,
    &sensor_dev_attr_vrm_sample_age_at_read.dev_attr.attr,
    &sensor_dev_attr_vrm_prefetch_state.dev_attr.attr,
    &sensor_dev_attr_vrm_busy_ns.dev_attr.attr,
    &sensor_dev_attr_in20_input.dev_attr.attr,
    &sensor_dev_attr_in20_label.dev_attr.attr,
    &sensor_dev_attr_in20_min.dev_attr.attr,
    &sensor_dev_attr_in20_max.dev_attr.attr,
    &sensor_dev_attr_in21_input.dev_attr.attr,
    &sensor_dev_attr_in21_label.dev_attr.attr,
    &sensor_dev_attr_in21_min.dev_attr.attr,
    &sensor_dev_attr_in21_max.dev_attr.attr,
    &sensor_dev_attr_curr1_input.dev_attr.attr,
    &sensor_dev_attr_curr1_label.dev_attr.attr,
    &sensor_dev_attr_curr1_min.dev_attr.attr,
    &sensor_dev_attr_curr1_max.dev_attr.attr,
    &sensor_dev_attr_curr3_input.dev_attr.attr,
    &sensor_dev_attr_curr3_label.dev_attr.attr,
    &sensor_dev_attr_curr3_min.dev_attr.attr,
    &sensor_dev_attr_curr3_max.dev_attr.attr,
    &sensor_dev_attr_power1_input.dev_attr.attr,
    &sensor_dev_attr_power1_label.dev_attr.attr,
    &sensor_dev_attr_power1_input_lowest.dev_attr.attr,
    &sensor_dev_attr_power1_input_highest.dev_attr.attr,
    &sensor_dev_attr_power3_input.dev_attr.attr,
    &sensor_dev_attr_power3_label.dev_attr.attr,
    &sensor_dev_attr_power3_input_lowest.dev_attr.attr,
    &sensor_dev_attr_power3_input_highest.dev_attr.attr,
    &sensor_dev_attr_pwm9.dev_attr.attr,
    &sensor_dev_attr_pwm9_label.dev_attr.attr,
    &sensor_dev_attr_temp20_input.dev_attr.attr,
    &sensor_dev_attr_temp20_label.dev_attr.attr,
    &sensor_dev_attr_temp20_min.dev_attr.attr,
    &sensor_dev_attr_temp20_max.dev_attr.attr,
    &sensor_dev_attr_temp22_input.dev_attr.attr,
    &sensor_dev_attr_temp22_label.dev_attr.attr,
    &sensor_dev_attr_temp22_min.dev_attr.attr,
    &sensor_dev_attr_temp22_max.dev_attr.attr,
    &sensor_dev_attr_temp3_min.dev_attr.attr,
    &sensor_dev_attr_temp3_max.dev_attr.attr,
    &sensor_dev_attr_in22_input.dev_attr.attr,
    &sensor_dev_attr_in22_label.dev_attr.attr,
    &sensor_dev_attr_in22_min.dev_attr.attr,
    &sensor_dev_attr_in22_max.dev_attr.attr,
    &sensor_dev_attr_in23_input.dev_attr.attr,
    &sensor_dev_attr_in23_label.dev_attr.attr,
    &sensor_dev_attr_in23_min.dev_attr.attr,
    &sensor_dev_attr_in23_max.dev_attr.attr,
    &sensor_dev_attr_curr2_input.dev_attr.attr,
    &sensor_dev_attr_curr2_label.dev_attr.attr,
    &sensor_dev_attr_curr2_min.dev_attr.attr,
    &sensor_dev_attr_curr2_max.dev_attr.attr,
    &sensor_dev_attr_curr4_input.dev_attr.attr,
    &sensor_dev_attr_curr4_label.dev_attr.attr,
    &sensor_dev_attr_curr4_min.dev_attr.attr,
    &sensor_dev_attr_curr4_max.dev_attr.attr,
    &sensor_dev_attr_power2_input.dev_attr.attr,
    &sensor_dev_attr_power2_label.dev_attr.attr,
    &sensor_dev_attr_power2_input_lowest.dev_attr.attr,
    &sensor_dev_attr_power2_input_highest.dev_attr.attr,
    &sensor_dev_attr_power4_input.dev_attr.attr,
    &sensor_dev_attr_power4_label.dev_attr.attr,
    &sensor_dev_attr_power4_input_lowest.dev_attr.attr,
    &sensor_dev_attr_power4_input_highest.dev_attr.attr,
    &sensor_dev_attr_temp21_input.dev_attr.attr,
    &sensor_dev_attr_temp21_label.dev_attr.attr,
    &sensor_dev_attr_temp21_min.dev_attr.attr,
    &sensor_dev_attr_temp21_max.dev_attr.attr,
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

static SENSOR_DEVICE_ATTR_2(in24_input, 0444, nct_ec08_show, NULL,
    NCT_EC08_CPU_SA, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(in24_label, 0444, nct_ec08_show, NULL,
    NCT_EC08_CPU_SA, NCT_VRM_LABEL);
static SENSOR_DEVICE_ATTR_2(flow1_input, 0444, nct_ec08_show, NULL,
    NCT_EC08_WATER_FLOW, NCT_VRM_INPUT);
static SENSOR_DEVICE_ATTR_2(flow1_label, 0444, nct_ec08_show, NULL,
    NCT_EC08_WATER_FLOW, NCT_VRM_LABEL);

static struct attribute* nct6687_ec08_attrs[] = {
    &sensor_dev_attr_in24_input.dev_attr.attr,
    &sensor_dev_attr_in24_label.dev_attr.attr,
    &sensor_dev_attr_flow1_input.dev_attr.attr,
    &sensor_dev_attr_flow1_label.dev_attr.attr,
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
    if (sattr->nr == NCT_EC08_WATER_FLOW && !data->ec08_flow_valid)
        return 0;
    return 0444;
}

static const struct attribute_group nct6687_ec08_group = {
    .attrs = nct6687_ec08_attrs,
    .is_visible = nct6687_ec08_attr_is_visible,
};
