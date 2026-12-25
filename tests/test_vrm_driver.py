"""The real nct6687_vrm.inc.c on a virtual clock: what a reader gets, and what it costs.

tests/vrm_driver.c compiles the driver against tests/kshim and a fake EC, then
plays readers against it. Every number is virtual time, so a loaded machine
cannot change a result. The lock and port rules (no sleep under a spinlock, no
nested EC lock, page 0xFF between EC accesses) abort the run by themselves.
"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

# A sample aims to finish 40 ms before the read, plus 80 ms of timer slack.
FRESH_MS = 130
ENODATA = -61


def _out(c_driver_bin: Path, *args: str) -> str:
    return subprocess.check_output([str(c_driver_bin), *args], text=True)


def _run(c_driver_bin: Path, *readers: str, ms: int = 60_000, warm: int = 10_000,
         opts: tuple[str, ...] = ()) -> dict[str, int]:
    """Readers are KIND:PERIOD:START[:STOP]; c = vrm_cpu, f = all channels, n = all but the iGPU
    rail, s = stock only."""
    text = _out(c_driver_bin, *opts, "run", str(ms), str(warm), *readers)
    pairs = (line.split("=", 1) for line in text.splitlines())
    return {k: int(v) for k, v in pairs if "," not in v}


# ---- one reader


@pytest.mark.parametrize("period", [500, 998, 1000, 1002, 2000, 5000])
@pytest.mark.parametrize("late", [0, 60])
def test_a_steady_reader_gets_one_fresh_sample_per_poll(
    c_driver_bin: Path, period: int, late: int
) -> None:
    # Live box under load, 2026-12-24: the prefetch worker starts 29 ms late
    # (median), 64 ms at worst.
    got = _run(c_driver_bin, f"f:{period}:300", ms=20_000 + 40 * period, warm=20_000,
               opts=(f"--jitter={late}", f"--latency={late}"))
    assert got["r0_nodata"] == 0
    assert got["r0_age_max"] <= FRESH_MS + late
    assert abs(got["samples"] - got["r0_n"]) <= 1


@pytest.mark.parametrize("period", [500, 990, 998, 1000, 1010, 2000])
def test_a_reader_never_sees_the_same_stock_scan_twice(c_driver_bin: Path, period: int) -> None:
    # Live box, 2026-12-24: 11 of 39 one-second polls returned the previous
    # fan, temperature and voltage values. The scan waited a strict HZ after
    # the last one finished, and the next poll came a few ms sooner.
    got = _run(c_driver_bin, f"s:{period}:300")
    assert got["r0_no_new_scan"] == 0
    assert abs(got["scans"] - got["r0_n"]) <= 1


def test_the_prefetch_also_scans_the_stock_channels(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300")
    assert got["r0_stock_age_max"] <= FRESH_MS
    # On the prefetch worker: no other work item is woken.
    assert got["queued"] == 0


def test_the_stock_scan_stays_near_1hz_for_fast_readers(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:200:300")
    assert 45 <= got["scans"] <= 57  # 50 s


@pytest.mark.parametrize("hud", [350, 440, 499])
@pytest.mark.parametrize("sloppy", [(), ("--jitter=5", "--latency=10"), ("--jitter=30", "--latency=30")])
def test_hwinfo_next_to_a_hud_gets_a_new_scan_every_poll(
    c_driver_bin: Path, hud: int, sloppy: tuple[str, ...]
) -> None:
    # The owner's setup: hwinfo at 1 Hz, the VRM HUD at 5 Hz.
    got = _run(c_driver_bin, "f:998:300", f"c:200:{hud}", opts=sloppy)
    assert got["r0_no_new_scan"] == 0
    assert got["r0_stock_age_max"] <= 500
    assert abs(got["scans"] - got["r0_n"]) <= 5
    # hwinfo lands inside the HUD's rhythm. That must not break it.
    assert got["interval"] < 300
    assert got["r1_age_max"] <= 250


def test_a_hud_reads_three_words_and_no_stock_registers(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "c:200:300")
    assert got["scans"] == 0
    # 3 words a sample, and all 8 every 2 s.
    assert got["words"] < got["samples"] * 3.6


def test_a_fan_daemon_alone_causes_no_pmbus_traffic(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "s:1000:300", warm=20_000)
    assert got["samples"] == 0
    assert got["words"] == 0


def test_a_stock_pass_does_not_wake_a_worker_per_channel(c_driver_bin: Path) -> None:
    # The VRM reader left, so the 1 Hz background rate holds for 10 s. A pass
    # calls the hook 29 times; only a sample or a scan that is due wakes one.
    got = _run(c_driver_bin, "c:200:300:3000", "s:100:300", ms=12_000, warm=4000)
    assert got["samples"] >= 6
    assert got["queued"] <= got["samples"] + got["scans"] + 2


def test_ec_traffic_stops_after_the_last_reader(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300:20000", warm=35_000)
    assert (got["samples"], got["scans"], got["idle"]) == (0, 0, 1)


# ---- what it costs. An EC port access takes about 6 us on MS-7D89 (323 of them
# in a 1.98 ms sample, 2026-12-24), so accesses are the CPU time.


def _per_s(got: dict[str, int], key: str, seconds: int = 50) -> float:
    return got[key] / seconds


@pytest.mark.parametrize(
    ("readers", "vrm", "stock"),
    [
        # Was 323 + 304 a second.
        (("f:1000:300",), 205, 220),
        # Was 800.
        (("c:200:300",), 500, 5),
        # Was 1840 + 340: every HUD sample was a full one while hwinfo ran.
        (("f:998:300", "c:200:390"), 700, 220),
    ],
)
def test_ec_accesses_stay_within_budget(
    c_driver_bin: Path, readers: tuple[str, ...], vrm: int, stock: int
) -> None:
    got = _run(c_driver_bin, *readers, ms=90_000, warm=40_000,
               opts=("--mux-keep", "--fast=255", "--hidden", "--jitter=5", "--latency=10",
                     "--word-us=6000:12000"))
    assert _per_s(got, "vrm_ports") <= vrm
    assert _per_s(got, "stock_ports") <= stock


# ---- vrm_fast bit 64: the START check through a window left open


def _open(c_driver_bin: Path, mode: str) -> dict[str, int]:
    return _run(c_driver_bin, "f:1000:300", ms=300_000, warm=150_000,
                opts=("--fast=127", f"--open={mode}", "--word-us=6000:12000", "--latency=10"))


def test_the_open_check_is_used_once_it_is_proven(c_driver_bin: Path) -> None:
    plain = _run(c_driver_bin, "f:1000:300", ms=300_000, warm=150_000,
                 opts=("--fast=63", "--word-us=6000:12000", "--latency=10"))
    got = _open(c_driver_bin, "live")
    assert (got["open_proof"], got["open_dead"]) == (1, 0)
    # Three accesses fewer for every word.
    assert got["vrm_ports"] <= plain["vrm_ports"] - 2.9 * got["words"]


@pytest.mark.parametrize("mode", ["latched", "done", "blocks"])
def test_an_ec_the_open_check_does_not_work_on_loses_nothing(c_driver_bin: Path, mode: str) -> None:
    # latched: shows what was written, so never done. done: always done, the
    # dangerous one. blocks: no word finishes while the window is open.
    plain = _run(c_driver_bin, "f:1000:300", ms=300_000, warm=150_000,
                 opts=("--fast=63", "--word-us=6000:12000", "--latency=10"))
    got = _open(c_driver_bin, mode)
    assert (got["open_proof"], got["open_dead"]) == (0, 1)
    assert got["early_fetch"] == 0
    assert got["bad_values"] == 0
    assert got["r0_nodata"] == 0
    # The other shortcuts stay on.
    assert got["shortcuts_dead"] == 0
    assert got["vrm_ports"] <= plain["vrm_ports"] * 1.02


# ---- channels nobody reads


def test_a_scan_skips_channels_nobody_reads(c_driver_bin: Path) -> None:
    every = _run(c_driver_bin, "s:1000:300", warm=10_000)
    some = _run(c_driver_bin, "s:1000:300", warm=10_000, opts=("--hidden",))
    # Five voltages and two temperatures, two registers of four accesses each.
    assert every["stock_ports"] - some["stock_ports"] == pytest.approx(7 * 8 * every["scans"], rel=0.03)


def test_the_first_read_of_a_skipped_channel_is_new(c_driver_bin: Path) -> None:
    got = {k: int(v) for k, v in (x.split("=") for x in _out(c_driver_bin, "hidden").splitlines())}
    assert got["in0_scanned_s_ago"] == 0
    assert got["in5_scanned_s_ago"] == 300
    assert got["in5_age_ms"] == 0
    # Only that one was read, not the other hidden ones.
    assert got["in6_scanned_s_ago"] == 300
    assert got["whole_scans"] == 0
    assert got["in5_kept_fresh"] == 1
    assert got["in5_dropped_again"] == 1


@pytest.mark.parametrize("readers", [("f:1000:300",), ("s:1000:300",), ("f:998:300", "c:200:390")])
def test_vrm_mos_and_its_low_and_high_follow_the_sensor(
    c_driver_bin: Path, readers: tuple[str, ...]
) -> None:
    # The sensor climbs from 38.5 C by a degree a minute.
    got = _run(c_driver_bin, *readers, ms=310_000, opts=("--hidden",))
    assert (got["mos"], got["mos_min"], got["mos_max"]) == (43_500, 38_500, 43_500)


def test_an_unattached_flow_meter_is_not_read(c_driver_bin: Path) -> None:
    # attrs asks is_visible, as registering the group does.
    got = [int(_run(c_driver_bin, "s:1000:300", opts=o)["stock_ports"]) for o in ((), ("--ec08",))]
    assert got[1] > got[0]


@pytest.mark.parametrize("word_us", ["4400:4400", "7000:10000", "9000:13000"])
def test_one_check_per_word_is_enough(c_driver_bin: Path, word_us: str) -> None:
    # Live, 2026-12-24: words took 7-10 ms, the learned wait stopped at 8 ms,
    # and half the words needed a second check.
    got = _run(c_driver_bin, "f:1000:300", ms=120_000, warm=30_000, opts=(f"--word-us={word_us}",))
    assert got["wakeups"] <= got["words"] * 1.35
    assert got["r0_age_max"] <= FRESH_MS


# ---- lite samples for the HUD, full ones for the rest


@pytest.mark.parametrize("hud", range(350, 550, 20))
@pytest.mark.parametrize("sloppy", [(), ("--jitter=30", "--latency=30")])
@pytest.mark.parametrize("word_us", ["4400:4400", "7000:10000"])
def test_a_full_reader_next_to_a_hud_sees_one_sample(
    c_driver_bin: Path, hud: int, sloppy: tuple[str, ...], word_us: str
) -> None:
    # Slow words: a full sample takes 75 ms, as on the live box. Planned with
    # the 40 ms of a mixed run, it was still going when the reader came, who
    # then got the one from the poll before, a second old.
    # --ramp: POUT and PIN are equal only if one sample read both.
    got = _run(c_driver_bin, "f:998:300", f"c:200:{hud}", opts=("--ramp", f"--word-us={word_us}", *sloppy))
    assert got["torn"] == 0
    # The full sample before each of its polls, not one per HUD poll.
    assert got["full_age_max"] <= (450 if sloppy else 330)
    assert got["words"] <= got["samples"] * 5.5


@pytest.mark.parametrize("at", range(20_050, 22_050, 170))
def test_one_run_of_sensors_during_a_hud_sees_one_sample(c_driver_bin: Path, at: int) -> None:
    # Nobody announced it, so the last sample was most likely a lite one.
    got = _run(c_driver_bin, "c:200:300", f"f:1000:{at}:{at + 100}", ms=25_000, opts=("--ramp",))
    assert got["r1_n"] == 1
    assert got["torn"] == 0
    # Its first fan read may wait for the HUD's sample to finish, no longer.
    assert got["wait_ms_max"] <= 50


def test_full_samples_stop_soon_after_the_full_reader(c_driver_bin: Path) -> None:
    # hwinfo closes at 20 s, the HUD stays. Two missed polls later the HUD is
    # alone again: 3 words, and all 8 every 2 s.
    got = _run(c_driver_bin, "f:1000:300:20000", "c:200:390", ms=60_000, warm=22_500)
    assert got["words"] < got["samples"] * 3.6


# ---- two readers


@pytest.mark.parametrize("offset", [180, 300, 380, 620, 700, 820])
def test_two_1hz_readers_share_one_sample(c_driver_bin: Path, offset: int) -> None:
    # Live box, 2026-12-24: prefetch_state sat in "fallback" with samples
    # 183-386 ms old. Neither gap looked steady, so the rhythm never locked.
    got = _run(c_driver_bin, "f:1000:300", f"c:1000:{300 + offset}")
    assert abs(got["samples"] - 50) <= 1
    ages = sorted((got["r0_age_max"], got["r1_age_max"]))
    assert ages[0] <= FRESH_MS
    # The other one reads the same sample, the shorter gap later.
    assert ages[1] <= FRESH_MS + min(offset, 1000 - offset)


def test_two_readers_half_a_period_apart_are_one_faster_rhythm(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300", "c:1000:800")
    assert got["interval"] == 500
    # The HUD's lite sample takes 25 ms less than a full one, so it waits longer.
    assert max(got["r0_age_max"], got["r1_age_max"]) <= FRESH_MS + 25


# ---- a change of pace


@pytest.mark.parametrize("slow", [1000, 5000, 20_000, 60_000])
def test_a_fast_reader_is_not_held_back_by_a_slow_one(c_driver_bin: Path, slow: int) -> None:
    # The timer of the slow rhythm was still armed, and any armed timer made
    # the read skip its own refresh: a HUD opened between two 20 s polls
    # showed one frozen value for up to 19.8 s.
    stop = 300 + 3 * slow + 100
    hud = stop + min(slow // 2, 2000)
    got = _run(c_driver_bin, f"f:{slow}:300:{stop}", f"c:200:{hud}",
               ms=stop + 20_000, warm=hud + 100)  # from the HUD's second read on
    # An early read inside a known rhythm waits for that rhythm's own sample
    # until the cache is NCT_VRM_PREFETCH_STALE_MS (1 s) old.
    assert got["r1_age_max"] <= 1000


def test_after_a_change_of_pace_the_prefetch_takes_over(c_driver_bin: Path) -> None:
    # The refresh on the read must finish before the timer it armed fires, or
    # the timer finds a young sample and every later read has to refresh too.
    got = _run(c_driver_bin, "f:1000:300:30000", "c:200:30300", warm=32_000)
    assert got["queued"] == 0
    assert got["r1_age_max"] <= FRESH_MS + 20


def test_a_new_reader_is_refreshed_on_every_read_until_it_locks(c_driver_bin: Path) -> None:
    # Only the third read is measured: it sees the second one's refresh, though
    # the sample was under a second old then.
    got = _run(c_driver_bin, "c:300:20000", ms=20_700, warm=20_500)
    assert got["r0_n"] == 1
    assert got["r0_age_max"] <= 300


def test_an_uneven_reader_is_refreshed_on_the_read(c_driver_bin: Path) -> None:
    # 400, 600, 400 ... has no gap within 30% of the next; so read by read.
    got = _run(c_driver_bin, "c:1000:300:8000", "c:1000:700:8000", "c:3100:900:8000", ms=8000, warm=2000)
    assert max(got["r0_age_max"], got["r1_age_max"]) <= 1000


def test_a_slow_reader_after_a_fast_one_is_never_two_polls_behind(c_driver_bin: Path) -> None:
    # The session also waited for the gap between reads, which the cache is
    # always one sample short of, so it dropped the second refresh (1.9 s old).
    got = _run(c_driver_bin, "c:200:300:30000", "f:1000:30300", warm=30_100)
    assert got["r1_age_max"] <= 1000


# ---- failures, load, suspend, unload


def test_a_wedged_vr_backs_off_then_recovers(c_driver_bin: Path) -> None:
    during = _run(c_driver_bin, "f:1000:300", ms=60_000, warm=30_000, opts=("--fail=10000:60000",))
    assert during["samples"] == 0
    assert during["r0_nodata"] == during["r0_n"]
    assert during["words"] <= 5  # one try every 8 s
    assert during["pwm9"] == ENODATA
    after = _run(c_driver_bin, "f:1000:300", ms=60_000, warm=40_000, opts=("--fail=10000:25000",))
    assert after["r0_nodata"] == 0
    assert after["pwm9"] == 87 * 2  # 48 W out, 55 W in; 100% is 200
    assert after["r0_age_max"] <= FRESH_MS


@pytest.mark.parametrize("seed", range(1, 25))
def test_random_faults_never_leak_and_always_heal(c_driver_bin: Path, seed: int) -> None:
    # A minute of random error statuses, hung STARTs and lost PAGE writes, and
    # on every third seed a page port that is stuck for 3 s. The words are
    # constant, so a wrong value can only be a failed read or the other PAGE.
    rate = (3, 10, 30, 100)[seed % 4]
    opts = [f"--chaos={rate}:60000", f"--seed={seed}", f"--fast={(0, 1, 63, 255)[seed % 4]}",
            "--jitter=20", "--latency=20"]
    opts += ["--gt"] if seed % 2 else []
    opts += ["--mux-keep"] if seed % 5 < 2 else []
    opts += ["--stuck=20000:23000"] if seed % 3 == 0 else []
    got = _run(c_driver_bin, "f:1000:300", "c:200:437", ms=100_000, warm=75_000, opts=tuple(opts))
    assert got["chaos_hits"] > 0
    assert got["bad_values"] == 0
    assert got["early_fetch"] == 0
    # Master off, and the firmware's port and speed back, whenever the EC is free.
    assert got["left_armed"] == 0
    assert (got["r0_nodata"], got["r1_nodata"], got["pwm9"]) == (0, 0, 87 * 2)
    # Fans and pwm writes wait for this lock.
    assert got["lock_ms_max"] < 500


@pytest.mark.parametrize("fast", [1, 255])
def test_an_igpu_rail_at_0_v_is_a_reading_not_a_failure(c_driver_bin: Path, fast: int) -> None:
    # "0 V means the shortcuts broke the read" also ran on PAGE 1, where 0 V is
    # normal: with vrm_fast=31 the GT channels were N/A and logged a failure
    # every 8 s.
    got = _run(c_driver_bin, "f:1000:300", opts=("--gt-off", f"--fast={fast}"))
    assert got["r0_nodata"] == 0
    assert got["bad_values"] == 0
    assert got["log_lines"] <= 1  # what the firmware left in 0x61/0x62


@pytest.mark.parametrize("gt", [(), ("--gt",)])
@pytest.mark.parametrize("late", [60, 90])
def test_a_late_sample_costs_one_poll_not_the_next_fifteen(
    c_driver_bin: Path, gt: tuple[str, ...], late: int
) -> None:
    # Live box, 2026-12-24: a sample that finished 11 ms after its read set the
    # phase of the next one, so 15 polls in a row got a value 0.7 to 1 s old.
    # The kernel starts the worker 29 ms late (median), 64 ms at worst.
    old = n = 0
    for seed in (1, 2, 3, 4):
        got = _run(c_driver_bin, "f:998:300", ms=310_000,
                   opts=("--fast=255", "--word-us=6500:13500", "--jitter=5",
                         f"--latency={late}", f"--seed={seed}", *gt))
        old, n = old + got["r0_old"], n + got["r0_n"]
    assert old <= n * (0.002 if late == 60 else 0.015)


@pytest.mark.parametrize("late_ms", [90, 120, 160, 300])
@pytest.mark.parametrize("readers", [("f:998:300",), ("c:200:300",)])
def test_one_late_worker_costs_one_poll(
    c_driver_bin: Path, readers: tuple[str, ...], late_ms: int
) -> None:
    got = _run(c_driver_bin, *readers, opts=("--fast=255", f"--late-once=30000:{late_ms}"))
    calm = _run(c_driver_bin, *readers, opts=("--fast=255",))
    assert got["r0_old"] <= calm["r0_old"] + (1 if readers[0][0] == "f" else 2)


# ---- the iGPU rail


@pytest.mark.parametrize("readers", [("f:998:300",), ("f:998:300", "c:200:440")])
def test_an_idle_igpu_reads_0_and_not_its_last_busy_value(
    c_driver_bin: Path, readers: tuple[str, ...]
) -> None:
    # Live box, 2026-12-24: an idle iGPU's current sense reads -0.2 to -0.9 A.
    # Negatives were dropped, so 4.8 A stayed on show and every poll logged.
    busy = _run(c_driver_bin, *readers, opts=("--gt", "--word=0x8c:200"))
    assert busy["gt_iout"] == 30_000
    idle = _run(c_driver_bin, *readers, opts=("--gt-idle=30000", "--word=0x8c:200"))
    assert idle["gt_iout"] == 0
    assert idle["log_lines"] <= 1
    assert idle["r0_nodata"] == 0


@pytest.mark.parametrize("hud", [350, 440, 499])
def test_the_igpu_rail_does_not_slow_the_hud(c_driver_bin: Path, hud: int) -> None:
    # It was read inside the CPU sample: HUD values up to 0.4 s old, and a sixth
    # of its samples lost. Word times as on the live box.
    opts = ("--fast=255", "--word-us=7000:13000", "--jitter=5", "--latency=30")
    off, on = (_run(c_driver_bin, "f:998:300", f"c:200:{hud}", opts=(*opts, *gt))
               for gt in ((), ("--gt",)))
    assert on["samples"] >= off["samples"] - 6  # of 250
    assert on["r1_age_p95"] <= off["r1_age_p95"] + 30
    assert on["r1_nodata"] == on["r0_nodata"] == 0
    # The iGPU values are read once per pass of their reader, not long before it.
    assert on["gt_words"] <= 7 * (on["r0_n"] + 13)
    assert on["gt_age_max"] <= 500


def test_a_lone_reader_gets_both_rails_equally_fresh(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300", opts=("--gt", "--word-us=7000:13000"))
    assert got["r0_age_max"] <= FRESH_MS
    assert got["gt_age_max"] <= FRESH_MS


@pytest.mark.parametrize("reader", ["c:200:300", "n:1000:300"])
def test_the_igpu_rail_is_not_read_when_nobody_shows_it(c_driver_bin: Path, reader: str) -> None:
    got = _run(c_driver_bin, reader, opts=("--gt",))
    assert got["gt_words"] == 0


def test_a_rare_reader_of_the_igpu_rail_waits_for_a_new_value(c_driver_bin: Path) -> None:
    # `sensors` by hand while only the HUD runs: not the value from its last run.
    got = _run(c_driver_bin, "f:20000:300", "c:200:440", ms=100_000,
               opts=("--gt", "--word-us=7000:13000"))
    assert got["gt_age_max"] <= 500
    assert got["gt_wait_max"] <= 150


def test_a_dead_igpu_rail_costs_the_others_nothing(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300", "c:200:440", opts=("--gt-dead",))
    assert got["r1_nodata"] == 0
    assert got["r1_age_max"] <= 300
    assert got["gt_words"] <= 12  # one try every 8 s, not one per read
    assert got["bad_values"] == 0


def test_the_vr_is_left_on_the_cpu_rail(c_driver_bin: Path) -> None:
    # Unload and a warm reboot keep the VR's PAGE; other readers expect 0.
    for readers in (("f:1000:300",), ("f:1000:300", "c:200:440")):
        assert _run(c_driver_bin, *readers, opts=("--gt",))["vr_page"] == 0


def test_a_failed_first_sample_does_not_delay_the_first_read(c_driver_bin: Path) -> None:
    got = _run(c_driver_bin, "f:1000:300", ms=5000, warm=1200, opts=("--fail=0:200",))
    assert got["r0_nodata"] == 0


def test_suspend_stops_the_work_and_resume_drops_the_old_values(c_driver_bin: Path) -> None:
    got = dict(line.split("=") for line in _out(c_driver_bin, "suspend").splitlines())
    assert got["work_after_suspend"] == "0"
    # Between resume and the first sample there is no reading, not an old one.
    assert int(got["stale_read"]) == ENODATA
    assert got["age_after_resume"] == "0"
    assert got["fresh_read"] == "1200"
    # The VR may have lost its PAGE. min/max survive.
    assert got["page_rewritten"] == "1"
    assert got["hist_kept"] == "1"
    assert got["stock_rescanned"] == "1"


def test_unload_leaves_nothing_queued(c_driver_bin: Path) -> None:
    got = dict(line.split("=") for line in _out(c_driver_bin, "teardown").splitlines())
    assert got == {"work_left": "0", "ec_touched": "0"}


# ---- the published files


def _attrs(c_driver_bin: Path, *opts: str) -> list[str]:
    return _out(c_driver_bin, *opts, "attrs").splitlines()


def test_each_channel_publishes_the_names_sensors_and_hwinfo_need(c_driver_bin: Path) -> None:
    names = _attrs(c_driver_bin, "--ec08")
    assert len(names) == len(set(names))
    want = {"vrm_cpu", "vrm_cpu_full", "vrm_sample_age", "vrm_sample_age_at_read",
            "vrm_prefetch_state", "vrm_busy_ns", "pwm9", "pwm9_label", "temp3_min", "temp3_max",
            "in24_input", "in24_label"}
    for ch in ("in20", "in21", "curr1", "curr3", "temp20", "temp22"):
        want |= {f"{ch}_{x}" for x in ("input", "label", "min", "max")}
    # power min/max would print max first, and power has no "low" label.
    for ch in ("power1", "power3"):
        want |= {f"{ch}_{x}" for x in ("input", "label", "input_lowest", "input_highest")}
    # No flow1: the fake EC has no flow meter. No pwm10: it would alias pwm1.
    assert set(names) == want


def test_gt_channels_only_with_vrm_gt(c_driver_bin: Path) -> None:
    extra = set(_attrs(c_driver_bin, "--gt")) - set(_attrs(c_driver_bin))
    assert {n.split("_")[0] for n in extra} == {
        "in22", "in23", "curr2", "curr4", "power2", "power4", "temp21",
    }


def test_ec08_channels_only_on_the_matching_board(c_driver_bin: Path) -> None:
    assert not [n for n in _attrs(c_driver_bin) if n.startswith(("in24", "flow1"))]
