"""Exercise the daily-summary ordering rules (include/daily_log.h) on the host.

Covers the two gates (is a recovered close usable, may a row be written) and the in-place repair that
puts an existing file back into chronological order — including the exact shape GitHub issue #149
reported, where a stale row re-appended at every reboot turned one day into 800 kWh.
"""

import os
from pathlib import Path
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]


@pytest.fixture(scope="session")
def native(tmp_path_factory):
    binary = tmp_path_factory.mktemp("daily_log") / "native"
    subprocess.run([
        os.environ.get("CXX", "g++"), "-std=c++11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fsanitize-undefined-trap-on-error", "-g",
        "-I", str(ROOT / "include"), str(ROOT / "tests/daily_log_native.cpp"), "-o", str(binary),
    ], check=True)
    return binary


def test_daily_log_invariants(native):
    """The assertions live in C++ so they run against the very code the firmware compiles."""
    result = subprocess.run([str(native)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "all invariants hold" in result.stdout
