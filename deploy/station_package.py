#!/usr/bin/env python3
"""Offline station release builder and transactional installer (Python 3.8+)."""
import argparse
from contextlib import ExitStack, contextmanager
import hashlib
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
PREFIX = Path("/opt/gateway-2.0")
DATA = Path("/var/lib/gateway-2.0")
STATE = "/var/lib/gateway-2.0/"
CPU = "station-cpufreq-performance.service"
JOURNAL = "10-station-journald.conf"
UNITS = {
    "station-ccu-gate.service": "StationCcuGate",
    "station-ha-witness.service": "StationHaWitness",
    "station-coord@.service": "StationCoordDaemon",
    "station-history@.service": "StationHistoryDaemon",
    "station-telemetry@.service": "StationTelemetryDaemon",
    "station-mpst-bridge.service": "StationMpstBridge",
    "station-time-witness.service": "StationTimeWitness",
    "station-ups-guard.service": "StationUpsGuard",
}
SCRIPTS = ("install-station-2.0.sh", "station_package.py", "station-board-preflight.sh",
           "station_policy.py", "provision-station-role.py")
FILES = ({"bin/" + n for n in list(UNITS.values()) + ["AgcAvcController", "Iec104Server"]} |
         {"systemd/" + n for n in list(UNITS) + [CPU, JOURNAL]} |
         {"scripts/" + n for n in SCRIPTS} | {"VERSION", "ARCH"})
TOKEN = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._+-]{0,63}")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(file):
    h = hashlib.sha256()
    with file.open("rb") as stream:
        for block in iter(lambda: stream.read(262144), b""):
            h.update(block)
    return h.hexdigest()


def sums(directory):
    return "".join(digest(directory / name) + "  " + name + "\n" for name in sorted(FILES)).encode()


def unit(name):
    # Keep the opt-in source templates usable independently. Installed profiles
    # live outside the release swap, including the non-rollback epoch files.
    raw = (HERE / name).read_text(encoding="utf8")
    role = {"station-ccu-gate.service": "ccu", "station-ha-witness.service": "ccu",
            "station-coord@.service": "coord", "station-history@.service": "station-scada",
            "station-telemetry@.service": "station-scada"}.get(name)
    if role:
        raw = raw.replace("/opt/gateway-2.0/etc/", STATE + role + "/etc/")
    else:
        raw = raw.replace("/opt/gateway-2.0/etc/", "/etc/gateway-2.0/")
    return (raw.replace(STATE + "anchor", STATE + "ccu/anchor")
            .replace(STATE + "witness", STATE + "ccu/state")
            .replace(STATE + "telemetry-%i", STATE + "station-scada/state")).encode()


def file_mode(name):
    return 0o755 if name.startswith(("bin/", "scripts/")) else 0o644


def linked(st):
    # Windows symlinks and junctions can both redirect directory traversal.
    return stat.S_ISLNK(st.st_mode) or getattr(st, "st_reparse_tag", 0) in (0xA0000003, 0xA000000C)


def checked_path(path, file=False, trusted=False):
    require(".." not in path.parts and not str(path).startswith(("//", "\\\\")) and path.anchor != "//", "ambiguous path")
    path = path.absolute()
    parts = tuple(x.lower() for x in path.parts[1:])
    for parent in ("opt", "etc", "run", "var/lib", "var/log", "data"):
        reserved = tuple(parent.split("/")) + ("modbus-gateway",)
        require(parts[:len(reserved)] != reserved, "reserved path " + str(path))
    for part in reversed((path,) + tuple(path.parents)):
        try:
            st = part.lstat()
        except FileNotFoundError:
            continue
        require(not linked(st), "unsafe link " + str(part))
        if file and part == path:
            require(stat.S_ISREG(st.st_mode) and st.st_nlink == 1, "unsafe file " + str(part))
            continue
        require(stat.S_ISDIR(st.st_mode), "unsafe directory " + str(part))
        if trusted:
            trusted_directory(part, st)
    return path


def trusted_directory(part, st):
    if os.name == "posix":
        sticky = part in (Path("/tmp"), Path("/var/tmp")) and st.st_uid == 0 and st.st_mode & stat.S_ISVTX
        require(st.st_uid in (0, os.geteuid()) and (not st.st_mode & 0o022 or sticky),
                "untrusted directory " + str(part))


def safe(path):
    require(path.is_absolute() and path != path.parent, "unsafe prefix")
    checked_path(path, trusted=True)


def build(argv):
    parser = argparse.ArgumentParser()
    parser.add_argument("artifacts", type=Path)
    parser.add_argument("version")
    parser.add_argument("--arch", default="arm64")
    parser.add_argument("--out", type=Path, default=Path.cwd())
    a = parser.parse_args(argv)
    require(TOKEN.fullmatch(a.version) and TOKEN.fullmatch(a.arch), "invalid version or arch")
    a.artifacts = checked_path(a.artifacts)
    nested = checked_path(a.artifacts / "bin")
    base = nested if nested.is_dir() else a.artifacts
    a.out = checked_path(a.out)
    output = a.out / ("gateway-station-2.0-%s-%s.tar.gz" % (a.version, a.arch))
    checked_path(output, file=True)
    a.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=str(a.out)) as tmp:
        root = Path(tmp)
        for name in sorted(FILES):
            target = root / name
            target.parent.mkdir(exist_ok=True)
            if name in ("VERSION", "ARCH"):
                target.write_bytes(((a.version if name == "VERSION" else a.arch) + "\n").encode())
            elif name.startswith("bin/"):
                src = checked_path(base / target.name, file=True)
                require(src.is_file() and not src.is_symlink() and src.stat().st_size, "missing " + str(src))
                shutil.copyfile(src, target)
            elif target.name in UNITS:
                target.write_bytes(unit(target.name))
            else:
                src = HERE / name if name.startswith("systemd/") else HERE / target.name
                target.write_bytes(src.read_bytes().replace(b"\r\n", b"\n"))
        (root / "SHA256SUMS").write_bytes(sums(root))
        archive = root / "release.tar.gz"
        with tarfile.open(str(archive), "w:gz") as tar:
            for name in sorted(FILES | {"SHA256SUMS"}):
                entry = tar.gettarinfo(str(root / name), name)
                entry.mode = file_mode(name)
                entry.uid = entry.gid = 0
                entry.uname = entry.gname = "root"
                with (root / name).open("rb") as stream:
                    tar.addfile(entry, stream)
        archive.replace(output)
    print(output)


def release_mode(path, st, expected):
    if os.name == "posix":
        require(st.st_uid == os.geteuid() and stat.S_IMODE(st.st_mode) == expected,
                "unsafe release ownership or mode " + str(path))


def verify(root):
    safe(root)
    require(root.is_dir(), "missing release " + str(root))
    if os.name == "posix":
        require(not root.parent.stat().st_mode & 0o022, "writable release parent")
    release_mode(root, root.lstat(), 0o755)
    expected = FILES | {"SHA256SUMS", "bin", "scripts", "systemd"}
    found = set()
    pending = list(root.iterdir())
    while pending:
        child = pending.pop()
        name = child.relative_to(root).as_posix()
        st = child.lstat()
        require(name in expected and not linked(st), "unmanaged path " + name)
        if name in ("bin", "scripts", "systemd"):
            require(stat.S_ISDIR(st.st_mode), "expected directory " + name)
            release_mode(child, st, 0o755)
            pending.extend(child.iterdir())
        else:
            require(stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and st.st_size > 0, "unsafe " + name)
            release_mode(child, st, file_mode(name))
        found.add(name)
    require(found == expected and (root / "SHA256SUMS").read_bytes() == sums(root), "SHA256SUMS mismatch")
    version, arch = [(root / n).read_text(encoding="ascii").strip() for n in ("VERSION", "ARCH")]
    require(TOKEN.fullmatch(version) and TOKEN.fullmatch(arch), "invalid metadata")
    return version, arch


def unpack(archive, dest):
    archive = checked_path(archive, file=True)
    remaining = FILES | {"SHA256SUMS"}
    with tarfile.open(str(archive), "r:gz") as tar:
        for item in tar:
            require(item.name in remaining and item.type in (tarfile.REGTYPE, tarfile.AREGTYPE)
                    and not item.issparse() and 0 < item.size <= 512 * 1024 * 1024, "invalid archive member")
            remaining.remove(item.name)
            target = dest / item.name
            target.parent.mkdir(exist_ok=True)
            target.parent.chmod(0o755)
            with tar.extractfile(item) as src, target.open("xb") as out:
                shutil.copyfileobj(src, out)
            target.chmod(file_mode(item.name))
    require(not remaining, "incomplete package")
    return verify(dest)


def replace_file(target, raw, metadata=None):
    if raw is None:
        target.unlink()
        return
    with tempfile.NamedTemporaryFile(dir=str(target.parent), delete=False) as stream:
        temp = Path(stream.name)
        stream.write(raw)
    try:
        if metadata and os.name == "posix":
            os.chown(str(temp), metadata.st_uid, metadata.st_gid)
        temp.chmod(stat.S_IMODE(metadata.st_mode) if metadata else 0o644)
        temp.replace(target)
    finally:
        temp.unlink(missing_ok=True)


def systemd(root, undo, base=Path("/etc/systemd")):
    drop = base / "journald.conf.d"
    for folder in (base / "system", drop):
        safe(folder)
        folder.mkdir(exist_ok=True)
    undo.callback(subprocess.run, ["systemctl", "daemon-reload"], check=True)
    for name in list(UNITS) + [CPU, JOURNAL]:
        target = (drop if name == JOURNAL else base / "system") / name
        require(not target.is_symlink() and (not target.exists() or
                target.is_file() and target.stat().st_nlink == 1), "unsafe systemd file")
        metadata = target.stat() if target.exists() else None
        previous = target.read_bytes() if metadata else None
        raw = (root / "systemd" / name).read_bytes()
        if previous != raw:
            replace_file(target, raw)
            undo.callback(replace_file, target, previous, metadata)
    subprocess.run(["systemctl", "daemon-reload"], check=True)
    result = subprocess.run(["systemctl", "is-enabled", CPU], stdout=subprocess.PIPE, text=True)
    state = result.stdout.strip()
    if (result.returncode, state) == (0, "enabled"):
        return
    require((result.returncode, state) == (1, "disabled"),
            "cannot determine CPU unit enablement: %s (%s)" % (state, result.returncode))
    undo.callback(subprocess.run, ["systemctl", "disable", CPU], check=True)
    subprocess.run(["systemctl", "enable", CPU], check=True)


def preflight(root, arch):
    require(arch in ("arm64", "aarch64"), "expected arm64")
    for binary in (root / "bin").iterdir():
        with binary.open("rb") as stream:
            header = stream.read(20)
        require(header[:6] == b"\x7fELF\x02\x01" and header[18:20] == b"\xb7\x00",
                "expected AArch64 ELF " + binary.name)
    safe(DATA)
    DATA.mkdir(mode=0o700, parents=True, exist_ok=True)
    subprocess.run(["/bin/bash", str(root / "scripts/station-board-preflight.sh"),
                    "--data-dir", str(DATA)], check=True)
    for directory in ("ledger", "ups", "history-main", "telemetry-main", "ferry-main"):
        safe(DATA / directory)
        (DATA / directory).mkdir(mode=0o700, exist_ok=True)


def rename(src, dest):
    require(not dest.exists() and not dest.is_symlink(), "destination exists")
    src.rename(dest)


def move(src, dest, undo):
    rename(src, dest)
    undo.callback(rename, dest, src)


@contextmanager
def transaction(parent):
    # Never let a TemporaryDirectory finalizer erase a stranded release.
    tmp = Path(tempfile.mkdtemp(dir=str(parent), prefix=".station-"))
    undo = ExitStack()
    try:
        yield tmp, undo
    except BaseException:
        try:
            undo.close()
        except BaseException:
            print("recovery failed, rescue directory:", tmp, file=sys.stderr)
            raise
        shutil.rmtree(tmp)
        raise
    else:
        undo.pop_all()
        if any(child.name == "quarantine" for child in tmp.iterdir()):
            print("damaged release quarantined:", tmp / "quarantine", file=sys.stderr)
        else:
            shutil.rmtree(tmp)


def backup(root):
    return root.with_name(root.name + ".prev")


def independent(root):
    require(not str(root).startswith(("//", "\\\\")) and root.anchor != "//", "ambiguous path")
    production = PREFIX.absolute()
    for path in (root, backup(root)):
        for protected in (production, backup(production)):
            require(path != protected and path not in protected.parents and protected not in path.parents,
                    "rehearsal overlaps production " + str(protected))


def manage(argv):
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--install", type=Path)
    action.add_argument("--rollback", action="store_true")
    action.add_argument("--status", action="store_true")
    parser.add_argument("--prefix", type=Path)
    parser.add_argument("--no-systemd", action="store_true")
    a = parser.parse_args(argv)
    require(not a.no_systemd or a.prefix is not None, "--no-systemd requires explicit --prefix")
    root = a.prefix or PREFIX
    require(not str(root).startswith(("//", "\\\\")) and root.anchor != "//", "ambiguous path")
    require(root.is_absolute() and root != root.parent, "unsafe prefix")
    if a.no_systemd:
        independent(root)
    else:
        require(root == PREFIX, "custom prefix requires --no-systemd")
    prev = backup(root)
    if a.install:
        a.install = checked_path(a.install, file=True)
    if a.rollback:
        safe(root.parent)
        checked_path(root)  # Allow damaged permissions, never a redirected root.
    else:
        safe(root)
    safe(prev)
    if a.status:
        for release in (root, prev):
            print(release, " ".join(verify(release)) if release.exists() else "absent")
        return
    require(a.no_systemd or os.geteuid() == 0, "root required")
    root.parent.mkdir(parents=True, exist_ok=True)
    with ExitStack() as lock:
        if os.name == "posix":
            import fcntl
            fd = os.open(str(root.parent), os.O_RDONLY | os.O_DIRECTORY)
            lock.callback(os.close, fd)
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            require(not root.parent.stat().st_mode & 0o022, "writable release parent")
        damaged = False
        if a.rollback:
            verify(prev)
            if root.exists():
                try:
                    verify(root)
                except (ValueError, OSError):
                    damaged = True
        else:
            if root.exists():
                verify(root)
            if prev.exists():
                verify(prev)
        with transaction(root.parent) as (tmp, undo):
            candidate = tmp / "new"
            if a.install:
                candidate.mkdir(mode=0o755)
                version, arch = unpack(a.install, candidate)
            else:
                move(prev, candidate, undo)
                version, arch = verify(candidate)
            if not a.no_systemd:
                preflight(candidate, arch)
            identical = (a.install and root.exists() and
                         digest(candidate / "SHA256SUMS") == digest(root / "SHA256SUMS"))
            if not identical:
                if a.install and prev.exists():
                    require(root.exists(), "orphan backup requires inspection")
                    move(prev, tmp / "old", undo)
                if root.exists():
                    move(root, tmp / "quarantine" if damaged else prev, undo)
                move(candidate, root, undo)
            if not a.no_systemd:
                systemd(root, undo)
            verify(root)
    print("installed" if a.install else "rolled back", root, version, arch)


if __name__ == "__main__":
    try:
        os.umask(0o022)
        (build if sys.argv[1] == "build" else manage)(sys.argv[2:])
    except (ValueError, OSError, tarfile.TarError, subprocess.CalledProcessError, EOFError) as exc:
        sys.exit(str(exc))
