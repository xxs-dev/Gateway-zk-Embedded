#!/usr/bin/env python3
"""Initialize one persistent role. Repeated runs verify, never rotate or reset."""
import argparse
import hashlib
import hmac
import json
import os
from pathlib import Path
import platform
import re
import secrets
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from station_package import checked_path
from station_policy import decode, need, serial, sha, ID


def trusted(path):
    for part in reversed((path,) + tuple(path.parents)):
        if not part.exists() and not part.is_symlink():
            continue
        st = part.lstat()
        need(stat.S_ISDIR(st.st_mode) and not part.is_symlink(), "unsafe directory " + str(part))
        if os.name == "posix":
            sticky_tmp = part in (Path("/tmp"), Path("/var/tmp")) and st.st_mode & stat.S_ISVTX
            need(st.st_uid in (0, os.geteuid()) and (sticky_tmp or not st.st_mode & 0o022),
                 "unsafe ancestor " + str(part))


def private(path, directory=False):
    st = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    need(kind(st.st_mode) and not path.is_symlink() and (directory or st.st_nlink == 1),
         "unsafe file type " + str(path))
    if os.name == "posix":
        need(st.st_uid == os.geteuid() and stat.S_IMODE(st.st_mode) == (0o700 if directory else 0o600),
             "unsafe permissions " + str(path))
    return st.st_size


def peer(name):
    return dict(peerId=name, uid=0, gid=0)


def board_bytes(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"),
                      allow_nan=False).encode("utf-8")


def configuration(root, role, station, write, board, keys, jitter):
    def path(name):
        return str(root / name)

    def key(name):
        return path("keys/" + name)

    data = "/data/gateway-2.0"
    grant = dict(stationId=station, mappingEpoch=1)
    resource = dict(physicalDeviceId="pcs", controlDimension="ActivePower")
    gate = "/run/gz-ccu/ipc"
    witness = "/run/gz-witness/ipc"
    files = {"commissioning.json": dict(grant, role=role, shadowMode=not write, readOnly=not write,
                                        clockEpochLedger=path("state/clockEpochLedger"),
                                        epochLedger=path("state/epochLedger"))}
    if write:
        files["approval.json"] = grant
    if board:
        machine, release = (os.uname().machine, os.uname().release) if hasattr(os, "uname") else (
            platform.machine(), platform.release())
        payload = dict(machine=machine, kernelRelease=release, stationId=station, maxJitterUs=jitter)
        signature = hmac.new(keys["dispatch"], board_bytes(payload), hashlib.sha256).hexdigest()
        files["board-qualification.json"] = dict(payload, hmacSha256=signature)
    if role == "ccu":
        ccu = dict(stationId=station, ledgerDir=data + "/ledger", anchorDir=path("anchor"),
                   socketPath=gate, hmacKeyFile=key("ccu"), allowedUids=[0],
                   allowedPeers=[peer("a"), peer("b"), peer("control")],
                   conflictGraph=dict(mappingEpoch=1, resources=[resource], couplings=[]),
                   adapterMode="dryRun", provisionEmpty=False,
                   haWitness=dict(socketPath=witness, hmacKeyFile=key("witness")),
                   upsGuard=dict(dataDir=data + "/ups", runDir="/run/gateway-station"))
        if write:
            # No guessed register indices, setpoints or limits. Require site bindings.
            ccu.update(adapterMode="mpstControlled", commissioningFile=path("etc/approval.json"),
                       southboundBindings=[])
        files["ccu.json"] = ccu
        files["witness.json"] = dict(stationId=station, nodeA="a", nodeB="b", socketPath=witness,
                                     hmacKeyFile=key("witness"), termLedger=path("state/termLedger"), leaseMs=2000)
    elif role == "coord":
        for node, other in (("a", "b"), ("b", "a")):
            local = "/run/gz-coord-" + node
            files["coord-" + node + ".json"] = dict(
                stationId=station, node=node, other=other, socketPath=local + "/ipc",
                statusPath=local + "/status", peerSocket="/run/gz-coord-" + other + "/ipc",
                localKeyFile=key("local"), witnessSocket=witness, witnessKeyFile=key("witness"),
                ccuSocket=gate, ccuKeyFile=key("ccu"), fifoPriority=85, requireRealtime=True)
        rt = dict(lockMemory=True, priority=85, sampleRing="/gz_sas_control",
                  authenticatedNode="ccu", logicalDevice="pcs")
        if write:
            if board:
                rt["boardQualificationFile"] = path("etc/board-qualification.json")
            peers = [peer("dispatch")]
            files["dispatch-approval.json"] = dict(grant, allowedPeers=peers,
                                                   clockEpochLedger=path("state/clockEpochLedger"))
            rt.update(ccuIpc=dict(socketPath=gate, peerId="control", hmacKeyFile=key("ccu"),
                                  commissioningFile=path("etc/approval.json"), resource=resource,
                                  term=1, selectTtlMs=2000, timeoutMs=500),
                      dispatchIngress=dict(socketPath="/run/gz-dispatch/ipc", hmacKeyFile=key("dispatch"),
                                           commissioningFile=path("etc/dispatch-approval.json"), allowedPeers=peers))
        deployment = dict(stationId=station, nodeId="coord", manifestGeneration=1,
                          approvedUnits=["agc-avc@control.service"], allowedConfigScopes=[], allowedV2Routes=[],
                          allowV1Listener=False, allowMqttPublisher=False, lifecycleState="starting",
                          approvalLedger="/var/lib/gateway-station/witness.sqlite")
        controller = dict(enabled=True, shadowMode=not write, submitWrites=write, stationRt=rt,
                          pcs=[dict(machineCode="pcs", enabled=True)], agc=dict(enabled=True), avc=dict(enabled=False))
        files["agc-avc.json"] = dict(nodeProfile="coord", runtimeMode="agc_avc",
                                     nodeDeployment=deployment, agcAvc=controller)
    else:
        def feed(lane):
            return dict(node="ccu", device="pcs", ring="/gz_sas_" + lane, directory=data + "/" + lane + "-main",
                        sourceId=1, mappingEpoch=1, observer=False, points=[])
        files["history-main.json"] = dict(feed=feed("history"), queueId=1, quotaMiB=128,
                                          minFreeMiB=512, flushIntervalMs=2000)
        numeric = int(station) if re.fullmatch("[1-9][0-9]{0,9}", station) else 0
        files["telemetry-main.json"] = dict(feed=feed("telemetry"), stationId=numeric if numeric < 2**32 else 0,
                                            epochLedger=path("state/epochLedger"), hmacKeyFile=key("telemetry"),
                                            scale=1, replayMs=10000, flushIntervalMs=2000,
                                            output=dict(mode="B", directory=data + "/ferry-main"))
    return {"etc/" + name: (board_bytes(value) if name == "board-qualification.json"
                           else serial(value).rstrip(b"\n")) for name, value in files.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--role", required=True, choices=["ccu", "coord", "station-scada"])
    parser.add_argument("--station-id", required=True)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--max-jitter-us", type=int)
    parser.add_argument("--board-qualify", action="store_true")
    parser.add_argument("--enable-commissioned-write", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true")
    mode.add_argument("--check", action="store_true")
    args = parser.parse_args()
    role, station = args.role, args.station_id
    root = checked_path(args.output_dir)
    need(ID.fullmatch(station) and ".." not in args.output_dir.parts and root != root.parent, "invalid ID or path")
    need(not args.board_qualify or args.max_jitter_us is not None,
         "--board-qualify requires measured --max-jitter-us (1..5000)")
    os.umask(0o077)
    trusted(root)
    if os.name == "posix":
        for host in ("/", "/var", "/var/lib", "/data"):
            trusted(Path(host))
    existing = root.exists() and any(root.iterdir())
    need(existing or not args.check, "no role to check")
    dirs = ["etc", "keys", "state"] + (["anchor"] if role == "ccu" else [])
    ledgers = ["clockEpochLedger", "epochLedger"] + (["termLedger"] if role == "ccu" else [])
    board, write = args.board_qualify, args.enable_commissioned_write
    jitter = args.max_jitter_us
    if existing:
        for sub in [""] + dirs:
            private(root / sub, True)
        index = root / "integrity.json"
        need(private(index) <= 16384, "oversize integrity file")
        manifest = decode(index.read_bytes())
        need(isinstance(manifest, dict), "invalid integrity file")
        if args.check:
            board = board or "etc/board-qualification.json" in manifest
            write = write or "etc/approval.json" in manifest
            if board and jitter is None:
                approval = root / "etc/board-qualification.json"
                need(private(approval) <= 4096, "oversize board file")
                obj = decode(approval.read_bytes())
                need(isinstance(obj, dict), "invalid board file")
                jitter = obj.get("maxJitterUs")
    if board:
        need(type(jitter) is int and 1 <= jitter <= 5000, "invalid measured max jitter")
    need(board or args.max_jitter_us is None, "jitter requires board qualification")
    need(not write or role != "station-scada", "station-scada is read-only")
    names = {"ccu": ["ccu", "witness"], "coord": ["ccu", "witness", "local", "dispatch"],
             "station-scada": ["telemetry"]}[role] + (["dispatch"] if board and role != "coord" else [])
    keys = {}
    for name in names:
        file = root / "keys" / name
        if existing:
            need(private(file) == 32, "invalid key length")
        keys[name] = file.read_bytes() if existing else secrets.token_bytes(32)
    need(len(set(keys.values())) == len(names), "key reuse")
    files = configuration(root, role, station, write, board, keys, jitter)
    files.update({"keys/" + name: value for name, value in keys.items()})
    files["integrity.json"] = serial({name: sha(value) for name, value in files.items()})
    if existing:
        need({p.name for p in root.iterdir()} == set(dirs) | {"integrity.json"}, "unexpected role files")
        need({p.name for p in (root / "state").iterdir()} == set(ledgers), "unexpected ledger files")
        for name, expected in files.items():
            file = root / name
            need(private(file) == len(expected), "wrong length " + name)
            raw = file.read_bytes()
            if name.endswith(".json"):
                decode(raw)
            need(hmac.compare_digest(raw, expected), "changed " + name)
        for sub in ("keys", "etc"):
            need({str(p.name) for p in (root / sub).iterdir()} ==
                 {n.split("/")[1] for n in files if n.startswith(sub + "/")}, "unexpected " + sub)
        for name in ledgers:
            need(private(root / "state" / name) < 2**32 - 1, "ledger exhausted")
    elif not args.dry_run:
        root.mkdir(mode=0o700, parents=True, exist_ok=True)
        if os.name == "posix":
            need(root.stat().st_uid == os.geteuid(), "foreign role directory")
            root.chmod(0o700)
        for sub in dirs:
            (root / sub).mkdir(mode=0o700)
        files.update({"state/" + name: b"" for name in ledgers})
        for name, raw in files.items():
            with (root / name).open("xb") as stream:
                stream.write(raw)
    print(json.dumps(dict(role=role, stationId=station, output=str(root), write=write, board=board,
                          action="checked" if existing else "planned" if args.dry_run else "initialized")))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        sys.exit(str(exc))
