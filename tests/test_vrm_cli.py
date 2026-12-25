"""Userspace reader must not loop against a loaded nct6687.ko."""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import nct6687_vrm as vrm

# nct6687_vrm_port.c stdout. Millisi are already decoded; raw words are separate.
_PORT_STDOUT = """\
page=0
addr=192
base=2592
vout_mv=1234
vin_mv=12000
iout_ma=22900
pout_uw=50000000
temp_mc=40000
iin_ma=5610
pin_uw=101000000
eff_pcm=49505
vout_mode=64
vout_raw=229
vin_raw=1200
iout_raw=229
pout_raw=50
temp_raw=40
iin_raw=561
pin_raw=101
"""


def test_loaded_without_force_is_blocked() -> None:
    assert vrm.userspace_guard(loaded=True, force=False, looping=False) is not None


def test_one_shot_force_is_allowed() -> None:
    assert vrm.userspace_guard(loaded=True, force=True, looping=False) is None


def test_force_loop_while_loaded_is_blocked() -> None:
    msg = vrm.userspace_guard(loaded=True, force=True, looping=True)
    assert msg is not None
    assert "--loop" in msg


def test_unloaded_loop_is_allowed() -> None:
    assert vrm.userspace_guard(loaded=False, force=False, looping=True) is None


def test_temp_probe_uses_linear11_millisi() -> None:
    text = vrm.format_temp_probe(
        {"temp2_ok": 1, "temp2_raw": 0x07FB, "temp2_mc": -5000, "temp3_ok": 0}
    )
    assert "-5.0 °C" in text
    assert "2043" not in text
    assert "no answer" in text


def test_text_output_has_the_drivers_labels_order_and_one_value_column() -> None:
    # Labels and order of nct_vrm_chans[], which is what sensors shows.
    want = ["VOUT", "VIN", "IOUT", "IIN", "POUT", "PIN", "EFFICIENCY", "TEMP"]
    for page, tag in ((0, "VRM"), (1, "VRM GT")):
        sample = vrm._sample_from_port_text(
            _PORT_STDOUT, base=0xA20, addr=0xC0, page=page, vout_exp=-10
        )
        text = vrm.format_sensors(sample) + vrm.format_temp_probe({})
        rows = [line for line in text.splitlines()[2:] if line]
        labels = [r.split(":")[0] for r in rows]
        assert labels[: len(want)] == [f"{tag} {w}" for w in want]
        # Every value ends in the same column.
        assert {len(r.split("  (")[0]) for r in rows} == {33}


def test_port_tool_compiles(tmp_path: Path) -> None:
    src = Path(__file__).resolve().parents[1] / "nct6687_vrm_port.c"
    out = tmp_path / "nct6687_vrm_port"
    subprocess.check_call(
        [
            "cc",
            "-Wall",
            "-Werror",
            "-Wno-unused-function",
            "-DNCT_VRM_MAILBOX_HOST",
            "-o",
            str(out),
            str(src),
        ]
    )
    for bad in (
        ["--base", "not-hex"],
        ["--base", "0x10"],
        ["--addr", "0x1ff"],
        ["--port", "2"],
        ["--page", "2"],
    ):
        proc = subprocess.run([str(out), *bad], capture_output=True, text=True, check=False)
        assert proc.returncode == 2, (bad, proc.returncode, proc.stderr)


def test_port_text_json_emits_millisi() -> None:
    sample = vrm._sample_from_port_text(
        _PORT_STDOUT,
        base=0xA20,
        addr=0xC0,
        page=0,
        vout_exp=-10,
    )
    sensors = vrm.format_sensors(sample)
    assert "1.234" in sensors
    assert "direct-R3" in sensors

    data = json.loads(json.dumps(vrm.json_sample(sample, {}, temps=False)))
    assert "controller_mc" not in data
    assert data["rail"] == "CPU"
    assert data["vout_mv"] == 1234
    assert data["vin_mv"] == 12000
    assert data["iout_ma"] == 22900
    assert data["iin_ma"] == 5610
    assert data["pout_uw"] == 50000000
    assert data["pin_uw"] == 101000000
    assert data["eff_pcm"] == 49505
    assert data["temp_mc"] == 40000
    assert data["vout_raw"] == 229
    assert "sts_page_wr" not in data


def test_json_keeps_the_extra_temperatures() -> None:
    # --json --temps read the two registers and then printed neither.
    sample = vrm._sample_from_port_text(
        _PORT_STDOUT, base=0xA20, addr=0xC0, page=0, vout_exp=-10
    )
    data = vrm.json_sample(sample, {"temp2_ok": 1, "temp2_mc": 40000, "temp3_ok": 0}, temps=True)
    assert data["controller_mc"] == 40000
    assert data["temp_pin_mc"] is None


def _port_tree(tmp_path: Path, *, bin_mtime: int, c_mtime: int, h_mtime: int) -> Path:
    (tmp_path / "dkms").mkdir()
    for path, mtime in (
        (tmp_path / "nct6687_vrm_port.c", c_mtime),
        (tmp_path / "dkms" / "nct6687_vrm_mux.h", h_mtime),
        (tmp_path / "nct6687_vrm_port", bin_mtime),
    ):
        path.write_text("")
        os.utime(path, (mtime, mtime))
    return tmp_path


def test_port_bin_rebuilds_when_a_dkms_header_is_newer(tmp_path, monkeypatch) -> None:
    root = _port_tree(tmp_path, bin_mtime=200, c_mtime=100, h_mtime=300)
    calls: list[list[str]] = []
    monkeypatch.setattr(vrm.subprocess, "check_call", calls.append)
    vrm._port_bin(root)
    assert len(calls) == 1


def test_port_bin_keeps_a_binary_newer_than_every_source(tmp_path, monkeypatch) -> None:
    root = _port_tree(tmp_path, bin_mtime=300, c_mtime=100, h_mtime=200)
    calls: list[list[str]] = []
    monkeypatch.setattr(vrm.subprocess, "check_call", calls.append)
    vrm._port_bin(root)
    assert calls == []
