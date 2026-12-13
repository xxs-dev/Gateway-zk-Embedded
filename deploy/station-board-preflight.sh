#!/bin/bash
# Read-only: no package manager, network probes, service operations or temporary files.
set -eu
export LC_ALL=C PATH=/usr/sbin:/sbin:/usr/bin:/bin
if [[ $# -eq 2 && $1 == --data-dir ]]; then
    data=$2
elif [[ $# -eq 0 ]]; then
    data=/data/gateway-2.0
else
    printf 'usage: %s [--data-dir /absolute/path]\n' "$0" >&2
    exit 2
fi
if ! command -v python3 >/dev/null; then
    printf '%s\n' '{"check":"python","status":"FAIL","detail":"python3 missing"}'
    exit 1
fi
exec python3 -I -B - "$data" <<'PY'
import json
import os
import platform
import resource
import shutil
import stat
import sys
from pathlib import Path

counts = {"PASS": 0, "WARN": 0, "FAIL": 0}


def report(name, status, detail):
    counts[status] += 1
    print(json.dumps({"check": name, "status": status, "detail": detail}, sort_keys=True))


def check(name, ok, detail, severity="FAIL"):
    report(name, "PASS" if ok else severity, detail)


def directory(path):
    try:
        if not path.is_absolute() or ".." in path.parts:
            raise ValueError("absolute directory required")
        for part in reversed([path] + list(path.parents)):
            info = part.lstat()
            mode = info.st_mode
            if not stat.S_ISDIR(mode) or info.st_uid not in (0, os.geteuid()):
                raise ValueError("untrusted owner, symlink or non-directory")
            if mode & stat.S_IWOTH and not mode & stat.S_ISVTX:
                raise ValueError("world-writable without sticky bit")
        check(str(path), os.access(str(path), os.R_OK | os.W_OK | os.X_OK), oct(stat.S_IMODE(mode)))
        return True
    except (ValueError, OSError) as exc:
        report(str(path), "FAIL", str(exc))
        return False


check("architecture", platform.machine() == "aarch64", platform.machine())
check("kernel", platform.system() == "Linux" and Path("/proc/sys/kernel/random/boot_id").is_file(), platform.release())
check("python", sys.version_info >= (3, 8), platform.python_version())
try:
    libc = os.confstr("CS_GNU_LIBC_VERSION").split()
    check("glibc", libc[0] == "glibc" and tuple(map(int, libc[1].split("."))) >= (2, 31), " ".join(libc))
except (AttributeError, ValueError, OSError, IndexError):
    report("glibc", "FAIL", "unavailable")
try:
    import sqlite3
    check("sqlite", sqlite3.sqlite_version_info >= (3, 31, 1), sqlite3.sqlite_version)
except ImportError:
    report("sqlite", "FAIL", "runtime missing")
try:
    import ssl
    check("openssl", ssl.OPENSSL_VERSION_INFO[:3] >= (1, 1, 1), ssl.OPENSSL_VERSION)
except ImportError:
    report("openssl", "FAIL", "runtime missing")

directory(Path("/var"))
data = Path(sys.argv[1])
if directory(data):
    try:
        free = shutil.disk_usage(str(data)).free
        check("data_free_bytes", free >= 512 * 1024 * 1024, free)
    except OSError as exc:
        report("data_free_bytes", "FAIL", str(exc))
else:
    report("data_free_bytes", "FAIL", "target unavailable")
try:
    policies = Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpufreq/scaling_governor")
    governors = sorted({p.read_text().strip() for p in policies})
    check("cpu_governor", governors == ["performance"], governors or "unavailable", "WARN")
except OSError:
    report("cpu_governor", "WARN", "unreadable")
for name, limit, minimum in (("rtprio", resource.RLIMIT_RTPRIO, 50),
                             ("memlock_bytes", resource.RLIMIT_MEMLOCK, 64 * 1024 * 1024)):
    soft, hard = resource.getrlimit(limit)
    check(name, soft == resource.RLIM_INFINITY or soft >= minimum, [soft, hard], "WARN")
# Only local evidence. An active chronyd socket alone does not attest clock quality.
synced = Path("/run/systemd/timesync/synchronized").exists()
chrony = Path("/run/chrony/chronyd.sock").is_socket()
check("ntp_chrony", synced, {"timesync_marker": synced, "chrony_socket": chrony}, "WARN")
print(json.dumps({"summary": counts}, sort_keys=True))
sys.exit(1 if counts["FAIL"] else 0)
PY
