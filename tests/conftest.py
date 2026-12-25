"""Shared build of the C harnesses, with the sanitizers on.

A shift past the type, a signed overflow or a read past a buffer aborts the
harness, so it fails the test that ran it instead of printing a wrong number.
"""

from __future__ import annotations

import subprocess
from collections.abc import Callable
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
CFLAGS = (
    "-g",
    "-Wall",
    "-Werror",
    "-Wno-unused-function",
    "-fsanitize=undefined,address",
    "-fno-sanitize-recover=undefined",
)


@pytest.fixture(scope="session")
def build_c(tmp_path_factory: pytest.TempPathFactory) -> Callable[..., Path]:
    """build_c("name", "-DFLAG", sources=[...]) -> binary. Default source: tests/<name>.c."""

    def build(name: str, *flags: str, sources: list[str] | None = None) -> Path:
        out = tmp_path_factory.mktemp(name) / name
        srcs = [str(ROOT / s) for s in sources or [f"tests/{name}.c"]]
        subprocess.check_call(["cc", *CFLAGS, *flags, "-o", str(out), *srcs])
        return out

    return build


@pytest.fixture(scope="session")
def c_decode_bin(build_c: Callable[..., Path]) -> Path:
    return build_c("vrm_decode", "-DNCT_VRM_DECODE_HOST")


@pytest.fixture(scope="session")
def c_mailbox_bin(build_c: Callable[..., Path]) -> Path:
    return build_c("vrm_mailbox", "-DNCT_VRM_MAILBOX_HOST")


@pytest.fixture(scope="session")
def c_driver_bin(build_c: Callable[..., Path]) -> Path:
    """The real nct6687_vrm.inc.c on a virtual clock (tests/vrm_driver.c)."""
    return build_c("vrm_driver", f"-I{ROOT / 'tests' / 'kshim'}")
