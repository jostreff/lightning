#!/usr/bin/env python3
"""The build-nowebrtc job must fit the gitlab.com runner disk.

Usage: test-release-checks-disk.py [path/to/release-checks.yml]
"""
import os
import re
import sys

import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
YML = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", ".gitlab", "release-checks.yml")

errors = []


def check(cond, msg):
    if cond:
        print(f"  ok: {msg}")
    else:
        sys.stdout.flush()
        print(f"  FAIL: {msg}", file=sys.stderr)
        errors.append(msg)


with open(YML) as f:
    doc = yaml.safe_load(f)

job = doc.get("build-nowebrtc") or {}
script = "\n".join(str(line) for line in job.get("script", []))

check("-DCMAKE_CXX_FLAGS_DEBUG=-g0" in script, "Debug C++ flags carry -g0 (the config flag would re-add -g)")
check("-DCMAKE_C_FLAGS_DEBUG=-g0" in script, "Debug C flags carry -g0 (the config flag would re-add -g)")
check("-Wl,--strip-all" in script and "--strip-debug" not in script,
      "executables link with --strip-all, not --strip-debug")
check("CARGO_PROFILE_DEV_DEBUG=0" in script, "the Rust dev profile builds without debuginfo")

m = re.search(r"CMAKE_JOB_POOLS=lk=(\d+)", script)
check(m is not None and int(m.group(1)) <= 4, "link parallelism is bounded at 4")

variables = job.get("variables") or {}
for name in ("CCACHE_MAXSIZE", "SCCACHE_CACHE_SIZE"):
    value = str(variables.get(name, ""))
    m = re.fullmatch(r"(\d+)G", value)
    check(m is not None and int(m.group(1)) <= 1, f"{name} is capped at 1G in this job")

flat = [str(line) for line in job.get("script", [])]
df_at = [i for i, line in enumerate(flat) if line.strip() == "df -h ."]
configure_at = next((i for i, line in enumerate(flat) if "cmake -S" in line), -1)
build_at = next((i for i, line in enumerate(flat) if "cmake --build" in line), -1)
check(len(df_at) >= 2 and df_at[0] < configure_at and df_at[-1] > build_at,
      "df is measured before configure and after the build")

check("--target" not in script, "the build still covers every target (no --target exclusion)")
check("check-no-qtdbus" in doc, "check-no-qtdbus is still defined")

if errors:
    print(f"release-checks disk tests FAILED ({len(errors)})", file=sys.stderr)
    sys.exit(1)
print("release-checks disk tests passed")
