/* When to start the next VRM refresh.
 *
 * A demand read returns the sample already published. Once the gap between
 * read bursts is steady, the next refresh is started
 * interval - sample_duration - margin before the following burst, so the
 * sample is a few tens of milliseconds old instead of a full interval.
 * Until the rhythm is known, the caller refreshes on the read.
 *
 * Two readers at the same rate but different phases (a sensor window and a
 * HUD) are one rhythm with an extra read in it. The sample is aimed at the
 * read after the longer gap, so the other one sees it a short gap later.
 *
 * Times are milliseconds on one monotonic clock. One burst is every demand
 * read inside the burst window of the burst's first read. The window is
 * at least 150 ms, and longer when a sample itself takes longer, so a
 * poll pass that stalled behind the EC mailbox stays one burst.
 * Host: tests/vrm_prefetch.c for the decisions, tests/vrm_driver.c for what
 * they add up to with real readers.
 */
#ifndef NCT6687_VRM_PREFETCH_H
#define NCT6687_VRM_PREFETCH_H

#ifdef NCT_VRM_PREFETCH_HOST
#include <stdbool.h>
#endif

#define NCT_VRM_PREFETCH_BURST_MS 150UL
#define NCT_VRM_PREFETCH_MARGIN_MS 40UL
#define NCT_VRM_PREFETCH_FRESH_MS 100UL
#define NCT_VRM_PREFETCH_JITTER_PCT 30UL
#define NCT_VRM_PREFETCH_PAIR_PCT 15UL
#define NCT_VRM_PREFETCH_IDLE_MULT 3UL
/* An extra read inside a slow rhythm still refreshes once the sample is this
 * old, so a HUD opened next to a 20 s poll does not wait for that poll.
 */
#define NCT_VRM_PREFETCH_STALE_MS 1000UL
#define NCT_VRM_PREFETCH_DEFAULT_DUR_MS 80UL
/* Timer plus a highpri queue still lands late. Start this much sooner than
 * the 40 ms margin so the sample is done before the next poll, then the
 * early-arrival correction pulls a prompt timer back in.
 */
#define NCT_VRM_PREFETCH_SLACK_MS 80UL
/* A PAGE sample is tens of milliseconds. Shorter than this is not one,
 * and the scheduler must not be told the EC finishes in 1 ms.
 */
#define NCT_VRM_PREFETCH_MIN_DUR_MS 40UL

/* A sample that was early lets the next one start later. By all of it for a
 * reader faster than this, where a miss costs little. A slower one is shown a
 * value a whole interval old after a miss, so there the last 80 ms go by an
 * eighth at a time: one lucky sample does not use up the slack.
 */
#define NCT_VRM_PREFETCH_CAREFUL_MS 300UL
#define NCT_VRM_PREFETCH_CAREFUL_DIV 8UL

enum nct_vrm_prefetch_act {
	NCT_VRM_PREFETCH_NONE = 0,
	NCT_VRM_PREFETCH_NOW,
	NCT_VRM_PREFETCH_LATER,
};

struct nct_vrm_prefetch {
	unsigned long interval_ms; /* last rhythm that was confirmed, 0 = none yet */
	unsigned long duration_ms;
	unsigned long last_burst_ms; /* the burst the next prefetch is timed from */
	unsigned long seen_ms[3]; /* the last bursts of any reader, newest first */
	unsigned seen_n;
	unsigned long burst_seq;
	unsigned stable; /* on-rhythm bursts in a row, 0 = not locked */
	bool burst_open;
	bool expect; /* a prefetch was armed for the next burst */
	bool age_at_read_valid;
	unsigned long age_at_read_ms; /* age the last new demand burst observed */
	enum nct_vrm_prefetch_act last_act;
	unsigned arm_n; /* times a prefetch timer was queued */
	unsigned run_n; /* times that timer's work started */
	unsigned skip_n; /* of those, ones that did not publish */
	unsigned long last_delay_ms; /* delay actually queued */
};

struct nct_vrm_prefetch_plan {
	enum nct_vrm_prefetch_act act;
	unsigned long delay_ms;
};

static unsigned long nct_vrm_prefetch_dur(const struct nct_vrm_prefetch* st)
{
	return st->duration_ms ? st->duration_ms : NCT_VRM_PREFETCH_DEFAULT_DUR_MS;
}

/* One poll pass. At least 150 ms, or the sample plus the margin when that
 * is longer, so reads stalled behind the EC mailbox stay in the burst.
 */
static unsigned long nct_vrm_prefetch_window_ms(const struct nct_vrm_prefetch* st)
{
	unsigned long span = nct_vrm_prefetch_dur(st) + NCT_VRM_PREFETCH_MARGIN_MS;

	return span > NCT_VRM_PREFETCH_BURST_MS ? span : NCT_VRM_PREFETCH_BURST_MS;
}

/* 0 if a prefetch cannot finish before the next burst. Else milliseconds
 * from now_ms until that prefetch should start.
 */
static unsigned long nct_vrm_prefetch_delay_ms(const struct nct_vrm_prefetch* st,
	unsigned long now_ms, unsigned long floor_ms)
{
	unsigned long dur, start;

	if (st->stable < 1)
		return 0;
	dur = nct_vrm_prefetch_dur(st);
	if (st->interval_ms <= dur + NCT_VRM_PREFETCH_MARGIN_MS + floor_ms)
		return 0;
	start = st->last_burst_ms + st->interval_ms - dur - NCT_VRM_PREFETCH_MARGIN_MS;
	if (start <= now_ms)
		return 0;
	return start - now_ms;
}

/* The timer for a delay_ms from nct_vrm_prefetch_delay_ms: slack early, but
 * after a refresh that starts now. Otherwise the timer finds that refresh's
 * young sample, publishes nothing, and the chain ends.
 */
static unsigned long nct_vrm_prefetch_lead_ms(const struct nct_vrm_prefetch* st,
	unsigned long delay_ms, bool refresh_now)
{
	unsigned long lead = delay_ms > NCT_VRM_PREFETCH_SLACK_MS ?
		delay_ms - NCT_VRM_PREFETCH_SLACK_MS : delay_ms;
	unsigned long after = nct_vrm_prefetch_dur(st) + NCT_VRM_PREFETCH_MARGIN_MS;

	if (refresh_now && lead < after)
		lead = delay_ms < after ? delay_ms : after;
	return lead;
}

/* True when a prefetch timer fired long after the reader went away. */
static bool nct_vrm_prefetch_idle(const struct nct_vrm_prefetch* st, unsigned long now_ms)
{
	unsigned long idle;

	if (!st->interval_ms || !st->seen_n || now_ms < st->last_burst_ms)
		return false;
	idle = st->interval_ms * NCT_VRM_PREFETCH_IDLE_MULT;
	return now_ms - st->last_burst_ms >= idle;
}

static void nct_vrm_prefetch_note_duration(struct nct_vrm_prefetch* st, unsigned long dur_ms)
{
	/* Not a PAGE sample. Do not pin the scheduler to a 1 ms guess. */
	if (dur_ms < NCT_VRM_PREFETCH_MIN_DUR_MS)
		return;
	if (dur_ms > 1000)
		dur_ms = 1000;
	/* A sample that waited on the lock is slower than the EC. Keep the
	 * fast ones. Rise slowly if the EC itself gets slower.
	 */
	if (!st->duration_ms || dur_ms < st->duration_ms)
		st->duration_ms = dur_ms;
	else
		st->duration_ms = (st->duration_ms * 7 + dur_ms) / 8;
}

static void nct_vrm_prefetch_expect(struct nct_vrm_prefetch* st)
{
	st->expect = true;
}

/* Delay from the moment a prefetch sample finishes until the next prefetch
 * should start, preserving phase. 0 if the cadence is not locked.
 */
static unsigned long nct_vrm_prefetch_chain_ms(const struct nct_vrm_prefetch* st,
	unsigned long dur_ms)
{
	if (st->stable < 1 || !dur_ms)
		return 0;
	if (st->interval_ms <= dur_ms + NCT_VRM_PREFETCH_MARGIN_MS)
		return 0;
	return st->interval_ms - dur_ms;
}

static bool nct_vrm_prefetch_within(unsigned long gap, unsigned long ref, unsigned long pct)
{
	unsigned long diff;

	if (!ref)
		return false;
	diff = gap > ref ? gap - ref : ref - gap;
	return (unsigned long long)diff * 100ULL <= (unsigned long long)ref * pct;
}

static bool nct_vrm_prefetch_near(unsigned long gap, unsigned long ref)
{
	return nct_vrm_prefetch_within(gap, ref, NCT_VRM_PREFETCH_JITTER_PCT);
}

enum nct_vrm_prefetch_beat {
	NCT_VRM_BEAT_NONE, /* no rhythm: refresh on the read */
	NCT_VRM_BEAT_ON,
	NCT_VRM_BEAT_EXTRA, /* another reader inside a known rhythm */
};

static enum nct_vrm_prefetch_beat nct_vrm_prefetch_lock_on(struct nct_vrm_prefetch* st,
	unsigned long interval_ms, unsigned long burst_ms)
{
	st->interval_ms = interval_ms;
	st->last_burst_ms = burst_ms;
	if (st->stable < 8)
		st->stable++;
	return NCT_VRM_BEAT_ON;
}

/* Fold a new burst into the rhythm. gap[0] is the gap that just ended. */
static enum nct_vrm_prefetch_beat nct_vrm_prefetch_learn(struct nct_vrm_prefetch* st,
	unsigned long now_ms)
{
	unsigned long gap[3] = { 0, 0, 0 };
	unsigned long since = now_ms - st->last_burst_ms;
	unsigned long prev = now_ms;
	unsigned i;

	for (i = 0; i < st->seen_n; i++) {
		gap[i] = prev - st->seen_ms[i];
		prev = st->seen_ms[i];
	}
	st->seen_ms[2] = st->seen_ms[1];
	st->seen_ms[1] = st->seen_ms[0];
	st->seen_ms[0] = now_ms;
	if (st->seen_n < 3)
		st->seen_n++;

	/* On time, or back on the last confirmed rhythm after a miss (which
	 * restarted last_burst_ms, so since is the plain gap there).
	 */
	if (i && nct_vrm_prefetch_near(since, st->interval_ms))
		return nct_vrm_prefetch_lock_on(st, (st->interval_ms * 3 + since) / 4, now_ms);
	/* Two equal gaps are a new rhythm, faster or slower. */
	if (gap[1] && nct_vrm_prefetch_near(gap[0], gap[1])) {
		st->stable = 0;
		return nct_vrm_prefetch_lock_on(st, (gap[0] + gap[1]) / 2, now_ms);
	}
	if (st->stable && since < st->interval_ms)
		return NCT_VRM_BEAT_EXTRA;
	/* The burst before this one was out of place (another reader, close enough
	 * to pass for a beat), so this one looks late. Two gaps still make two
	 * intervals. Checked before the two-reader test, which would double it.
	 */
	if (st->stable && nct_vrm_prefetch_within(gap[0] + gap[1], st->interval_ms * 2,
			NCT_VRM_PREFETCH_PAIR_PCT))
		return nct_vrm_prefetch_lock_on(st, st->interval_ms, now_ms);
	/* short, long, short: two readers. Time it from the one after the long gap. */
	if (gap[2] && nct_vrm_prefetch_near(gap[0], gap[2])) {
		bool after_long = gap[0] >= gap[1];

		st->stable = 0;
		nct_vrm_prefetch_lock_on(st, gap[0] + gap[1], after_long ? now_ms : st->seen_ms[1]);
		return after_long ? NCT_VRM_BEAT_ON : NCT_VRM_BEAT_EXTRA;
	}
	st->stable = 0;
	st->last_burst_ms = now_ms;
	return NCT_VRM_BEAT_NONE;
}

/* sample_age_ms is the age of the published sample, or a huge value when
 * nothing has been published. timer_ms is when the armed prefetch starts: 0
 * if it is running, ~0UL if none is armed. floor_ms is the 20 ms demand floor.
 *
 * NOW: refresh on this read. A non-zero delay_ms (re)arms the prefetch,
 * whatever act is. NONE with no delay: leave everything as it is.
 */
static struct nct_vrm_prefetch_plan nct_vrm_prefetch_note(struct nct_vrm_prefetch* st,
	unsigned long now_ms, unsigned long sample_age_ms, unsigned long timer_ms,
	unsigned long floor_ms)
{
	struct nct_vrm_prefetch_plan plan = { NCT_VRM_PREFETCH_NOW, 0 };
	enum nct_vrm_prefetch_beat beat;

	/* now_ms is read before the lock, so of two readers on two CPUs the
	 * second one in can carry the earlier time. Same burst.
	 */
	if (st->burst_open && now_ms < st->seen_ms[0] + nct_vrm_prefetch_window_ms(st))
		return (struct nct_vrm_prefetch_plan){ NCT_VRM_PREFETCH_NONE, 0 };

	st->burst_open = true;
	st->burst_seq++;
	/* Frozen for a debug read. A same-burst note returned above. */
	st->age_at_read_ms = sample_age_ms;
	st->age_at_read_valid = sample_age_ms != ~0UL;

	beat = nct_vrm_prefetch_learn(st, now_ms);
	if (beat == NCT_VRM_BEAT_EXTRA) {
		if (sample_age_ms < NCT_VRM_PREFETCH_STALE_MS || timer_ms <= NCT_VRM_PREFETCH_BURST_MS)
			plan.act = NCT_VRM_PREFETCH_NONE;
		return plan;
	}

	/* The previous prefetch finished early when age is still well under
	 * the interval but past the margin. Shorten the duration we subtract
	 * so the next one starts later. A miss (age near the whole interval)
	 * is not this case.
	 */
	if (beat == NCT_VRM_BEAT_ON && st->expect && sample_age_ms < st->interval_ms / 2 &&
		sample_age_ms > NCT_VRM_PREFETCH_MARGIN_MS) {
		unsigned long early = sample_age_ms - NCT_VRM_PREFETCH_MARGIN_MS;
		unsigned long dur = nct_vrm_prefetch_dur(st);

		if (st->interval_ms >= NCT_VRM_PREFETCH_CAREFUL_MS) {
			unsigned long last = early < NCT_VRM_PREFETCH_SLACK_MS ? early : NCT_VRM_PREFETCH_SLACK_MS;

			early -= last - (last + NCT_VRM_PREFETCH_CAREFUL_DIV - 1) / NCT_VRM_PREFETCH_CAREFUL_DIV;
		}
		st->duration_ms = dur > early + NCT_VRM_PREFETCH_MIN_DUR_MS ?
			dur - early : NCT_VRM_PREFETCH_MIN_DUR_MS;
	}
	st->expect = false;

	/* When to start the sample for the *next* burst, whether this read is a
	 * hit or a fallback. A hit must re-arm; a fallback must arm too, or the
	 * next read is one interval old again.
	 */
	plan.delay_ms = nct_vrm_prefetch_delay_ms(st, now_ms, floor_ms);
	if (plan.delay_ms && sample_age_ms < st->interval_ms / 2)
		plan.act = NCT_VRM_PREFETCH_LATER;
	st->last_act = plan.act;
	/* The armed sample is about to publish: it is this read's refresh.
	 * Moving its timer would push it past every poll. A timer further out
	 * belongs to a slower rhythm and must not hold this reader back.
	 */
	if (plan.act == NCT_VRM_PREFETCH_NOW && timer_ms <= NCT_VRM_PREFETCH_BURST_MS)
		plan = (struct nct_vrm_prefetch_plan){ NCT_VRM_PREFETCH_NONE, 0 };
	return plan;
}

#endif
