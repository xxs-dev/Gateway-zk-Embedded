"""Station admission. Trust pins are provisioned out of band, never taken from the package."""

import hashlib
import ipaddress
import json
import os
import re
import stat
import time
from pathlib import Path

ID = re.compile(r"[A-Za-z0-9_-]{1,63}\Z")
SHA = re.compile(r"[0-9a-f]{64}\Z")
WITNESS = Path("/var/lib/gateway-station/witness.sqlite")
TRUST = Path("/etc/gateway-station/approval.json")
MANIFEST = "config/station-manifest.json"
COMMON = {"gateway-services", "gateway-health-watchdog", "system-monitor@", "station-mirror"}
FIELD = {"modbus-rtu@", "dlt645-driver@", "iec-driver@", "can-driver@", "dio-driver@"}
# Families ending in @ always require one concrete, signed instance.
ROLES = {
    "ccu": (COMMON, FIELD | {"iec104-server", "mms-server", "soe-forwarder"}),
    "coord": (COMMON | {"agc-avc@"}, {"coord-ha"}),
    "station-scada": (
        COMMON | {"station-history", "station-event-projection"},
        {"station-readonly-display", "event-engine@", "station-oneway-sender", "station-ha", "ups-readonly"},
    ),
}
SCOPES = {
    "ccu": {"point-label", "redundancy-group"},
    "coord": {"local-plan", "control-group-limit"},
    "station-scada": {"display", "history", "egress"},
}
ROUTES = {"GET /api/v2/" + s for s in ("health", "identity", "config/transactions/{id}")} | {
    "POST /api/v2/" + s for s in ("auth/login", "auth/logout", "config/apply", "config/restore")
}


def need(ok, message):
    if not ok:
        raise ValueError("station: " + message)


def unique(pairs):
    d = dict(pairs)
    need(len(d) == len(pairs), "duplicate JSON key")
    return d


def decode(raw):
    return json.loads(
        raw.decode("utf-8"),
        object_pairs_hook=unique,
        parse_constant=lambda _: need(False, "non-finite value"),
    )


def load(p):
    return decode(regular(p).read_bytes())


def regular(p):
    need(
        not any(x.is_symlink() for x in (p,) + tuple(p.parents)) and p.is_file(),
        "unsafe/missing file: " + str(p),
    )
    return p


def digest(p):
    h = hashlib.sha256()
    with regular(p).open("rb") as stream:
        for block in iter(lambda: stream.read(262144), b""):
            h.update(block)
    return h.hexdigest()


def serial(v):
    return (json.dumps(v, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode()


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def rel(s):
    need(
        isinstance(s, str)
        and re.fullmatch(r"[A-Za-z0-9@_./-]+", s)
        and all(k not in ("", ".", "..") for k in s.split("/")),
        "unsafe relative path",
    )
    return s


def family(unit):
    match = re.fullmatch(r"([a-z0-9-]+)(?:@([A-Za-z0-9_-]{1,63}))?\.service", unit)
    need(match, "invalid unit/alias/template: " + unit)
    return match[1] + ("@" if match[2] else "")


def strings(v):
    need(type(v) is list and all(type(x) is str for x in v) and len(set(v)) == len(v), "invalid string list")
    return set(v)


BIN = {
    "gateway-services": "gateway-services.sh",
    "gateway-health-watchdog": "gateway-health-watchdog.sh",
    "system-monitor@": "SystemMonitor",
    "agc-avc@": "AgcAvcController",
    "modbus-rtu@": "ModbusRtu",
    "dlt645-driver@": "Dlt645Driver",
    "iec-driver@": "IecDriver",
    "can-driver@": "CanDriver",
    "dio-driver@": "DioDriver",
    "event-engine@": "EventEngine",
    "iec104-server": "Iec104Server",
    "mms-server": "MmsServer",
}
LEGACY_DENIED = {
    "mqtt-driver@",
    "mqtt-forwarder@",
    "mqtt-tls-tunnel@",
    "compute-engine@",
    "ems-cluster@",
    "camera-service@",
    "local-display@",
    "local-display-qt@",
    "qt-display-bridge",
    "ky-ems",
    "local-kiosk@",
    "gateway-network-failover",
    "gateway-cellular",
    "easytier",
    "event-store",
    "gateway-ota-recover",
}


def policy(role, p):
    need(role in ROLES, "unknown nodeProfile: " + str(role))
    need(
        set(p)
        == {
            "stationId",
            "nodeId",
            "manifestGeneration",
            "approvedUnits",
            "allowedV2Routes",
            "allowedConfigScopes",
            "allowV1Listener",
            "allowMqttPublisher",
            "lifecycleState",
            "approvalLedger",
        },
        "missing/unknown manifest fields",
    )
    need(ID.fullmatch(p["stationId"]) and ID.fullmatch(p["nodeId"]), "invalid station/node ID")
    need(type(p["manifestGeneration"]) is int and 0 < p["manifestGeneration"] < 2**53, "invalid generation")
    need(
        p["allowV1Listener"] is False
        and p["allowMqttPublisher"] is False
        and p["approvalLedger"] == str(WITNESS),
        "v1/MQTT/witness conflict",
    )
    need(p["lifecycleState"] in ("starting", "ready", "degraded", "recovering"), "invalid lifecycle")
    need(
        strings(p["allowedV2Routes"]) <= ROUTES and strings(p["allowedConfigScopes"]) <= SCOPES[role],
        "forbidden route or scope",
    )
    units = strings(p["approvedUnits"])
    families = {family(u) for u in units}
    need(not families & LEGACY_DENIED, "forbidden units: legacy service")
    req, opt = ROLES[role]
    need(not families - (req | opt), "forbidden units: " + ",".join(sorted(families - (req | opt))))
    need(req <= families and (role != "ccu" or families & FIELD), "required unit group missing")
    return units


def tree(root):
    need(root.is_dir() and not root.is_symlink(), "missing runtime tree")
    result = {}
    for path in sorted(root.rglob("*")):
        need(not path.is_symlink(), "symlink in runtime")
        if not path.is_dir():
            result[str(path.relative_to(root))] = digest(path)
    return result


def station_claim(home, witness=WITNESS, trust=TRUST, runtime=None):
    import importlib.util

    spec = importlib.util.spec_from_file_location(
        "claim_guard", str(Path(__file__).with_name("runtime-upgrade-guard.py"))
    )
    guard = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(guard)
    return guard.station_marker(home, witness, trust, runtime)


def app_check(a, role, p, name):
    need(a.get("nodeProfile") == role and a.get("nodeDeployment") == p, "mixed or unbound app: " + name)
    enabled = lambda k: a.get(k, {}).get("enabled", False)
    for key in ("mqtt", "mqttDriver", "mqttForward", "computeEngine", "emsCluster", "cameraService", "ota"):
        need(enabled(key) is False, "forbidden process switch: " + key)
    mon = a.get("systemMonitor", {})
    d = mon.get("directMaintenance", {})
    v = d.get("v2", {})
    need(
        d.get("enabled", False) is False
        and not d.get("configFile")
        and not mon.get("recordingTransfer", {}).get("enabled")
        and not mon.get("scadaUpperComputerSafety", {}).get("enabled"),
        "v1/sidecar/recording/safety writer forbidden",
    )
    identity = "/opt/modbus-gateway/config/runtime/device_identity.json"
    need(
        a.get("identityConfigFile", "") in ("", identity)
        and d.get("identityConfigFile", "") in ("", identity)
        and not d.get("appConfigFile"),
        "unbound node identity or monitor app",
    )
    if name == "mms-server" or "mmsServer" in a:
        need(role == "ccu" and name == "mms-server" and "mms-server.service" in p["approvedUnits"]
             and isinstance(a.get("mmsServer"), dict) and enabled("mmsServer") is True,
             "MmsServer requires an explicitly enabled approved CCU unit")
    if "iec104Server" in a:
        need(role == "ccu" and name == "iec104-server" and "iec104-server.service" in p["approvedUnits"],
             "104 server profile outside approved CCU unit")
    is_monitor = ("system-monitor@" + name + ".service") in p["approvedUnits"]
    if "stationSafetyProfileSha256" in a:
        need(is_monitor and isinstance(a["stationSafetyProfileSha256"], str) and SHA.fullmatch(a["stationSafetyProfileSha256"]), "invalid station safety profile binding")
    is_agc = ("agc-avc@" + name + ".service") in p["approvedUnits"]
    need(
        is_monitor == bool(mon.get("enabled")) and is_agc == bool(enabled("agcAvc")),
        "wrong monitor/control app instance",
    )
    need(
        a.get("runtimeMode", "gateway") == ("agc_avc" if is_agc else "gateway")
        and (not is_agc or role == "coord" and not is_monitor),
        "wrong runtimeMode/control instance",
    )
    need(
        a.get("eventStore", {}).get("backend", "legacy") == "legacy"
        and (not enabled("eventEngine") or role == "station-scada"),
        "forbidden event engine/store",
    )
    if enabled("agcAvc"):
        agc = a["agcAvc"]
        rt = agc.get("stationRt", {})
        ipc = rt.get("ccuIpc") if isinstance(rt, dict) else None
        required = {"socketPath", "peerId", "hmacKeyFile", "commissioningFile", "term", "resource"}
        # Authorize the signed schema only. Runtime must independently verify the private files.
        need((agc.get("shadowMode", True) is True and agc.get("submitWrites", False) is False)
             or (agc.get("shadowMode") is False and agc.get("submitWrites") is True
                 and isinstance(ipc, dict) and required <= set(ipc) <= required | {"selectTtlMs", "timeoutMs"}),
             "P0 coord write forbidden")
    need(not enabled("localDisplay") or role == "station-scada", "GUI forbidden")
    need(not a.get("deviceConfigFiles") or role == "ccu", "field device configured")
    if is_monitor:
        need(
            mon.get("diagEnabled", True) is False and mon.get("cellular", {}).get("enabled", True) is False,
            "diagnostic/cellular capability enabled",
        )
        need(
            v.get("enabled") is True
            and v.get("listenPort", 9444) == 9444
            and v.get("listenHosts")
            and d.get("allowedClientCidrs")
            and not d.get("allowAnyClient")
            and not d.get("allowLegacyFixedPassword"),
            "missing isolated v2 maintenance port",
        )
        for h in v["listenHosts"]:
            need(
                ipaddress.IPv4Address(h).is_private and not ipaddress.IPv4Address(h).is_unspecified,
                "unrestricted maintenance interface",
            )
        for c in d["allowedClientCidrs"]:
            need(ipaddress.ip_network(c).is_private, "unrestricted maintenance clients")


def station_unit(home, unit, paths, units):
    """Accept concrete, guarded units only; don't interpret arbitrary systemd directives."""
    base = "/opt/modbus-gateway/"
    rt = "config/runtime/"
    fam = family(unit)
    expected = base + paths[0]
    if fam.endswith("@") or fam in ("iec104-server", "mms-server"):
        instance = fam if fam in ("iec104-server", "mms-server") else unit.split("@")[1][:-8]
        app = rt + "apps/" + instance + ".json"
        regular(home / app)
        if fam in FIELD:
            device = rt + "devices/" + instance + ".json"
            config = load(home / device)
            for key in ("mqtt", "mqttForward", "mqttDriver"):
                need(config.get(key, {}).get("enabled", False) is False, "device MQTT forbidden")
            expected += " --config " + base + device
        expected += " --app-config " + base + app
    elif fam in ("gateway-services", "gateway-health-watchdog"):
        expected += " apply" if fam == "gateway-services" else " run"

    pre = "/usr/bin/python3 -I -B /opt/modbus-gateway/bin/runtime-upgrade-guard.py station-unit /opt/modbus-gateway %n"
    need(os.access(str(regular(home / paths[0])), os.X_OK), "station binary is not executable: " + unit)
    properties = {}
    section = None
    for raw in regular(home / paths[1]).read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith(("#", ";")):
            continue
        need(not line.endswith(chr(92)), "continued unit directives not admitted")
        if line in ("[Unit]", "[Service]", "[Install]"):
            section = line[1:-1]
            continue
        k, eq, v = line.partition("=")
        need(eq and section and (section, k) not in properties, "invalid/duplicate station unit directive")
        properties[section, k] = v
        if section == "Unit" and k in ("After", "Before", "Requires", "Wants"):
            need(
                set(v.split()) <= set(units) | {"network.target", "local-fs.target"},
                "unapproved unit dependency",
            )
        elif section == "Unit" and k in ("Description", "StartLimitIntervalSec", "StartLimitBurst"):
            pass
        elif section == "Install" and k == "WantedBy" and v == "multi-user.target":
            pass
        elif section == "Service" and k in ("ExecStart", "ExecStartPre"):
            pass  # Checked for exact equality below, including arguments and config files.
        elif section == "Service" and k in (
            "Type",
            "User",
            "NoNewPrivileges",
            "Restart",
            "RestartSec",
            "TimeoutStartSec",
            "TimeoutStopSec",
            "KillSignal",
            "KillMode",
            "SuccessExitStatus",
            "RemainAfterExit",
            "LimitNOFILE",
            "LogRateLimitIntervalSec",
            "LogRateLimitBurst",
        ):
            pass
        elif section == "Service" and (
            (k == "WorkingDirectory" and v == "/opt/modbus-gateway")
            or (k in ("StandardOutput", "StandardError") and v == "journal")
        ):
            pass
        else:
            need(False, "unapproved station unit directive: " + k)
    need(properties.get(("Service", "ExecStart")) == expected, "unbound executable/config: " + unit)
    need(properties.get(("Service", "ExecStartPre")) == pre, "missing instance gate: " + unit)


def require_safety_profile(home, units):
    rt = home / "config/runtime"
    profile = rt / "station/safety-profile.conf"
    need(profile.is_file(), "station safety profile missing; diagnostics only")
    actual = digest(profile)
    monitors = [u.split("@")[1][:-8] for u in units if family(u) == "system-monitor@"]
    need(monitors and all(load(rt / "apps" / (name + ".json")).get("stationSafetyProfileSha256") == actual
                          for name in monitors), "station safety profile not bound; diagnostics only")


def check_host_dir_permissions(directory):
    """Reject a replaceable ancestor before reading a station package or runtime."""
    directory = Path(directory).absolute()
    need(".." not in directory.parts, "ambiguous host directory")
    for path in reversed((directory,) + tuple(directory.parents)):
        mode = path.lstat().st_mode
        need(stat.S_ISDIR(mode), "not a host directory: " + str(path))
        need(not (mode & stat.S_IWOTH) or mode & stat.S_ISVTX, "unsafe host directory: " + str(path))


def approved(home, anchor, package=False):
    check_host_dir_permissions(home)
    # Commissioning may precede creation of /var/lib/gateway-station. Check the
    # existing prefix too, even if the package itself is staged under /opt.
    witness_dir = WITNESS.parent
    while not os.path.lexists(str(witness_dir)):
        witness_dir = witness_dir.parent
    check_host_dir_permissions(witness_dir)
    raw = regular(home / MANIFEST).read_bytes()
    m = decode(raw)
    role = m["nodeProfile"]
    p = m["policy"]
    need(
        anchor
        == {"sha256": sha(raw), "stationId": p["stationId"], "nodeId": p["nodeId"], "nodeProfile": role},
        "untrusted digest/identity/profile",
    )
    need(type(m["expiresAt"]) is int and m["expiresAt"] > time.time(), "approval expired")
    units = policy(role, p)
    need(m["packageProfile"] == "project", "station cannot use the legacy base/full bundle")
    need(set(m["unitArtifacts"]) == units, "unit artifact inventory mismatch")
    # Each unit has both an immutable executable and a service definition. Names and
    # dependencies are signed, and every shipped/installed executable is accounted for.
    for u, paths in m["unitArtifacts"].items():
        need(
            type(paths) is list
            and len(paths) == 2
            and rel(paths[0]) == "bin/" + BIN.get(family(u), family(u))
            and rel(paths[1]) == "units/" + u
            and all(x in m["artifacts"] for x in paths),
            "missing signed unit artifacts: " + u,
        )
        station_unit(home, u, paths, units)
    for f, pin in m["artifacts"].items():
        need(digest(home / rel(f)) == pin, "artifact drift: " + f)
    used = {x for paths in m["unitArtifacts"].values() for x in paths}
    helpers = {
        "bin/runtime-upgrade-guard.py",
        "bin/production_role_policy.py",
        "bin/station_policy.py",
        "bin/station_journal.py",
        "bin/offline-runtime-upgrade.py",
    }
    need(set(m["artifacts"]) == used | helpers, "unapproved/missing artifact")
    for prefix in ("bin", "units"):
        need(
            {prefix + "/" + x for x in tree(home / prefix)}
            == {x for x in m["artifacts"] if x.startswith(prefix + "/")},
            "mixed " + prefix + " inventory",
        )
    rt = home / "config/runtime"
    actual = tree(rt)
    need(
        "device_identity.json" in actual and load(rt / "device_identity.json")["machineCode"] == p["nodeId"],
        "device identity drift",
    )
    apps = list((rt / "apps").glob("*.json"))
    need(apps, "no apps")
    for f in apps:
        app = load(f)
        app_check(app, role, p, f.stem)
        for device in app.get("deviceConfigFiles", []):
            prefix = "/opt/modbus-gateway/config/runtime/"
            need(
                isinstance(device, str)
                and device.startswith(prefix + "devices/")
                and rel(device[len(prefix) :]) in actual,
                "unbound field device configuration",
            )
    for u in units:
        if family(u) in ("agc-avc@", "system-monitor@"):
            need((rt / "apps" / (u.split("@")[1][:-8] + ".json")).is_file(), "missing approved app")
    if package:
        require_safety_profile(home, units)
        need(actual == m["runtimeSha256"], "package configuration digest mismatch")
    return m, actual


def decision(home, command, args):
    """Separate versioned authority; never widen the legacy resolver."""
    import sys

    sys.dont_write_bytecode = True
    if command == "claim":
        return 0 if station_claim(home) else 10
    if command == "package":
        approved(home, load(Path(args[0])), package=True)
        return 0
    from station_journal import Journal, ups_blocked

    if command == "ups-unblocked" and not args:
        return 1 if ups_blocked(home) else 0

    j = Journal(home)
    if command == "route" and len(args) == 4:
        j.route(*args)
    elif command == "enroll":
        j.enroll()
    elif command == "lifecycle" and len(args) == 2:
        j.lifecycle(args[0], int(args[1]))
    elif command == "inhibit" and not args:
        j.inhibit()
    elif command == "recover" and not args:
        j.recover()
    elif command == "list" and not args:
        print(
            "\n".join(
                u
                for u in j.admit()
                if u not in ("gateway-services.service", "gateway-health-watchdog.service")
            )
        )
    elif command == "watch-set" and not args:
        boot_id, generation, units = j.watchdog_set()
        print(boot_id, generation)
        print("\n".join(u for u in units if u not in ("gateway-services.service", "gateway-health-watchdog.service")))
    elif command == "start-ticket" and len(args) == 1:
        print(j.admit(args[0], stamp=True))
    elif command == "watchdog-reboot" and not args:
        j.watchdog_reboot()
    elif command == "diagnose" and len(args) == 2:
        j.diagnose(*args)
    elif command == "dispatch" and len(args) == 3:
        j.dispatch(*args)
    elif command in ("check", "unit") and len(args) == 1:
        j.admit(args[0], arm=command == "unit")
    elif command == "process" and len(args) == 7:
        # The kernel identifies the running image and its actual command line,
        # not argv[0], the systemd unit name, or an asserted caller identity.
        proc = Path("/proc") / str(os.getppid())
        stamp = j.admit_process(*args, exe=proc / "exe", argv=(proc / "cmdline").read_bytes().split(b"\0")[1:-1])
        if args[2]:  # field device path; no transport or queue has been touched
            print(stamp)
    elif command == "field-check" and len(args) == 1:
        # Caller already holds the shared installation-directory fence across first open.
        need(j.admit(stamp=True) == args[0], "field startup boot/generation changed")
    elif command in ("preview", "commit", "status"):
        # Bind even an already-running monitor to the currently enrolled manifest.
        role, node, generation = args[:3]
        m = load(home / "config/station-manifest.json")
        need(
            (role, node, generation)
            == (m["nodeProfile"], m["policy"]["nodeId"], str(m["policy"]["manifestGeneration"])),
            "stale server generation",
        )
        if command == "status":
            result = j.status(*args[3:])
        else:
            scope, object_id = args[3:5]
            result = j.apply(command, *args[5:], binding=(role, node, generation, scope, object_id))
        print(json.dumps(result))
    else:
        raise ValueError("invalid station policy operation")
    return 0
