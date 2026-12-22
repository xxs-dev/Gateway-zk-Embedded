#!/usr/bin/env python3
"""Create a review-only generic candidate from an exactly verified programs archive."""
import argparse
import copy
import gzip
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import tempfile


PROGRAM_COMMIT = "5d40272e61e708e4694b4bdc6f15e2886efcd73e"
PROGRAM_SHA = "d7c6646370c884496b072a226de12889dea4931742cf867ffeb9cdb33c1bff09"
MANIFEST_SHA = "bdb874460cf7cfbb6c2d77514b5f21de515893ad01f4185fe778da4a499ad404"
SOURCE = Path(__file__).resolve().parents[1]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def write(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, ensure_ascii=True, indent=2) + "\n", encoding="utf-8")


def hashes(root):
    return {str(path.relative_to(root)).replace("\\", "/"): sha(path)
            for path in sorted(root.rglob("*")) if path.is_file()}


def source_git(*args):
    command = ["git", "-C", str(SOURCE)]
    reference = SOURCE / ".git"
    if reference.is_file():
        gitdir = reference.read_text().strip().split("gitdir: ", 1)[-1].replace("\\", "/")
        if str(SOURCE).startswith("/mnt/") and re.match(r"^[A-Za-z]:/", gitdir):
            gitdir = "/mnt/" + gitdir[0].lower() + gitdir[2:]
            command = ["git", "--git-dir=" + gitdir, "--work-tree=" + str(SOURCE)]
    return subprocess.check_output([*command, *args], env=isolated_environment(), text=True).strip()


def isolated_environment():
    # 外部仓库、工作树、索引和制包选项都不能替换本次核准的输入。
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("GIT_", "EDGE_PACKAGE_")) and k not in (
               "PACKAGE_PROFILE", "ALLOW_DIRTY_SOURCE", "OTA_SIGNING_PUBKEY", "TAR_OPTIONS",
               "COMPONENT_VERSION", "EDGE_TOOLCHAIN_ID")}
    env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, GIT_OPTIONAL_LOCKS="0")
    return env


def source_snapshot():
    if Path(source_git("rev-parse", "--show-toplevel")).resolve() != SOURCE:
        raise ValueError("unexpected assembly source root")
    commit = source_git("rev-parse", "--verify", "HEAD^{commit}")
    if not re.fullmatch(r"[0-9a-f]{40}(?:[0-9a-f]{24})?", commit):
        raise ValueError("invalid assembly source commit")
    files = {path.relative_to(SOURCE).as_posix(): sha(path) for directory in ("deploy", "config/factory")
             for path in sorted((SOURCE / directory).rglob("*")) if path.is_file()}
    files["tools/build_generic_factory.py"] = sha(Path(__file__))
    widget = "products/ems/mobile/2.0/scada/base-project/screens/Devices.json"
    files[widget] = sha(SOURCE / widget)
    # 组装会读取未跟踪的服务和配置，不能让仓库的显示设置隐藏这些改动。
    return commit, bool(source_git("status", "--porcelain", "--untracked-files=all")), files


def stage_git(stage, *args):
    return subprocess.check_output(["git", "-C", str(stage), "-c", "core.hooksPath=/dev/null",
                                    "-c", "core.autocrlf=false", *args],
                                   env=isolated_environment(), text=True).strip()


def stage_snapshot(stage):
    if stage_git(stage, "status", "--porcelain", "--untracked-files=all"):
        raise ValueError("assembly staging tree changed")
    return {"commit": stage_git(stage, "rev-parse", "--verify", "HEAD^{commit}"),
            "tree": stage_git(stage, "rev-parse", "--verify", "HEAD^{tree}"),
            "inputsSha256": sha(stage / "assembly-inputs.json")}


def commit_stage(stage, provenance, components):
    # 构建目录按制包器的规则独立保留。提交其每件摘要、程序来源和实际参与组装的配置及脚本。
    write(stage / "assembly-inputs.json", dict(provenance, components=components))
    (stage / ".gitignore").write_text("/build-aarch64/\n", encoding="utf-8")
    stage_git(stage, "init", "-q", "--template=")
    stage_git(stage, "add", "-f", "--", *(p.name for p in sorted(stage.iterdir())
                                          if p.name not in (".git", "build-aarch64")))
    stage_git(stage, "-c", "user.name=Factory", "-c", "user.email=factory@example.invalid",
              "-c", "commit.gpgSign=false", "commit", "-qm", "记录通用候选包组装输入")
    return stage_snapshot(stage)


def unpack_generated(package, parent):
    # 兼容没有 data 过滤器的 Python，只在新目录展开普通文件和目录。
    for member in package:
        path = PurePosixPath(member.name)
        if path.parts[:1] != ("gateway-factory-defaults",) or ".." in path.parts:
            raise ValueError("invalid staged archive path")
        target = parent / path
        if member.isdir():
            target.mkdir(parents=True, exist_ok=True)
        elif member.isfile():
            target.parent.mkdir(parents=True, exist_ok=True)
            with package.extractfile(member) as source, target.open("xb") as output:
                shutil.copyfileobj(source, output)
            target.chmod(0o755 if member.mode & 0o100 else 0o644)
        else:
            raise ValueError("invalid staged archive member")


def archive(root, destination):
    with destination.open("wb") as raw, gzip.GzipFile(fileobj=raw, mode="wb", filename="", mtime=0) as compressed:
        with tarfile.open(fileobj=compressed, mode="w") as output:
            for path in [root] + sorted(root.rglob("*")):
                name = str(Path(root.name) / path.relative_to(root)).replace("\\", "/")
                info = output.gettarinfo(str(path), arcname=name)
                info.mtime, info.uid, info.gid, info.uname, info.gname = 0, 0, 0, "", ""
                info.mode = 0o755 if info.isdir() or path.suffix in (".sh", ".py") or path.parent.name in ("build-aarch64", "ky-ems") else 0o644
                if info.isfile():
                    with path.open("rb") as data:
                        output.addfile(info, data)
                else:
                    output.addfile(info)


def sanitize(value):
    if isinstance(value, dict):
        result = {}
        for key, item in value.items():
            if key.lower() in ("password", "secretkey", "accesskey", "token", "apikey", "username", "imei", "serialnumber"):
                result[key] = ""
            elif key == "machineCode" or key == "clientId":
                result[key] = "GW_FACTORY_001"
            else:
                result[key] = sanitize(item)
        return result
    if isinstance(value, list):
        return [sanitize(item) for item in value]
    if isinstance(value, str):
        value = re.sub(r"COMM\d{6,}", "GW_FACTORY_001", value)
        return value
    return value


def stage_config(stage):
    runtime = stage / "config/factory/runtime"
    for path in (SOURCE / "config/factory/runtime/apps").glob("*.json"):
        data = sanitize(read(path))
        if path.name != "agc-avc-service.json":
            data["runtimeMode"] = "gateway"
        data["deviceConfigFiles"] = []
        if "localDisplay" in data:
            data["localDisplay"]["enabled"] = False
            data["localDisplay"]["renderer"] = "nativeQt"
            data["localDisplay"]["screens"] = []
            data["localDisplay"].setdefault("scada", {})["enabled"] = False
        for key in ("ota", "computeEngine", "eventEngine", "emsCluster", "cameraService"):
            if isinstance(data.get(key), dict):
                data[key]["enabled"] = False
        if "computeEngine" in data:
            data["computeEngine"]["rules"] = []
        if "cameraService" in data:
            data["cameraService"]["cameras"] = []
        monitor = data.get("systemMonitor", {})
        if "cellular" in monitor:
            monitor["cellular"]["enabled"] = False
            monitor["cellular"].setdefault("routeFailover", {})["enabled"] = False
        if "agcAvc" in data:
            data["agcAvc"]["enabled"] = False
            data["agcAvc"]["shadowMode"] = True
            data["agcAvc"]["submitWrites"] = False
        write(runtime / "apps" / path.name, data)
    write(runtime / "device_identity.json", sanitize(read(SOURCE / "config/factory/runtime/device_identity.json")))
    (runtime / "devices").mkdir(parents=True)
    # No site point table is a valid default for an uncommissioned gateway.
    # Keep a disabled generic virtual config for the separately selected AGC mode.
    write(runtime / "devices/device_agc_avc_virtual.json", {
        "schemaVersion": "1.1.0", "enabled": False,
        "protocol": {"type": "virtual"}, "meters": [],
        "memoryStore": {"enabled": True, "backend": "memory", "sharedMemoryName": "gateway_point_store_agc_avc"}})
    app = read(runtime / "apps/agc-avc-service.json")
    app["deviceConfigFiles"] = ["/opt/modbus-gateway/config/runtime/devices/device_agc_avc_virtual.json"]
    write(runtime / "apps/agc-avc-service.json", app)
    # Widget prototypes retain the product rendering contract, not its site bindings.
    screen = read(SOURCE / "products/ems/mobile/2.0/scada/base-project/screens/Devices.json")
    prototypes = {}
    for kind in ("qtLabel", "qtValue", "qtButton"):
        widget = copy.deepcopy(next(item for item in screen["widgets"] if item["type"] == kind))
        widget.update(widgetId="generic", title="", styleClass="", bindings=[], stateRules=[], action=None)
        widget["properties"] = {"qtText": "", "qtTextColor": "#17212B", "qtBackgroundColor": "transparent",
                                "qtFontSize": 18, "qtTextAlignment": "Left", "qtTransparent": True}
        prototypes[kind] = widget
    write(stage / "config/generic-scada-widgets.json", prototypes)


def verify_program_inputs(programs, manifest_path, commit, program_sha, manifest_sha):
    for value, length in ((commit, 40), (program_sha, 64), (manifest_sha, 64)):
        if not re.fullmatch(r"[0-9a-f]{" + str(length) + r"}", value):
            raise ValueError("program source and digest pins must be full lowercase hexadecimal values")
    if sha(programs) != program_sha or sha(manifest_path) != manifest_sha:
        raise ValueError("fixed program archive/manifest SHA mismatch")
    manifest = read(manifest_path)
    if manifest["sourceCommit"] != commit or manifest["sourceDirty"] is not False:
        raise ValueError("unexpected binary source provenance")
    return manifest


def main(args):
    program_commit = args.program_commit
    program_sha = args.programs_sha256
    manifest_sha = args.manifest_sha256
    manifest = verify_program_inputs(args.programs, args.manifest, program_commit, program_sha, manifest_sha)
    previous = None
    if args.reuse_agc_from:
        previous = read(args.reuse_agc_from / "component-provenance.json")
        if (previous["binarySourceCommit"] != program_commit or previous["programArchiveSha256"] != program_sha or
                previous["programManifestSha256"] != manifest_sha):
            raise ValueError("reused AGC has different binary provenance")
        for name, metadata in previous["artifacts"].items():
            if sha(args.reuse_agc_from / name) != metadata["sha256"]:
                raise ValueError("previous candidate artifact changed: " + name)
    if args.candidate_id and not re.fullmatch(r"candidate-[0-9]+", args.candidate_id):
        raise ValueError("candidate id must have the form candidate-NN")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source_commit, source_dirty, inputs = source_snapshot()
    provenance = {"binarySourceCommit": program_commit, "programArchiveSha256": program_sha,
                  "programManifestSha256": manifest_sha, "assemblySourceCommit": source_commit,
                  "assemblySourceDirty": source_dirty}
    with tempfile.TemporaryDirectory(prefix="generic-factory-") as temporary:
        stage = Path(temporary) / "source"
        stage.mkdir()
        (stage / "deploy").mkdir()
        for path in (SOURCE / "deploy").iterdir():
            if path.is_file() and path.suffix in (".sh", ".py", ".service", ".default", ".conf"):
                (stage / "deploy" / path.name).write_bytes(path.read_bytes().replace(b"\r\n", b"\n"))
        stage_config(stage)
        components = []
        with tarfile.open(str(args.programs), "r:gz") as package:
            members = {member.name: member for member in package.getmembers()}
            if len(members) != len(package.getmembers()):
                raise ValueError("duplicate program archive members")
            for member in members.values():
                if member.issym() or member.islnk() or member.name.startswith("/") or ".." in PurePosixPath(member.name).parts:
                    raise ValueError("unsafe program archive member")
            names = set()
            for component in manifest["components"]:
                name = component["binary"]
                if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,254}", name) or name in names:
                    raise ValueError("invalid or duplicate program name")
                names.add(name)
                member = members[component["archivePath"]]
                if not member.isfile():
                    raise ValueError("expected regular program file")
                data = package.extractfile(member).read()
                if len(data) != component["sizeBytes"] or hashlib.sha256(data).hexdigest() != component["sha256"]:
                    raise ValueError("program component hash mismatch: " + component["binary"])
                if data[:4] != b"\x7fELF" or int.from_bytes(data[18:20], "little") != 183:
                    raise ValueError("program is not AArch64: " + component["binary"])
                relative = "ky-ems/KY-EMS" if component["binary"] == "KY-EMS" else "build-aarch64/" + component["binary"]
                destination = stage / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(data)
                destination.chmod(0o755)
                components.append({"binary": component["binary"], "path": relative,
                                   "sizeBytes": len(data), "sha256": component["sha256"],
                                   "sourceCommit": program_commit, "sourceArchiveSha256": program_sha})
        staging = commit_stage(stage, provenance, components)
        env = isolated_environment()
        env["TMPDIR"] = temporary
        factory_raw = Path(temporary) / "factory.tar.gz"
        overlay_raw = Path(temporary) / "overlay.tar.gz"
        logs = {}
        for script, target in (("build-factory-package.sh", factory_raw), ("build-agc-avc-runtime-package.sh", overlay_raw)):
            process = subprocess.run(["sh", str(stage / "deploy" / script), str(target)],
                                     env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            logs[script] = process.stdout
            if process.returncode:
                (output / (script + ".log")).write_text(process.stdout)
                raise RuntimeError("package staging failed: " + script)
        if (stage_snapshot(stage) != staging or source_snapshot() != (source_commit, source_dirty, inputs)
                or sha(args.programs) != program_sha or sha(args.manifest) != manifest_sha):
            raise ValueError("assembly inputs changed")
        for script, log in logs.items():
            (output / (script + ".log")).write_text(log)
        roots = []
        for name, packed in (("factory", factory_raw), ("agc", overlay_raw)):
            parent = Path(temporary) / name
            parent.mkdir()
            with tarfile.open(str(packed), "r:gz") as package:
                unpack_generated(package, parent)
            roots.append(parent / "gateway-factory-defaults")
        factory, overlay = roots
        shutil.copyfile(stage / "config/generic-scada-widgets.json", factory / "config/generic-scada-widgets.json")
        agc_components = [item for item in components if item["binary"] == "AgcAvcController"]
        agc_manifest = read(overlay / "agc-avc-runtime-manifest.json")
        package_manifest = read(factory / "edge-package-manifest.json")
        if (package_manifest["packageProfile"] != "full" or package_manifest["sourceCommit"] != staging["commit"]
                or package_manifest["sourceDirty"] is not False):
            raise ValueError("unexpected staging provenance")
        staging["dirty"] = package_manifest["sourceDirty"]
        # 两包和来源记录都标明真实组装目录的状态，暂存仓库的状态单独保留。
        provenance.update(stagingSource=staging, sourceDirty=source_dirty)
        # 两个实际归档都要逐件对应程序输入，不能只改写清单中的来源字段。
        actual = {item["binary"]: item for item in package_manifest["components"]}
        expected = names - {"AgcAvcController"}
        if (len(agc_components) != 1 or set(actual) != expected or
                len(actual) != len(package_manifest["components"])):
            raise ValueError("unexpected staged component set")
        for item in components:
            binary = item["binary"]
            directory = overlay if binary == "AgcAvcController" else factory
            if sha(directory / item["path"]) != item["sha256"] or (binary in actual and any(
                    actual[binary][key] != item[key] for key in ("sha256", "sizeBytes", "path"))):
                raise ValueError("staged component mismatch: " + binary)
        agc_manifest.update(provenance, sourceCommit=program_commit, sourceFileHashes=inputs,
                            components=agc_components, files=hashes(overlay))
        agc_manifest["files"].pop("agc-avc-runtime-manifest.json", None)
        write(overlay / "agc-avc-runtime-manifest.json", agc_manifest)
        package_manifest.update(provenance, sourceCommit=source_commit,
                                initializationKind="generic-uncommissioned",
                                packageVersion="generic-review-20260917" + ("-" + args.candidate_id if args.candidate_id else ""),
                                createdBy="build_generic_factory.py", deploymentApproved=False)
        for component in package_manifest["components"]:
            component["sourceCommit"] = program_commit
            component["sourceArchiveSha256"] = program_sha
        write(factory / "edge-package-manifest.json", package_manifest)
        write(factory / "generic-package.json", {"schemaVersion": 1, "kind": "generic-review-candidate",
              "initializationKind": "generic-uncommissioned",
              **provenance, "deploymentApproved": False,
              "hardwareAcceptance": "NOT_RUN", "files": hashes(factory)})
        overlay_files = hashes(overlay)
        if previous:
            if components != previous["components"]:
                raise ValueError("previous candidate program component metadata changed")
            old_archive = args.reuse_agc_from / "gateway-agc-avc-runtime.tar.gz"
            with tarfile.open(old_archive) as package:
                files = {}
                for member in package.getmembers():
                    if member.issym() or member.islnk() or ".." in PurePosixPath(member.name).parts:
                        raise ValueError("unsafe reused AGC archive member")
                    if not member.isfile():
                        continue
                    prefix = "gateway-factory-defaults/"
                    if not member.name.startswith(prefix):
                        raise ValueError("unexpected reused AGC archive root")
                    name = member.name[len(prefix):]
                    if name in files:
                        raise ValueError("duplicate reused AGC archive member")
                    files[name] = hashlib.sha256(package.extractfile(member).read()).hexdigest()
                if files != previous["overlayFiles"]:
                    raise ValueError("reused AGC file hashes differ from provenance")
            def payload(files):
                return {name: digest for name, digest in files.items() if name != "agc-avc-runtime-manifest.json"}
            if payload(files) != payload(overlay_files):
                raise ValueError("AGC payload changed; exact archive reuse is not possible")
            shutil.copyfile(old_archive, output / "gateway-agc-avc-runtime.tar.gz")
            overlay_files = files
        else:
            archive(overlay, output / "gateway-agc-avc-runtime.tar.gz")
        archive(factory, output / "gateway-factory-defaults.tar.gz")
        shutil.copytree(factory / "deploy", output / "deploy")
        # The optional AGC service comes from the same overlay and script source.
        shutil.copyfile(overlay / "deploy/agc-avc@.service", output / "deploy/agc-avc@.service")
        inheritance = None
        if previous:
            def changes(old, new):
                return {name: {"before": old.get(name), "after": new.get(name)} for name in sorted(set(old) | set(new))
                        if old.get(name) != new.get(name)}
            inheritance = {"provenanceSha256": sha(args.reuse_agc_from / "component-provenance.json"),
                           "artifacts": previous["artifacts"], "agcArchiveReusedByteForByte": True,
                           "agcManifestRetainsOriginalAssemblyProvenance": True,
                           "programComponentsUnchanged": True,
                           "factoryChanges": changes(previous["factoryFiles"], hashes(factory)),
                           "pairedDeployChanges": changes(previous["pairedDeployFiles"], hashes(output / "deploy"))}
        write(output / "component-provenance.json", {**provenance,
              "candidateId": args.candidate_id, "inheritedCandidate": inheritance,
              "sourceFileHashes": inputs, "components": components,
              "factoryFiles": hashes(factory), "overlayFiles": overlay_files, "pairedDeployFiles": hashes(output / "deploy"),
              "artifacts": {name: {"sha256": sha(output / name), "sizeBytes": (output / name).stat().st_size}
                            for name in ("gateway-factory-defaults.tar.gz", "gateway-agc-avc-runtime.tar.gz")},
              "deploymentApproved": False, "hardwareAcceptance": "NOT_RUN"})
    print(str(output / "component-provenance.json"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--programs", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--program-commit", default=PROGRAM_COMMIT,
                        help="Exact source commit of the independently verified binary archive")
    parser.add_argument("--programs-sha256", default=PROGRAM_SHA)
    parser.add_argument("--manifest-sha256", default=MANIFEST_SHA)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--candidate-id", default="")
    parser.add_argument("--reuse-agc-from", type=Path,
                        help="Reuse a verified previous candidate AGC archive unchanged, including its original provenance")
    main(parser.parse_args())
