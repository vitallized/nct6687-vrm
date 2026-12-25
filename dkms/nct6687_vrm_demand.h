/* VRM demand session: one PAGE attempt, or a skip.
 *
 * Caller does not hold EC_io_lock. The session takes it only when a sample
 * is due.
 *
 * The eSIO save/arm/enable/body/disable/restore window is nct_vrm_mux_cycle.
 * Due-check, the EC lock, fail_count, the GT page, rail_apply, and recover
 * warnings stay here.
 *
 * The translation unit provides:
 *   unsigned long nct_vrm_now(void);
 *   void nct_vrm_ec_lock(struct nct6687_data *data);
 *   void nct_vrm_ec_unlock(struct nct6687_data *data);
 *   void nct_vrm_warn_recover(void);
 *
 * Host tests define those and compile with -DNCT_VRM_MAILBOX_HOST.
 */
#ifndef NCT6687_VRM_DEMAND_H
#define NCT6687_VRM_DEMAND_H

#include "nct6687_vrm_mux.h"
#include "nct6687_vrm_hist.h"

static unsigned long nct_vrm_now(void);
static unsigned long nct_vrm_eff_now_ms(void);
static void nct_vrm_ec_lock(struct nct6687_data* data);
static void nct_vrm_ec_unlock(struct nct6687_data* data);
static void nct_vrm_warn_recover(void);
static bool nct_vrm_claim_demand(struct nct6687_data* data);
static unsigned nct_vrm_fast_mode(void);
/* vrm_mux_keep: NCT_VRM_MUX_KEEP_FW for the demand cycle. */
static bool nct_vrm_mux_keep_fw(void);
static unsigned long nct_vrm_eff_tau_ms(void);
static void nct_vrm_warn_shortcuts(unsigned bits);

/* What a failed refresh left behind, read before the recovery clears it. */
struct nct_vrm_fail_note {
	const char* stage;
	u8 proto;
	u8 cmd;
	int rc;
	bool sts_read;
	u8 sts;
	/* The master's registers at that moment (regs_ok: they read). */
	bool regs_ok;
	u8 ctrl;
	u8 cfg;
	u8 speed;
};
/* Kernel logs it, ratelimited. Host tests record it. */
static void nct_vrm_warn_fail(const struct nct_vrm_fail_note* n);

/* A full sample (every word, the controller temperature, efficiency, GT) is
 * taken for the reader that shows those (vrm_want_full), and at least this
 * often. The samples between read VOUT, IOUT and POUT only, for vrm_cpu.
 */
#define NCT_VRM_FULL_EVERY(hz) (2 * (hz))
/* First fail stays ~HZ/4; then HZ, 2*HZ, cap 8*HZ. fails==0 uses the
 * first-fail slot so a cold invalid cache still retries at HZ/4.
 */
static unsigned long nct_vrm_fail_interval(unsigned fails, unsigned long hz)
{
	if (fails <= 1)
		return hz / 4;
	if (fails == 2)
		return hz;
	if (fails == 3)
		return 2 * hz;
	return 8 * hz;
}

/* Background is 1 Hz. A demand was already paced by the prefetch rhythm, so
 * only the 20 ms floor applies here. (It used to wait for the gap between
 * reads as well, but the cache is always one sample younger than that gap, so
 * the rule dropped refreshes a reader was waiting for.) An invalid cache uses
 * the fail interval even on demand.
 */
static bool nct_vrm_should_sample(bool valid, bool demanded, unsigned long age,
	unsigned long hz, unsigned long floor, unsigned fails)
{
	if (!valid)
		return age >= nct_vrm_fail_interval(fails, hz);
	return age >= (demanded ? floor : hz);
}

static int nct_vrm_bus_recover(struct nct6687_data* data)
{
	nct_vrm_invalidate_smbus(data);
	return nct_vrm_recover(data);
}

struct nct_vrm_demand_job {
	u8 addr;
	int vout_exp;
	bool sample_gt;
	bool lite;
	unsigned long hz;
	long sample[NCT_VRM_NMETRIC];
};

/* GT retry uses the same fail ladder as the CPU rail. fails==0 is due. */
static bool nct_vrm_gt_due(const struct nct6687_data* data, unsigned long hz)
{
	if (!data->vrm_gt_fails)
		return true;
	return nct_vrm_now() - data->vrm_gt_fail_at >
		nct_vrm_fail_interval(data->vrm_gt_fails, hz);
}

/* Log the last transaction and the master's 0x60/0x61/0x62 as they are
 * now, so a wrong port or a stuck START shows in dmesg. Three extra reads,
 * on a failure only.
 */
static void nct_vrm_note_fail(struct nct6687_data* data, const char* stage)
{
	struct nct_vrm_fail_note n = {
		.stage = stage,
		.proto = nct_vrm_win.last_proto,
		.cmd = nct_vrm_win.last_cmd,
		.rc = nct_vrm_win.last_rc,
		.sts_read = nct_vrm_win.sts_read,
		.sts = nct_vrm_win.last_sts,
	};

	n.regs_ok = !nct_vrm_esio_read(data, 4, 0x60, &n.ctrl) &&
		!nct_vrm_esio_read(data, 4, 0x61, &n.cfg) &&
		!nct_vrm_esio_read(data, 4, 0x62, &n.speed);
	nct_vrm_warn_fail(&n);
}

/* Failed window: invalidate, stamp, count, recover. Not a bad restore. */
static int nct_vrm_demand_fail_stage(struct nct6687_data* data, const char* stage)
{
	nct_vrm_note_fail(data, stage);
	if (nct_vrm_win.fast & NCT_VRM_FAST_SHORTCUTS) {
		nct_vrm_warn_shortcuts(nct_vrm_win.fast & NCT_VRM_FAST_SHORTCUTS);
		nct_vrm_win.shortcuts_dead = true;
		nct_vrm_win.fast &= ~NCT_VRM_FAST_SHORTCUTS;
	}
	data->vrm_rail[0].valid = false;
	data->vrm_rail[1].valid = false;
	data->vrm_ctrl_valid = false;
	nct_vrm_eff_reset(&data->vrm_eff_init);
	data->vrm_last_updated = nct_vrm_now();
	data->vrm_fail_count++;
	if (nct_vrm_bus_recover(data))
		nct_vrm_warn_recover();
	return -EIO;
}

static int nct_vrm_demand_fail(struct nct6687_data* data)
{
	return nct_vrm_demand_fail_stage(data, "sample");
}

static int nct_vrm_demand_body(struct nct6687_data* data, void* vctx)
{
	struct nct_vrm_demand_job* job = vctx;
	struct nct_vrm_rail* cpu = &data->vrm_rail[0];
	struct nct_vrm_rail* gt = &data->vrm_rail[1];

	if (job->lite) {
		/* The other words keep the last full sample's values and hist flags. */
		if (nct_vrm_sample_page_words(data, job->addr, 0, job->vout_exp, job->sample,
				NULL, true))
			return -EIO;
		nct_vrm_rail_apply_lite(cpu, job->sample);
		data->vrm_last_updated = nct_vrm_now();
		return 0;
	}

	if (nct_vrm_sample_page(data, job->addr, 0, job->vout_exp, job->sample, NULL))
		return -EIO;

	/* 0x8E is the controller die. Global, so one read per session, not per PAGE.
	 * A miss drops this attempt the same way a CPU PAGE miss does. */
	{
		u16 ctrl;

		if (nct_vrm_read_word(data, job->addr, 0x8e, &ctrl))
			return -EIO;
		nct_vrm_ctrl_note(&data->vrm_ctrl_valid, &data->vrm_ctrl_hist_init,
			&data->vrm_ctrl_mc, &data->vrm_ctrl_min, &data->vrm_ctrl_max,
			nct_vrm_linear11_milli(ctrl));
	}

	nct_vrm_rail_apply(cpu, job->sample);
	data->vrm_full_at = nct_vrm_now();
	nct_vrm_eff_update_n(&data->vrm_eff_init, &data->vrm_eff_pout_uw,
		&data->vrm_eff_pin_uw, &data->vrm_eff_at_ms, &data->vrm_eff_n,
		nct_vrm_eff_tau_ms(), job->sample[NCT_VRM_POUT], job->sample[NCT_VRM_PIN],
		nct_vrm_eff_now_ms());
	data->vrm_last_updated = nct_vrm_now();

	/* GT failure after a good CPU sample keeps CPU valid and does not
	 * bump vrm_fail_count. The GT retry has its own backoff so a dead
	 * PAGE 1 is not sampled on every fast CPU demand. A skip leaves the
	 * previous GT slot alone.
	 */
	if (job->sample_gt && nct_vrm_gt_due(data, job->hz)) {
		if (nct_vrm_sample_page(data, job->addr, 1, job->vout_exp, job->sample,
				NULL)) {
			gt->valid = false;
			data->vrm_gt_fails++;
			data->vrm_gt_fail_at = nct_vrm_now();
			nct_vrm_note_fail(data, "GT sample");
			if (nct_vrm_bus_recover(data))
				nct_vrm_warn_recover();
		} else {
			nct_vrm_rail_apply(gt, job->sample);
			data->vrm_gt_fails = 0;
		}
	} else if (!job->sample_gt) {
		gt->valid = false;
	}
	return 0;
}

enum nct_vrm_sample_res {
	NCT_VRM_SAMPLE_NONE = 0,
	NCT_VRM_SAMPLE_LITE,
	NCT_VRM_SAMPLE_FULL,
};

/* now/hz/floor are jiffies. floor is the 20 ms demand floor from the caller.
 * Returns LITE/FULL only when a sample actually ran and completed cleanly
 * (including mux restore); NONE when skipped or failed.
 */
static enum nct_vrm_sample_res nct_vrm_demand_session(struct nct6687_data* data,
	unsigned long hz, unsigned long floor, u8 addr, int vout_exp, bool sample_gt)
{
	struct nct_vrm_rail* cpu = &data->vrm_rail[0];
	struct nct_vrm_rail* gt = &data->vrm_rail[1];
	struct nct_vrm_demand_job job;
	unsigned long now, age;
	bool demanded;
	enum nct_vrm_mux_phase phase;

	if (!data->vrm_enabled)
		return NCT_VRM_SAMPLE_NONE;

	demanded = nct_vrm_claim_demand(data);

	now = nct_vrm_now();
	age = data->vrm_last_updated ? now - data->vrm_last_updated : ~0UL;
	if (!nct_vrm_should_sample(cpu->valid, demanded, age, hz, floor, data->vrm_fail_count))
		return NCT_VRM_SAMPLE_NONE;

	job.addr = addr;
	job.vout_exp = vout_exp;
	job.sample_gt = sample_gt;
	job.hz = hz;
	job.lite = demanded && cpu->valid && data->vrm_full_at && !data->vrm_want_full &&
		now - data->vrm_full_at < NCT_VRM_FULL_EVERY(hz);
	nct_vrm_ec_lock(data);
	nct_vrm_win_session(true, nct_vrm_fast_mode());
	phase = nct_vrm_mux_cycle(data, 0, nct_vrm_demand_body,
		nct_vrm_demand_fail, &job, nct_vrm_mux_keep_fw() ? NCT_VRM_MUX_KEEP_FW : 0);
	nct_vrm_win_session(false, 0);
	/* Reset the fail count only after the PAGE sample and the mux restore
	 * both succeed. A failed restore drops the cache so backoff applies.
	 * ARM/BODY already ran demand_fail inside the cycle, before restore.
	 */
	switch (phase) {
	case NCT_VRM_MUX_OK:
		data->vrm_fail_count = 0;
		break;
	case NCT_VRM_MUX_RESTORE:
		nct_vrm_note_fail(data, "port/speed restore");
		cpu->valid = false;
		gt->valid = false;
		data->vrm_ctrl_valid = false;
		nct_vrm_eff_reset(&data->vrm_eff_init);
		data->vrm_fail_count++;
		break;
	case NCT_VRM_MUX_SAVE:
		nct_vrm_demand_fail_stage(data, "mux save");
		break;
	case NCT_VRM_MUX_ARM:
	case NCT_VRM_MUX_BODY:
		break;
	}
	nct_vrm_ec_unlock(data);
	if (phase != NCT_VRM_MUX_OK)
		return NCT_VRM_SAMPLE_NONE;
	return job.lite ? NCT_VRM_SAMPLE_LITE : NCT_VRM_SAMPLE_FULL;
}

#endif
