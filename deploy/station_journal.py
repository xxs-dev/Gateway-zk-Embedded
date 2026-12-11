"""P0 station-format provisioning journal. No implicit enrollment, recovery or witness reset."""

import contextlib
import importlib.util
import os
from pathlib import Path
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
    LEGACY_DENIED,
    ROLES,
    family,
    load,
    need,
    regular,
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


def atomic(path, data):
    fd, tmp = tempfile.mkstemp(dir=str(path.parent), prefix=".station-")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, str(path))
        fd = os.open(str(path.parent), os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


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


def system_health(units):
    # No start/restart or field writes. This slice changes local project data only.
    return all(
        subprocess.run(["/bin/systemctl", "is-active", "--quiet", u], timeout=3).returncode == 0
        for u in units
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
    ):
        self.home, self.witness, self.trust = home, witness, trust
        self.health, self.lock, self.unit_check, self.isolation = health, lock, unit_check, isolation
        self.root = home / "data/runtime-production/station-v1"
        self.rt = home / "config/runtime"

    def verify(self):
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

    def enroll(self):
        # Explicit local offline authority, never called from a service, HTTP or an installer.
        with self.lock():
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
                fd = os.open(str(self.witness), os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
                os.close(fd)
            with self.db() as db:
                if fresh:
                    db.executescript("""CREATE TABLE node(station TEXT,node TEXT,role TEXT,g INTEGER,pin TEXT,epoch INTEGER,state TEXT,until_s INTEGER,boot TEXT,base TEXT,window TEXT);
                    CREATE TABLE permits(id TEXT PRIMARY KEY,owner TEXT,ticket TEXT,obj TEXT,epoch INTEGER,g INTEGER,before_sha TEXT,after_sha TEXT,expires INTEGER);
                    CREATE TABLE tickets(id TEXT PRIMARY KEY); CREATE TABLE tx(id TEXT PRIMARY KEY,owner TEXT,obj TEXT,before_sha TEXT,after_sha TEXT,base TEXT,next_base TEXT,g INTEGER,rg INTEGER,status TEXT);""")
                db.execute("BEGIN IMMEDIATE")
                prev = db.execute("SELECT * FROM node").fetchone()
                if not fresh:
                    need(
                        prev
                        and tuple(prev[k] for k in ("station", "node", "role"))
                        == (p["stationId"], p["nodeId"], m["nodeProfile"])
                        and p["manifestGeneration"] > prev["g"]
                        and not self.pending(db),
                        "generation replay / identity change / unresolved transaction",
                    )
                self.root.mkdir(parents=True, exist_ok=True)
                base = sha(serial(actual))
                atomic(marker, serial(actual))
                db.execute("DELETE FROM node")
                db.execute(
                    "INSERT INTO node VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    (
                        p["stationId"],
                        p["nodeId"],
                        m["nodeProfile"],
                        p["manifestGeneration"],
                        digest(self.home / MANIFEST),
                        1,
                        "starting",
                        0,
                        boot(),
                        base,
                        "",
                    ),
                )
                db.commit()

    def pending(self, db):
        return db.execute("SELECT * FROM tx WHERE status='prepared'").fetchone()

    def current(self, db, m, actual, check_tree=True):
        n = db.execute("SELECT * FROM node").fetchone()
        p = m["policy"]
        need(
            n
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

    def admit(self, unit=None):
        m, actual = self.verify()
        with self.db() as db:
            self.current(db, m, actual)
        units = m["policy"]["approvedUnits"]
        need(unit is None or unit in units, "unapproved unit " + str(unit))
        return units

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
            self.current(db, m, actual)
            if state == "ready":
                need(self.health(m["policy"]["approvedUnits"]), "units not healthy")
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
        with self.db() as db:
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
        with self.lock(), self.db() as db:
            m, actual = self.verify()
            db.execute("BEGIN IMMEDIATE")
            n = self.current(db, m, actual)
            self.ready(n)
            need("POST /api/v2/config/apply" in m["policy"]["allowedV2Routes"], "apply not in signed routes")
            if not self.health(m["policy"]["approvedUnits"]):
                db.rollback()
                self.inhibit()
                need(False, "unhealthy node; preview permits revoked")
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
                return {"dryRun": True, "permit": token}
            need(phase == "commit" and 0 < len(reason) <= 256, "commit requires reason")
            row = db.execute("SELECT * FROM permits WHERE id=?", (permit,)).fetchone()
            need(
                row
                and tuple(row[k] for k in ("owner", "ticket", "obj", "epoch", "g", "before_sha", "after_sha"))
                == (owner, ticket, obj, n["epoch"], n["g"], a, b)
                and row["expires"] > time.time(),
                "missing/expired or mismatched preview",
            )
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
            db.commit()
            # The durable prepared record fences all readers/starts until both the file and tree pin agree.
            try:
                db.execute("BEGIN IMMEDIATE")
                live = db.execute("SELECT * FROM node").fetchone()
                self.ready(live)
                need(live["epoch"] == n["epoch"], "maintenance epoch changed")
                atomic(self.rt / path, new)
                need(
                    tree(self.rt) == nxt and self.health(m["policy"]["approvedUnits"]),
                    "post-apply health failed",
                )
                self.ready(live)
                atomic(self.root / "baseline.json", serial(nxt))
                db.execute("UPDATE node SET base=?", (sha(serial(nxt)),))
                db.execute("UPDATE tx SET status='healthy' WHERE id=?", (token,))
                db.commit()
            except Exception:
                db.rollback()
                self.rollback(db, m, db.execute("SELECT * FROM tx WHERE id=?", (token,)).fetchone())
                raise
            return {"transactionId": token, "state": "healthy"}

    def rollback(self, db, m, x):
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
        atomic(self.rt / path, old)
        atomic(self.root / "baseline.json", serial(actual))
        db.execute("BEGIN IMMEDIATE")
        db.execute(
            "UPDATE node SET base=?,g=?,state='degraded',until_s=0,epoch=epoch+1", (x["base"], x["rg"])
        )
        db.execute("UPDATE tx SET status='rolled-back' WHERE id=?", (x["id"],))
        db.commit()

    def recover(self):
        with self.lock(), self.db() as db:
            m, actual = self.verify()
            x = self.pending(db)
            need(x, "no interrupted station transaction")
            self.rollback(db, m, x)

    def status(self, owner, tx):
        m, actual = self.verify()
        with self.db() as db:
            self.current(db, m, actual)
            x = db.execute("SELECT status FROM tx WHERE id=? AND owner=?", (tx, owner)).fetchone()
            need(x, "transaction not available to session")
            return {"transactionId": tx, "state": x[0]}
