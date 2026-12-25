"""Prefetch timing: one sample per poll, started so it finishes just before the next read."""

from __future__ import annotations

import subprocess
from collections.abc import Callable
from pathlib import Path

import pytest


@pytest.fixture(scope="module")
def prefetch_bin(build_c: Callable[..., Path]) -> dict[str, str]:
    out = build_c("vrm_prefetch")
    text = subprocess.check_output([str(out)], text=True)
    got: dict[str, str] = {}
    for line in text.splitlines():
        key, val = line.split("=", 1)
        got[key] = val
    return got


def test_first_reads_and_a_burst_do_not_prefetch(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["first"] == "now 0"
    assert prefetch_bin["burst"] == "none 0"
    assert prefetch_bin["seed"] == "now 0"
    # Stable on this read, but the sample is still a full interval old, so
    # the act stays now. The delay is the next period: 1000 - 80 - 40.
    assert prefetch_bin["confirm"] == "now 880"


def test_steady_1s_poll_starts_before_the_next_read(prefetch_bin: dict[str, str]) -> None:
    # The confirming sample measured 70 ms. Margin is 40. 1000 - 70 - 40 = 890.
    assert prefetch_bin["fresh_1s"] == "later 890"


def test_fallback_completion_arms_the_next_prefetch_from_the_burst(
    prefetch_bin: dict[str, str],
) -> None:
    # Confirming read at t=2000, sample ends at 2070, measured duration 70.
    # Start at 2000 + 1000 - 70 - 40 = 2890, so delay from 2070 is 820.
    assert prefetch_bin["followup"] == "820"


def test_250ms_and_2s_polls_use_the_same_margin(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["poll_250"] == "later 130"
    assert prefetch_bin["poll_2000"] == "later 1880"


def test_a_poll_faster_than_the_sample_stays_on_kick(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["fast"] == "now 0"


def test_a_30_percent_miss_drops_prefetch_until_the_cadence_returns(
    prefetch_bin: dict[str, str],
) -> None:
    assert prefetch_bin["jitter"] == "now 0"
    assert prefetch_bin["stable_after_jitter"] == "0"


def test_debug_age_is_frozen_at_the_demand_burst(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["seed_age"] == "900"
    assert prefetch_bin["seed_act"] == "now"
    # A read 20 ms later is the same burst. It must not replace the frozen age.
    assert prefetch_bin["held_age"] == "900"
    assert prefetch_bin["held_act"] == "now"
    # 60 ms is one sample, still the same poll pass.
    assert prefetch_bin["pass_60"] == "none 0"
    assert prefetch_bin["pass_60_age"] == "10"


def test_steady_poll_stays_a_hit_after_lock_in(prefetch_bin: dict[str, str]) -> None:
    # 20 reads at 1.13 s. After the first few, every one is a prefetch hit
    # under 100 ms. A hit that does not re-arm shows up as poll_late > 0.
    assert prefetch_bin["poll_late"] == "0"
    assert prefetch_bin["poll_4"].startswith("later ")
    age = int(prefetch_bin["poll_4"].split()[1])
    assert age < 100
    assert prefetch_bin["poll_19"].startswith("later ")


def test_two_paces_fall_back(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["jitter"] == "now 0"
    assert prefetch_bin["jitter_act"] == "now"


def test_an_early_prefetch_shrinks_the_duration_used_to_schedule(
    prefetch_bin: dict[str, str],
) -> None:
    # 300 ms old, margin 40: 260 early. A 1 s reader gives up 180 at once and
    # an eighth of the last 80: 327 - 190 = 137. Still inside this gap, so no
    # second refresh. The next one is 1000 - 137 - 40 = 823 ms out.
    assert prefetch_bin["early"] == "later 823"
    assert prefetch_bin["corrected_dur"] == "137"
    assert prefetch_bin["after_correct"] == "later 823"
    assert prefetch_bin["floor_dur"] == "40"
    assert prefetch_bin["dur_ign"] == "70"


def test_idle_is_three_intervals_after_the_last_burst(prefetch_bin: dict[str, str]) -> None:
    assert prefetch_bin["not_idle"] == "0"
    assert prefetch_bin["idle"] == "1"


def test_pace_change_relocks_after_two_matching_gaps(prefetch_bin: dict[str, str]) -> None:
    # One early read may be a second reader, so the 1000 ms lock stays; the
    # sample is 40 ms old, so there is nothing to refresh either.
    assert prefetch_bin["pace_miss"] == "none 0"
    assert prefetch_bin["pace_miss_interval"] == "1000"
    assert prefetch_bin["pace_adopt"] == "now 130"
    assert prefetch_bin["pace_adopt_interval"] == "250"
    assert prefetch_bin["pace_lock"] == "later 130"


def test_a_read_that_lost_the_race_for_the_lock_keeps_the_rhythm(
    prefetch_bin: dict[str, str],
) -> None:
    assert prefetch_bin["race"] == "none 0"
    assert prefetch_bin["race_stable"] == "1"
