"""P0 station-format provisioning journal. No implicit enrollment, recovery or witness reset."""

import contextlib
import fcntl
import importlib.util
import os
import re
from pathlib import Path
import stat
import sqlite3
import subprocess
import tempfile
import time
import uuid

from station_policy import (
    ID,
    SHA,
    MANIFEST,
    TRUST,
    WITNESS,
    approved,
    decode,
    digest,
    FIELD,
    BIN,
    station_claim,
    LEGACY_DENIED,
    ROLES,
    family,
    load,
    need,
    regular,
    require_safety_profile,
    serial,
    sha,
    tree,
)

# Only local, typed project data. No whole app/graph, filenames from clients,
# topology edits, device addresses, control actions, shell strings or nested JSON.
FIELDS = {
    "point-label": ("displayName", str),
    "redundancy-group": ("preferredApprovedMember", str),
    "local-plan": ("approvedPlanId", str),
    "control-group-limit": ("operatingLimitKw", int),
    "display": ("title", str),
    "history": ("retentionDays", int),
    "egress": ("batchSize", int),
}


def boot():
    return Path("/proc/sys/kernel/random/boot_id").read_text().strip()


def sync_directory(directory):
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic(path, data, stage=None):
    if stage is None:
        fd, tmp = tempfile.mkstemp(dir=str(path.parent), prefix=".station-")
    else:
        need(stage.parent.stat().st_dev == path.parent.stat().st_dev, "transaction staging filesystem mismatch")
        tmp = str(stage)
        fd = os.open(tmp, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW, 0o600)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, str(path))
        sync_directory(path.parent)
        if stage is not None:
            sync_directory(stage.parent)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def discard_stage(stage, *images):
    # Only an exact, independently reserved name and a possible interrupted write.
    # Never scan siblings, follow links, or remove a foreign file on digest failure.
    if not os.path.lexists(stage):
        return
    st = stage.lstat()
    need(stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and st.st_uid == os.geteuid()
         and not st.st_mode & 0o077 and st.st_size <= max(map(len, images)), "unknown staging file")
    fragment = stage.read_bytes()
    need(any(image.startswith(fragment) for image in images), "unknown staging content")
    stage.unlink()
    sync_directory(stage.parent)


def runtime_guard():
    spec = importlib.util.spec_from_file_location(
        "station_runtime", str(Path(__file__).with_name("runtime-upgrade-guard.py"))
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def production_lock():
    spec = importlib.util.spec_from_file_location(
        "station_offline", str(Path(__file__).with_name("offline-runtime-upgrade.py"))
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.production_lock()


@contextlib.contextmanager
def activation_fence(home, exclusive=False):
    # Stable installation directory, not a replaceable runtime file. Compatible SH
    # holders allow systemd's child to enter its guard while its launcher is waiting.
    fd = os.open(home, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        fcntl.flock(fd, (fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH) | fcntl.LOCK_NB)
        yield
    finally:
        os.close(fd)


UPS_LOCK = "data/station-ups-shutdown.lock"
UPS_RUN = Path("/run/gateway-station")
UPS_PERMIT = "station-ups-shutdown.lock.permit"
UPS_RUNTIME = "station-ups-shutdown.runtime.lock"


def ups_blocked(home, run=UPS_RUN):
    with ups_order(home, run) as blocked:
        return blocked


def _runtime_blocked(directory, stack):
    try:
        st = os.stat(UPS_RUNTIME, dir_fd=directory, follow_symlinks=False)
        if not stat.S_ISREG(st.st_mode):
            return True
        fd = os.open(UPS_RUNTIME, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=directory)
    except FileNotFoundError:
        return False
    stack.callback(os.close, fd)
    st = os.fstat(fd)
    if not (stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and st.st_uid == os.geteuid()
            and not st.st_mode & 0o022 and st.st_size == 43):
        return True
    # Only a well-formed record explicitly belonging to a different kernel boot may expire.
    record = os.read(fd, 44)
    current = boot()
    recorded_boot = uuid.UUID(record[6:-1].decode("ascii"))
    current_boot = uuid.UUID(current)
    if not recorded_boot.int or not current_boot.int or str(current_boot) != current:
        return True
    return record != f"UPSR1 {recorded_boot}\n".encode("ascii") or recorded_boot == current_boot


@contextlib.contextmanager
def ups_order(home, run=UPS_RUN, require_ready=False):
    """Leaf order shared with C++; neither the lock nor the boot fence lives on the data disk."""
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    with contextlib.ExitStack() as stack:
        def opened(name, flags, parent=None, mode=0o600):
            fd = os.open(name, flags, mode, dir_fd=parent)
            stack.callback(os.close, fd)
            return fd

        def trusted_owner(fd):
            st = os.fstat(fd)
            need(st.st_uid == os.geteuid() and not st.st_mode & 0o022, "unsafe UPS directory or lock")
            return st

        try:
            parent = opened(run.parent, flags)
            trusted_owner(parent)
            try:
                os.mkdir(run.name, 0o755, dir_fd=parent)  # stable through service restarts; never removed by units
            except FileExistsError:
                pass
            live = opened(run.name, flags, parent)
            trusted_owner(live)
            fd = opened("station-ups-latch.lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, live)
            st = trusted_owner(fd)
            need(stat.S_ISREG(st.st_mode) and st.st_nlink == 1, "unsafe UPS ordering lock")
            fcntl.flock(fd, fcntl.LOCK_SH)
            blocked = _runtime_blocked(live, stack)
            if not blocked:
                data = opened("data", flags, opened(home, flags))
                trusted_owner(data)
                for name in ("station-ups-shutdown.lock", "station-ups-shutdown.lock.pending"):
                    try:
                        os.stat(name, dir_fd=data, follow_symlinks=False)
                        blocked = True
                        break
                    except FileNotFoundError:
                        pass
            if not blocked:
                copies = []
                for directory in (data, live):
                    proof = opened(UPS_PERMIT, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, directory)
                    st = trusted_owner(proof)
                    need(stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and 0 < st.st_size <= 128, "invalid UPS permit")
                    copies.append(os.read(proof, 129))
                match = re.fullmatch(rb"ALLOW1 ([0-9a-f-]{36}) ([0-9]+) ([0-9]+) ([01])\n", copies[0])
                need(match and copies[0] == copies[1], "missing or divergent UPS permit")
                current = boot()
                need(uuid.UUID(current).int and str(uuid.UUID(current)) == current == match[1].decode(), "invalid UPS boot")
                issued, until = int(match[2]), int(match[3])
                need(issued <= time.monotonic_ns() // 1_000_000 < until <= issued + 2000, "expired UPS permit")
                need(not require_ready or match[4] == b"1", "safety monitoring not ready")
                # Only a live publisher holds EX on the exact /run inode. Death and revocation need no writes.
                try:
                    fcntl.flock(proof, fcntl.LOCK_SH | fcntl.LOCK_NB)
                    blocked = True
                except BlockingIOError:
                    pass
        except (OSError, ValueError):
            blocked = True  # cannot prove a safe ordering point or a readable absence
        yield blocked


def system_health(units, generation, wait=False):
    return _system_health(units, generation, wait, Path("/opt/modbus-gateway"), Path("/var/lib/modbus-gateway/watchdog/status.json"))


def _system_health(units, generation, wait, home, status, run=UPS_RUN):
    if units:
        try:
            require_safety_profile(home, units)
        except (OSError, ValueError):
            return False, "station safety profile missing or unbound; diagnostics only"
    with ups_order(home, run, require_ready=True) as blocked:
        if blocked:
            return False, "ups-shutdown-interlock"
    for unit in sorted(units):
        if subprocess.run(["/bin/systemctl", "is-active", "--quiet", unit], timeout=3).returncode:
            return False, "inactive approved unit: " + unit
    # After publishing the candidate bytes allow the independent periodic watchdog a
    # sample. It never needs the production mutation lock to observe an approved tree.
    end = time.monotonic() + (20 if wait else 0)
    while True:
        with ups_order(home, run, require_ready=True) as blocked:
            if blocked:
                return False, "ups-shutdown-interlock"
            protected(status)
            signal = load(status)
            if (signal.get("bootId") == boot() and type(signal.get("approvedGeneration")) is int
                    and signal["approvedGeneration"] == generation):
                if (signal.get("status") != "healthy" or signal.get("consecutiveFailures") != 0
                        or not 0 <= time.time() - signal["checkedAtEpoch"] <= 30):
                    return False, "watchdog health signal stale or unhealthy"
                return True, "approved units active and watchdog healthy for current boot/generation"
        if time.monotonic() >= end:
            return False, "watchdog boot or approved generation mismatch"
        time.sleep(0.25)


def audit_text(text):
    """Keep concise human context; never retain credentials, ticket blobs or control characters."""
    text = " ".join(str(text).split())
    # Redact the remainder of a credential-bearing clause rather than guessing
    # where nested forms such as "Authorization: Bearer ..." end.
    text = re.sub(
        r"(?i)\b(?:bearer\s+|(?:password|token|secret|authorization|signature|ticket)\s*[:=]).*",
        "[redacted]",
        text,
    )
    text = re.sub(r"[A-Za-z0-9_+/=-]{24,}(?:\.[A-Za-z0-9_+/=-]+)*", "[redacted]", text)
    return text[:256]


def cause(error):
    return audit_text(str(error)) if isinstance(error, ValueError) else type(error).__name__


def audit_schema(db):
    # Additive, inside the caller's transaction: keep older witnesses and all consumed high-water marks.
    db.execute(
        "CREATE TABLE IF NOT EXISTS tx_approval(tx_id TEXT PRIMARY KEY, reason TEXT NOT NULL, "
        "approvedGeneration INTEGER NOT NULL, targetSha256 TEXT NOT NULL, ticketId TEXT NOT NULL)"
    )
    db.execute(
        "CREATE TABLE IF NOT EXISTS tx_event(seq INTEGER PRIMARY KEY, tx_id TEXT, "
        "phase TEXT NOT NULL, reason TEXT NOT NULL, at_s INTEGER NOT NULL)"
    )


def event(db, tx_id, phase, reason):
    audit_schema(db)
    db.execute(
        "INSERT INTO tx_event(tx_id,phase,reason,at_s) VALUES(?,?,?,?)",
        (tx_id, phase, audit_text(reason), int(time.time())),
    )


def effective(home, units):
    runtime_guard().check_runtime_abi(home)
    allowed = {family(u) for u in units}
    families = LEGACY_DENIED | FIELD | set.union(*(a | b for a, b in ROLES.values()))
    running = subprocess.check_output(
        [
            "/bin/systemctl",
            "list-units",
            "--type=service",
            "--state=active,activating,reloading,deactivating",
            "--plain",
            "--no-legend",
            "--no-pager",
        ],
        timeout=5,
    ).decode()
    for line in running.splitlines():
        name = line.split()[0]
        fam = name.partition("@")[0] + "@" if "@" in name else name[:-8]
        need(fam not in families or name in units, "unapproved running unit: " + name)
    inventory = subprocess.check_output(
        ["/bin/systemctl", "list-unit-files", "--type=service", "--no-legend", "--no-pager"], timeout=5
    ).decode()
    for line in inventory.splitlines():
        parts = line.split()
        if len(parts) < 2 or not parts[0].endswith(".service"):
            continue
        u = parts[0]
        base = u[:-8]
        fam = base.partition("@")[0] + "@" if "@" in base else base
        if fam in families and u not in units:
            need(parts[1] == "masked", "unapproved installed unit/template: " + u)
    for f in families:
        if f not in allowed or f.endswith("@"):
            unit = f + ".service"
            state = (
                subprocess.run(
                    ["/bin/systemctl", "show", unit, "-p", "LoadState", "--value"],
                    stdout=subprocess.PIPE,
                    timeout=3,
                )
                .stdout.decode()
                .strip()
            )
            need(state in ("masked", "not-found"), "forbidden or unbounded template not masked: " + unit)
    for u in units:
        pairs = (
            subprocess.check_output(
                [
                    "/bin/systemctl",
                    "show",
                    u,
                    "-p",
                    "Id",
                    "-p",
                    "FragmentPath",
                    "-p",
                    "DropInPaths",
                    "-p",
                    "NeedDaemonReload",
                ],
                timeout=3,
            )
            .decode()
            .splitlines()
        )
        props = dict(v.split("=", 1) for v in pairs if "=" in v)
        need(
            props["Id"] == u
            and not props["DropInPaths"]
            and props["NeedDaemonReload"] == "no"
            and digest(Path(props["FragmentPath"])) == digest(home / "units" / u),
            "effective unit/alias drift: " + u,
        )


def protected(p):
    regular(p)
    for x in (p,) + tuple(p.parents):
        s = x.stat()
        need(s.st_uid == 0 and not (s.st_mode & 0o022), "unprotected trust/witness path")


def physical_isolation(node):
    # Written by the independent local lockout authority, not by HTTP or the node package.
    proof = Path("/run/gateway-station/maintenance-isolation.json")
    protected(proof)
    data = load(proof)
    need(
        data["boot"] == boot()
        and data["nodeId"] == node["node"]
        and data["manifestSha256"] == node["pin"]
        and data["physicalWritesIsolated"] is True
        and type(data["expiresAt"]) is int
        and data["expiresAt"] >= node["until_s"]
        and data["expiresAt"] > time.time()
        and ID.fullmatch(data["windowId"]),
        "isolated maintenance window not proven",
    )
    return data["windowId"]


class Journal:
    def __init__(
        self,
        home,
        witness=WITNESS,
        trust=TRUST,
        health=system_health,
        lock=production_lock,
        unit_check=effective,
        isolation=physical_isolation,
        ups_run=UPS_RUN,
    ):
        self.ups_run = ups_run
        self.home, self.witness, self.trust = home, witness, trust
        self.health, self.lock, self.unit_check, self.isolation = health, lock, unit_check, isolation
        self.root = home / "data/runtime-production/station-v1"
        self.rt = home / "config/runtime"

    def verify(self):
        need(station_claim(self.home, self.witness, self.trust), "station claim missing")
        if self.trust == TRUST:
            protected(self.trust)
        if self.witness == WITNESS:
            for directory in (self.witness.parent,) + tuple(self.witness.parent.parents):
                st = directory.lstat()
                need(
                    not directory.is_symlink()
                    and directory.is_dir()
                    and st.st_uid == 0
                    and not st.st_mode & 0o022,
                    "unprotected witness directory",
                )
            need(
                self.witness.parent.stat().st_dev != self.home.stat().st_dev,
                "witness must be on independently retained storage",
            )
            if self.witness.exists():
                protected(self.witness)
        for f in (
            "data/runtime-upgrade-stop",
            "data/runtime-upgrade-active.json",
            "data/runtime-production/current.json",
            "data/runtime-production/pending.json",
        ):
            need(
                not os.path.lexists(str(self.home / f)),
                "legacy stop/production authority exists; offline migration required",
            )
        m, actual = approved(self.home, load(self.trust))
        self.unit_check(self.home, m["policy"]["approvedUnits"])
        return m, actual

    @contextlib.contextmanager
    def db(self):
        regular(self.witness)
        db = sqlite3.connect(self.witness.as_uri() + "?mode=rw", uri=True, timeout=3, isolation_level=None)
        try:
            db.row_factory = sqlite3.Row
            db.execute("PRAGMA synchronous=FULL")
            yield db
        finally:
            db.close()

    def initialize_witness(self, pin, base):
        # Publish only a fully committed intent. An arbitrary empty DB is never a cold-start signal.
        fd, tmp = tempfile.mkstemp(dir=self.witness.parent, prefix=".enroll-")
        os.close(fd)
        try:
            with contextlib.closing(sqlite3.connect(tmp)) as db:
                db.executescript("""PRAGMA synchronous=FULL;
                    BEGIN IMMEDIATE;
                    CREATE TABLE enrollment(pin TEXT,base TEXT,state TEXT);
                    CREATE TABLE node(station TEXT,node TEXT,role TEXT,g INTEGER,pin TEXT,epoch INTEGER,state TEXT,until_s INTEGER,boot TEXT,base TEXT,window TEXT);
                    CREATE TABLE permits(id TEXT PRIMARY KEY,owner TEXT,ticket TEXT,obj TEXT,epoch INTEGER,g INTEGER,before_sha TEXT,after_sha TEXT,expires INTEGER);
                    CREATE TABLE tickets(id TEXT PRIMARY KEY); CREATE TABLE tx(id TEXT PRIMARY KEY,owner TEXT,obj TEXT,before_sha TEXT,after_sha TEXT,base TEXT,next_base TEXT,g INTEGER,rg INTEGER,status TEXT);""")
                db.execute("INSERT INTO enrollment VALUES(?,?,'initializing')", (pin, base))
                db.commit()
            os.link(tmp, self.witness)  # atomic no-replace
        finally:
            os.unlink(tmp)
        sync_directory(self.witness.parent)

    def enroll(self):
        # Explicit local offline authority, never called from a service, HTTP or an installer.
        with activation_fence(self.home, exclusive=True), self.lock():
            m, actual = self.verify()
            p = m["policy"]
            need(actual == m["runtimeSha256"], "offline baseline mismatch")
            fresh = not os.path.lexists(str(self.witness))
            marker = self.root / "baseline.json"
            if fresh:
                data = self.home / "data"
                need(
                    not os.path.lexists(str(data))
                    or data.is_dir()
                    and not data.is_symlink()
                    and not any(data.iterdir()),
                    "existing runtime data: offline migration required",
                )
                if self.witness == WITNESS:
                    runtime_guard().cold_resources()
                need(not os.path.lexists(str(self.root)), "missing independent witness; cannot reinitialize")
            pin, base = digest(self.home / MANIFEST), sha(serial(actual))
            if fresh:
                self.initialize_witness(pin, base)
            with self.db() as db:
                db.execute("BEGIN IMMEDIATE")
                prev = db.execute("SELECT * FROM node").fetchone()
                # The durable intent (pin, base) reserves exactly this scratch path.
                completing = prev is not None and prev["state"] == "initializing"
                cold = not prev or completing
                scratch = self.root / (".enroll-" + pin + "-" + base) if cold else None
                if cold:
                    need(db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='enrollment'").fetchone(),
                         "missing initialization intent")
                    intent = db.execute("SELECT * FROM enrollment").fetchall()
                    state = "enrolled" if completing else "initializing"
                    need(len(intent) == 1 and tuple(intent[0]) == (pin, base, state) and not self.pending(db),
                         "initialization approval or object changed")
                    if not fresh:
                        if self.witness == WITNESS:
                            runtime_guard().cold_resources()
                        data = self.home / "data"
                        allowed = {self.root.parent, self.root, marker, scratch}
                        need(not data.is_symlink() and (not data.exists() or data.is_dir() and all(
                            not f.is_symlink() and f in allowed for f in data.rglob("*"))),
                            "unexpected runtime data during initialization")
                        if marker.exists():
                            need(digest(marker) == base, "initialization baseline mismatch")
                        if completing:
                            need(marker.exists() and not os.path.lexists(scratch) and prev["pin"] == pin
                                 and prev["base"] == base and prev["g"] == p["manifestGeneration"]
                                 and db.execute("SELECT count(*) FROM node").fetchone()[0] == 1,
                                 "incomplete enrollment receipt")
                            db.execute("UPDATE node SET state='starting'")
                            db.commit()
                            return
                        discard_stage(scratch, serial(actual))
                    db.execute("UPDATE enrollment SET state='enrolled'")
                else:
                    need(
                        prev
                        and tuple(prev[k] for k in ("station", "node", "role"))
                        == (p["stationId"], p["nodeId"], m["nodeProfile"])
                        and p["manifestGeneration"] > prev["g"]
                        and not self.pending(db),
                        "generation replay / identity change / unresolved transaction",
                    )
                self.root.mkdir(parents=True, exist_ok=True)
                atomic(marker, serial(actual), scratch)
                sync_directory(self.root.parent)
                sync_directory(self.home / "data")
                sync_directory(self.home)
                db.execute("DELETE FROM node")
                db.execute(
                    "INSERT INTO node VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    (
                        p["stationId"],
                        p["nodeId"],
                        m["nodeProfile"],
                        p["manifestGeneration"],
                        pin,
                        1,
                        "initializing" if cold else "starting",
                        0,
                        boot(),
                        base,
                        "",
                    ),
                )
                db.commit()
                # A crash after committing node but before acknowledging enrollment must be
                # resumable without reissuing the generation or permitting normal admission.
                if cold:
                    db.execute("UPDATE node SET state='starting' WHERE state='initializing'")

    def pending(self, db):
        return db.execute("SELECT * FROM tx WHERE status='prepared'").fetchone()

    def current(self, db, m, actual, check_tree=True):
        n = db.execute("SELECT * FROM node").fetchone()
        p = m["policy"]
        need(
            n and n["state"] != "initializing"
            and (n["station"], n["node"], n["role"], n["pin"])
            == (p["stationId"], p["nodeId"], m["nodeProfile"], digest(self.home / MANIFEST))
            and n["g"] >= p["manifestGeneration"],
            "manifest no longer active or witness unavailable",
        )
        if check_tree:
            need(not self.pending(db), "interrupted station transaction; recovery required")
            need(
                n["base"] == sha(serial(actual)) == digest(self.root / "baseline.json"),
                "runtime tree differs from provision journal",
            )
        return n

    def watchdog_set(self):
        # Observation only. During prepared, sample only the exact published candidate;
        # a sample cannot be relabelled with a generation read AFTER checking units.
        with self.db() as db:
            db.execute("BEGIN")
            m, actual = self.verify()
            n = self.current(db, m, actual, False)
            pending = self.pending(db)
            expected = pending["next_base"] if pending else n["base"]
            need(sha(serial(actual)) == expected, "watchdog runtime generation not yet published")
            return boot(), n["g"], m["policy"]["approvedUnits"]

    @staticmethod
    def start_stamp(n):
        return boot() + ":" + str(n["g"])

    def admit(self, unit=None, *, stamp=False, arm=False):
        with self.lock(), self.db() as db:
            m, actual = self.verify()
            n = self.current(db, m, actual)
            units = m["policy"]["approvedUnits"]
            need(unit is None or unit in units, "unapproved unit " + str(unit))
            tag = self.start_stamp(n)
            if arm and family(unit).endswith("@"):
                db.execute("CREATE TABLE IF NOT EXISTS start_handoff(unit TEXT PRIMARY KEY, tag TEXT, until_mono REAL)")
                db.execute("INSERT OR REPLACE INTO start_handoff VALUES(?,?,?)", (unit, tag, time.monotonic() + 90))
            return tag if stamp else units

    def diagnose(self, unit, tag):
        # Explicit, offline bootstrap only. Never a watchdog recovery path; no field/control unit here.
        need(family(unit) == "system-monitor@", "diagnostic monitor only")
        with activation_fence(self.home):
            need(tag == self.admit(unit, stamp=True), "diagnostic generation changed")
            subprocess.run(["/bin/systemctl", "start", unit, "--no-block"], timeout=3, check=True)

    def dispatch(self, unit, action, tag):
        need(action == "start", "online restart refused; use controlled stop-write and offline lifecycle")
        with activation_fence(self.home):
            need(not ups_blocked(self.home, self.ups_run), "ups-shutdown-interlock")
            need(tag == self.admit(unit, stamp=True), "startup handoff boot/generation changed")
            # Order just the manager submission, not job completion/child preflight.
            with ups_order(self.home, self.ups_run) as blocked:
                need(not blocked, "ups-shutdown-interlock")
                subprocess.run(["/bin/systemctl", action, unit, "--no-block"], timeout=3, check=True)

    def watchdog_reboot(self):
        with activation_fence(self.home):
            self.admit("gateway-health-watchdog.service")
            with ups_order(self.home, self.ups_run) as blocked:
                need(not blocked, "ups-shutdown-interlock")
                subprocess.run(["/bin/systemctl", "reboot", "--no-block"], check=True, timeout=3)

    def admit_process(self, process, app, device, app_sha, role, node, generation, exe, argv):
        # Even a job already queued before a low-power transition cannot revive a field/control worker.
        # The read-only monitor must be able to observe (not clear) an unfinished shutdown on cold boot.
        need(process == "SystemMonitor" or not ups_blocked(self.home, self.ups_run), "ups-shutdown-interlock")
        with self.lock(), self.db() as db:
            m, actual = self.verify()
            n = self.current(db, m, actual)
            p = m["policy"]
            need(
                (role, node, generation) == (m["nodeProfile"], p["nodeId"], str(p["manifestGeneration"])),
                "stale process profile",
            )
            for unit in p["approvedUnits"]:
                fam = family(unit)
                if (not fam.endswith("@") and fam not in ("iec104-server", "mms-server")) or BIN.get(fam) != process:
                    continue
                instance = fam if fam in ("iec104-server", "mms-server") else unit.split("@")[1][:-8]
                rel_app = "apps/" + instance + ".json"
                if app != str(self.rt / rel_app):
                    continue
                expected_device = str(self.rt / "devices" / (instance + ".json")) if fam in FIELD else ""
                args = (["--config", expected_device] if expected_device else []) + ["--app-config", app]
                binary = self.home / m["unitArtifacts"][unit][0]
                need(
                    device == expected_device and argv == list(map(os.fsencode, args)),
                    "unapproved process arguments/device",
                )
                need(
                    actual[rel_app] == app_sha and exe.samefile(binary) and exe.resolve() == binary,
                    "running executable or app bytes differ from signed unit",
                )
                if db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='start_handoff'").fetchone():
                    intent = db.execute("SELECT tag,until_mono FROM start_handoff WHERE unit=?", (unit,)).fetchone()
                    if intent:
                        need(intent[0] == self.start_stamp(n) and intent[1] >= time.monotonic(),
                             "stale systemd startup handoff")
                        db.execute("DELETE FROM start_handoff WHERE unit=?", (unit,))
                if process != "SystemMonitor":
                    # Recheck already queued field starts after identity and generation validation.
                    with ups_order(self.home, self.ups_run) as blocked:
                        need(not blocked, "ups-shutdown-interlock")
                        return self.start_stamp(n)
                self._inhibit(db, "starting")
                return self.start_stamp(n)
            need(False, "process/app not in approved role units: " + process)

    def check_health(self, units, generation, wait=False):
        require_safety_profile(self.home, units)
        with ups_order(self.home, self.ups_run, require_ready=True) as blocked:
            need(not blocked, "UPS, LAN or local safety executor not ready; diagnostics only")
        result = self.health(units, generation, wait)
        ok, reason = result if isinstance(result, tuple) else (result, "approved units health check")
        need(ok is True, "health check failed: " + reason)
        with ups_order(self.home, self.ups_run, require_ready=True) as blocked:
            need(not blocked, "safety readiness lost during health check")
        return reason

    def lifecycle(self, state, until):
        need(
            state in ("ready", "starting", "recovering", "degraded")
            and type(until) is int
            and (until == 0 or time.time() < until <= time.time() + 3600 and state == "ready"),
            "invalid maintenance window",
        )
        with self.lock(), self.db() as db:
            m, actual = self.verify()
            db.execute("BEGIN IMMEDIATE")
            n = self.current(db, m, actual)
            if state == "ready":
                try:
                    self.check_health(m["policy"]["approvedUnits"], n["g"])
                except Exception:
                    db.rollback()
                    self._inhibit(db, "degraded")
                    raise
            window = ""
            if until:
                n = dict(db.execute("SELECT * FROM node").fetchone())
                n["until_s"] = until
                window = self.isolation(n)
            db.execute(
                "UPDATE node SET epoch=epoch+1,state=?,until_s=?,boot=?,window=?",
                (state, until, boot(), window),
            )
            db.execute("DELETE FROM permits")
            db.commit()

    def inhibit(self, state="degraded"):
        with self.lock(), self.db() as db:
            self._inhibit(db, state)

    def _inhibit(self, db, state):
        db.execute("BEGIN IMMEDIATE")
        db.execute("UPDATE node SET epoch=epoch+1,until_s=0,state=?", (state,))
        db.execute("DELETE FROM permits")
        db.commit()

    def ready(self, n):
        need(
            n["state"] == "ready" and n["until_s"] > time.time() and n["boot"] == boot(),
            "not ready in an isolated maintenance window",
        )
        need(self.isolation(n) == n["window"], "maintenance window changed since approval")

    def route(self, role, node, generation, route):
        if self.trust == TRUST:
            protected(self.trust)
        anchor = load(self.trust)
        raw = regular(self.home / MANIFEST).read_bytes()
        m = decode(raw)
        p = m["policy"]
        need(
            anchor == {"stationId": p["stationId"], "nodeId": node, "nodeProfile": role, "sha256": sha(raw)}
            and (role, node, generation) == (m["nodeProfile"], p["nodeId"], str(p["manifestGeneration"]))
            and m["expiresAt"] > time.time()
            and route in p["allowedV2Routes"],
            "route authorization expired or superseded",
        )
        if self.witness == WITNESS:
            protected(self.witness)
        with self.db() as db:
            n = self.current(db, m, None, False)
            if route == "POST /api/v2/config/apply":
                need(not self.pending(db), "unresolved station transaction")
                self.ready(n)
        return True

    def transition(self, m, obj):
        need(ID.fullmatch(obj) and obj in m["transitions"], "object not in signed transition set")
        t = m["transitions"][obj]
        scope = t["scope"]
        p = m["policy"]
        need(scope in p["allowedConfigScopes"] and ID.fullmatch(t["objectId"]), "scope/object forbidden")
        key, typ = FIELDS[scope]
        after = t["after"]
        before = t["before"]
        # Each field/value pair is approved before signing. Numeric limits may only tighten.
        for v in (before, after):
            need(
                set(v) == {"objectId", key} and v["objectId"] == t["objectId"] and type(v[key]) is typ,
                "protected or unknown field",
            )
            if typ is int:
                need(0 < v[key] <= 1000000, "invalid numeric scope value")
            else:
                need(ID.fullmatch(v[key]), "invalid field identifier")
        need(
            scope != "control-group-limit" or after[key] <= before[key], "weakening a hard limit is forbidden"
        )
        need(
            before != after
            and type(t["generation"]) is int
            and type(t["rollbackGeneration"]) is int
            and p["manifestGeneration"] < t["generation"] < t["rollbackGeneration"] < 2**53,
            "invalid forward/rollback generations",
        )
        path = "station/" + scope + "/" + t["objectId"] + ".json"
        need(path in m["runtimeSha256"], "unsigned target")
        return t, path, serial(before), serial(after)

    def apply(self, phase, obj, owner, ticket, permit="", reason="", binding=None):
        need(ID.fullmatch(ticket) and SHA.fullmatch(owner), "invalid ticket/session binding")
        fence = activation_fence(self.home, exclusive=True) if phase == "commit" else contextlib.nullcontext()
        with fence, self.lock(), self.db() as db:
            m, actual = self.verify()
            db.execute("BEGIN IMMEDIATE")
            n = self.current(db, m, actual)
            self.ready(n)
            need("POST /api/v2/config/apply" in m["policy"]["allowedV2Routes"], "apply not in signed routes")
            try:
                self.check_health(m["policy"]["approvedUnits"], n["g"])
            except Exception as error:
                db.rollback()
                self._inhibit(db, "degraded")
                event(db, None, "preflight-health-failed", cause(error))
                raise
            t, path, old, new = self.transition(m, obj)
            a, b = sha(old), sha(new)
            if binding:
                need(
                    binding
                    == (
                        m["nodeProfile"],
                        m["policy"]["nodeId"],
                        str(m["policy"]["manifestGeneration"]),
                        t["scope"],
                        t["objectId"],
                    ),
                    "object/manifest mismatch",
                )
            need(actual[path] == a and t["generation"] > n["g"], "stale digest or approval generation")
            need(
                not db.execute("SELECT 1 FROM tickets WHERE id=?", (ticket,)).fetchone(),
                "ticket already consumed",
            )
            token = uuid.uuid4().hex
            if phase == "preview":
                db.execute(
                    "DELETE FROM permits WHERE expires<=? OR (owner=? AND obj=?)",
                    (int(time.time()), owner, obj),
                )
                need(
                    db.execute("SELECT count(*) FROM permits").fetchone()[0] < 256,
                    "too many outstanding previews",
                )
                db.execute(
                    "INSERT INTO permits VALUES(?,?,?,?,?,?,?,?,?)",
                    (
                        token,
                        owner,
                        ticket,
                        obj,
                        n["epoch"],
                        n["g"],
                        a,
                        b,
                        min(n["until_s"], int(time.time() + 300)),
                    ),
                )
                db.commit()
                return {"dryRun": True, "permit": token, "decision": "signed transition preview approved"}
            need(phase == "commit" and reason.strip() and 0 < len(reason) <= 256, "commit requires reason")
            row = db.execute("SELECT * FROM permits WHERE id=?", (permit,)).fetchone()
            need(
                row
                and tuple(row[k] for k in ("owner", "ticket", "obj", "epoch", "g", "before_sha", "after_sha"))
                == (owner, ticket, obj, n["epoch"], n["g"], a, b)
                and row["expires"] > time.time(),
                "missing/expired or mismatched preview",
            )
            stage = self.stage(token)
            restore = stage.with_suffix(".restore")
            need(not os.path.lexists(stage) and not os.path.lexists(restore), "staging path already exists")
            # Created transactionally with prepared, including on pre-upgrade witnesses.
            db.execute("CREATE TABLE IF NOT EXISTS tx_stage(id TEXT PRIMARY KEY, candidate TEXT, restore TEXT)")
            db.execute("INSERT INTO tx_stage VALUES(?,?,?)", (token, stage.name, restore.name))
            nxt = dict(actual)
            nxt[path] = b
            db.execute("DELETE FROM permits")
            db.execute("INSERT INTO tickets VALUES(?)", (ticket,))
            db.execute("UPDATE node SET g=?", (t["generation"],))
            db.execute(
                "INSERT INTO tx VALUES(?,?,?,?,?,?,?,?,?,?)",
                (
                    token,
                    owner,
                    obj,
                    a,
                    b,
                    n["base"],
                    sha(serial(nxt)),
                    t["generation"],
                    t["rollbackGeneration"],
                    "prepared",
                ),
            )
            audit_schema(db)
            db.execute(
                "INSERT INTO tx_approval VALUES(?,?,?,?,?)",
                (token, audit_text(reason), t["generation"], b, ticket),
            )
            event(db, token, "prepared", "signed transition and resource ticket matched")
            db.commit()
            # The durable prepared record fences all readers/starts until both the file and tree pin agree.
            try:
                db.execute("BEGIN IMMEDIATE")
                live = db.execute("SELECT * FROM node").fetchone()
                self.ready(live)
                need(live["epoch"] == n["epoch"], "maintenance epoch changed")
                atomic(self.rt / path, new, stage)
                need(tree(self.rt) == nxt, "post-apply runtime tree digest mismatch")
                try:
                    decision = self.check_health(m["policy"]["approvedUnits"], live["g"], wait=True)
                except Exception as error:
                    raise ValueError("post-apply health failed: " + cause(error)) from error
                self.ready(live)
                atomic(self.root / "baseline.json", serial(nxt))
                db.execute("UPDATE node SET base=?", (sha(serial(nxt)),))
                db.execute("UPDATE tx SET status='healthy' WHERE id=?", (token,))
                event(db, token, "healthy", decision)
                db.commit()
            except Exception as error:
                db.rollback()
                reason = cause(error)
                event(db, token, "apply-failed", reason)
                self.rollback_or_latch(
                    db, m, db.execute("SELECT * FROM tx WHERE id=?", (token,)).fetchone(), reason
                )
                raise
            return {"transactionId": token, "state": "healthy", "decision": audit_text(decision)}

    def rollback_or_latch(self, db, m, tx, reason):
        try:
            self.rollback(db, m, tx, reason)
        except Exception as error:
            db.rollback()
            event(db, tx["id"], "recovery-blocked", cause(error))
            raise

    def stage(self, token):
        # The prepared primary key names exactly one sibling of runtime, never a glob in tree().
        need(re.fullmatch(r"[0-9a-f]{32}", token), "invalid staging identity")
        return self.rt.parent / (".station-tx-" + token)

    def rollback(self, db, m, x, reason="interrupted prepared transaction"):
        t, path, old, new = self.transition(m, x["obj"])
        actual = tree(self.rt)
        n = self.current(db, m, actual, False)
        need(
            (x["before_sha"], x["after_sha"], x["rg"], n["g"])
            == (sha(old), sha(new), t["rollbackGeneration"], x["g"])
            and x["rg"] > n["g"],
            "rollback authorization/generation mismatch",
        )
        need(actual[path] in (sha(old), sha(new)), "unknown target state; isolate")
        actual[path] = sha(old)
        need(sha(serial(actual)) == x["base"], "rollback for another runtime tree")
        stage = self.stage(x["id"])
        restore = stage.with_suffix(".restore")
        if db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='tx_stage'").fetchone():
            paths = db.execute("SELECT candidate,restore FROM tx_stage WHERE id=?", (x["id"],)).fetchone()
            need(paths and tuple(paths) == (stage.name, restore.name), "staging identity mismatch")
            discard_stage(stage, new)
            discard_stage(restore, old)
        else:  # legacy prepared rows did not reserve partial files or a second name
            if os.path.lexists(stage):
                need(digest(stage) in (x["before_sha"], x["after_sha"]), "unknown transaction staging file")
                discard_stage(stage, new, old)
            restore = stage
        atomic(self.rt / path, old, restore)
        atomic(self.root / "baseline.json", serial(actual))
        db.execute("BEGIN IMMEDIATE")
        db.execute(
            "UPDATE node SET base=?,g=?,state='degraded',until_s=0,epoch=epoch+1", (x["base"], x["rg"])
        )
        db.execute("UPDATE tx SET status='rolled-back' WHERE id=?", (x["id"],))
        event(db, x["id"], "rolled-back", reason)
        db.commit()

    def recover(self):
        with activation_fence(self.home, exclusive=True), self.lock(), self.db() as db:
            if self.witness == WITNESS:
                protected(self.witness)
            x = self.pending(db)
            need(x, "no interrupted station transaction")
            try:
                m, _ = self.verify()
            except Exception as error:
                event(db, x["id"], "recovery-blocked", cause(error))
                raise
            self.rollback_or_latch(db, m, x, "interrupted prepared transaction")

    def status(self, owner, tx):
        m, actual = self.verify()
        with self.db() as db:
            self.current(db, m, actual)
            x = db.execute("SELECT status FROM tx WHERE id=? AND owner=?", (tx, owner)).fetchone()
            need(x, "transaction not available to session")
            return {"transactionId": tx, "state": x[0]}
