#!/usr/bin/env python3
"""Reject unpinned or dirty inputs before generic package assembly."""
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
import tarfile
import tempfile
import unittest

if __package__:
    from . import build_generic_factory as builder
else:
    import build_generic_factory as builder


class ProgramProvenanceTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.programs = self.root / "programs.tar.gz"
        self.programs.write_bytes(b"fixture, not executable")
        self.manifest = self.root / "manifest.json"
        self.commit = "1" * 40
        self.data = {"sourceCommit": self.commit, "sourceDirty": False, "components": []}
        self.write_manifest()

    def write_manifest(self):
        self.manifest.write_text(json.dumps(self.data), encoding="utf-8")

    def verify(self, commit=None, program_sha=None, manifest_sha=None):
        return builder.verify_program_inputs(
            self.programs, self.manifest, commit or self.commit,
            program_sha or builder.sha(self.programs), manifest_sha or builder.sha(self.manifest))

    def test_explicit_pinned_source(self):
        self.assertEqual(self.data, self.verify())

    def test_archive_digest_mismatch(self):
        with self.assertRaisesRegex(ValueError, "SHA mismatch"):
            self.verify(program_sha="0" * 64)

    def test_manifest_digest_mismatch(self):
        with self.assertRaisesRegex(ValueError, "SHA mismatch"):
            self.verify(manifest_sha="0" * 64)

    def test_wrong_commit(self):
        with self.assertRaisesRegex(ValueError, "provenance"):
            self.verify(commit="2" * 40)

    def test_dirty_and_ambiguous_dirty_fields(self):
        for value in (True, None, 0, "false"):
            with self.subTest(value=value):
                self.data["sourceDirty"] = value
                self.write_manifest()
                with self.assertRaisesRegex(ValueError, "provenance"):
                    self.verify()

    def test_abbreviated_or_invalid_pins(self):
        for kwargs in ({"commit": "1" * 7}, {"commit": "X" * 40},
                       {"program_sha": "a" * 63}, {"manifest_sha": "g" * 64}):
            with self.subTest(kwargs=kwargs):
                with self.assertRaisesRegex(ValueError, "hexadecimal"):
                    self.verify(**kwargs)


class GenericEntryTest(unittest.TestCase):
    # 用只含机器标记和名字的占位件验证制包过程，绝不执行这些文件。
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.source = self.root / "assembly repo"
        self.entry = self.source / "tools/build_generic_factory.py"
        self.entry.parent.mkdir(parents=True)
        shutil.copyfile(builder.__file__, self.entry)
        shutil.copytree(builder.SOURCE / "deploy", self.source / "deploy")
        runtime = self.source / "config/factory/runtime"
        for app in ("monitor", "mqtt", "agc-avc"):
            builder.write(runtime / "apps" / (app + "-service.json"), {"deviceConfigFiles": []})
        builder.write(runtime / "device_identity.json", {})
        builder.write(self.source / "products/ems/mobile/2.0/scada/base-project/screens/Devices.json",
                      {"widgets": [{"type": name} for name in ("qtLabel", "qtValue", "qtButton")]})
        builder.stage_git(self.source, "init", "-q", "--template=")
        builder.stage_git(self.source, "add", "-f", ".")
        builder.stage_git(self.source, "-c", "user.name=fixture", "-c", "user.email=fixture@example.invalid",
                          "-c", "commit.gpgSign=false", "commit", "-qm", "建立通用候选包测试基线")
        self.head = builder.stage_git(self.source, "rev-parse", "HEAD")
        self.programs = self.root / "programs.tar.gz"
        self.pin = self.root / "manifest.json"
        self.commit = "a" * 40
        self.data = {"sourceCommit": self.commit, "sourceDirty": False, "components": []}
        names = ("ModbusRtu Dlt645Driver DioDriver CanDriver IecDriver MqttDriver MqttForwarder EventEngine "
                 "ComputeEngine EmsParityCheck EmsClusterCoordinator SystemMonitor pointctl memory_point_store_migrate "
                 "LocalDisplay QtDisplayBridge CameraService stress_runner KY-EMS AgcAvcController").split()
        self.payloads = {}
        with tarfile.open(self.programs, "w:gz") as archive:
            for name in names:
                data = b"\x7fELF" + bytes(14) + b"\xb7\x00" + name.encode()
                self.payloads[name] = data
                info = tarfile.TarInfo("programs/" + name)
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))
                self.data["components"].append({"binary": name, "archivePath": info.name, "sizeBytes": len(data),
                                                "sha256": hashlib.sha256(data).hexdigest()})
        builder.write(self.pin, self.data)

    def invoke(self, name, *extra, error=None, **settings):
        output = self.root / name
        command = [sys.executable, str(self.entry), "--programs", str(self.programs), "--manifest", str(self.pin),
                   "--program-commit", self.commit, "--programs-sha256", builder.sha(self.programs),
                   "--manifest-sha256", builder.sha(self.pin), "--output", str(output), *extra]
        result = subprocess.run(command, cwd=self.root, env=dict(os.environ, **settings), timeout=60,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stdout)
            self.assertFalse(list(output.glob("*.tar.gz")))
            self.assertFalse((output / "component-provenance.json").exists())
        else:
            self.assertEqual(result.returncode, 0, result.stdout)
        return output

    def verify(self, output, dirty):
        record = builder.read(output / "component-provenance.json")
        self.assertFalse(record["deploymentApproved"])
        self.assertEqual(record["hardwareAcceptance"], "NOT_RUN")
        staging = record["stagingSource"]
        self.assertIs(staging["dirty"], False)
        self.assertRegex(staging["commit"], "^[0-9a-f]{40}$")
        self.assertNotIn(staging["commit"], (self.head, self.commit))
        self.assertRegex(staging["tree"], "^[0-9a-f]{40}$")
        pins = {"binarySourceCommit": self.commit, "programArchiveSha256": builder.sha(self.programs),
                "programManifestSha256": builder.sha(self.pin), "assemblySourceCommit": self.head,
                "assemblySourceDirty": dirty}
        inputs = self.root / "inputs.json"
        builder.write(inputs, dict(pins, components=record["components"]))
        self.assertEqual(staging["inputsSha256"], builder.sha(inputs))
        self.assertEqual(record["sourceFileHashes"]["tools/build_generic_factory.py"], builder.sha(self.entry))
        self.assertEqual(record["pairedDeployFiles"], builder.hashes(output / "deploy"))
        for key, value in pins.items():
            self.assertEqual(record[key], value)
        self.assertIs(record["sourceDirty"], dirty)
        self.assertIs(record["assemblySourceDirty"], dirty)
        self.assertTrue((output / "deploy/offline-runtime-upgrade.py").stat().st_mode & 0o100)
        binaries = {}
        for filename, field, manifest in (
                ("gateway-factory-defaults.tar.gz", "factoryFiles", "edge-package-manifest.json"),
                ("gateway-agc-avc-runtime.tar.gz", "overlayFiles", "agc-avc-runtime-manifest.json")):
            path = output / filename
            self.assertEqual(record["artifacts"][filename], {"sha256": builder.sha(path), "sizeBytes": path.stat().st_size})
            with tarfile.open(path) as package:
                files = {m.name.split("/", 1)[1]: package.extractfile(m).read() for m in package if m.isfile()}
            self.assertEqual(record[field], {n: hashlib.sha256(b).hexdigest() for n, b in files.items()})
            data = json.loads(files[manifest])
            self.assertIs(data["sourceDirty"], dirty)
            self.assertIs(data["assemblySourceDirty"], dirty)
            for key, value in dict(pins, stagingSource=staging).items():
                self.assertEqual(data[key], value)
            if field == "factoryFiles":
                self.assertEqual(data["packageProfile"], "full")
                self.assertEqual(data["sourceCommit"], self.head)
                self.assertEqual(len(data["components"]), 19)
                generic = json.loads(files["generic-package.json"])
                self.assertEqual(generic["stagingSource"], staging)
                self.assertIs(generic["sourceDirty"], dirty)
                self.assertIs(generic["assemblySourceDirty"], dirty)
            else:
                self.assertEqual(data["sourceCommit"], self.commit)
                self.assertEqual([c["binary"] for c in data["components"]], ["AgcAvcController"])
            for item in data["components"]:
                self.assertEqual(item["sourceCommit"], self.commit)
                self.assertEqual(item["sourceArchiveSha256"], pins["programArchiveSha256"])
                binaries[item["binary"]] = files[item["path"]]
        self.assertEqual(binaries, self.payloads)
        self.assertEqual({c["binary"] for c in record["components"]}, set(binaries))

    def test_full_entry_and_unchanged_overlay(self):
        output = self.invoke("candidate", GIT_DIR=str(self.root / "unrelated"), PACKAGE_PROFILE="base",
                             EDGE_PACKAGE_BUILD_DIR=str(self.root / "absent"))
        self.verify(output, False)
        reused = self.invoke("reused", "--reuse-agc-from", str(output))
        self.assertEqual(builder.sha(reused / "gateway-agc-avc-runtime.tar.gz"),
                         builder.sha(output / "gateway-agc-avc-runtime.tar.gz"))
        self.assertTrue(builder.read(reused / "component-provenance.json")["inheritedCandidate"]
                        ["agcManifestRetainsOriginalAssemblyProvenance"])

    def test_real_dirty_source_survives_clean_staging(self):
        (self.source / "untracked").touch()
        self.verify(self.invoke("dirty"), True)

    def package_untracked_input(self, name, content):
        # 只改一次性夹具仓库，先证实默认查询真的漏掉了该文件。
        builder.stage_git(self.source, "config", "--local", "status.showUntrackedFiles", "no")
        self.verify(self.invoke("clean"), False)
        path = self.source / name
        path.write_bytes(content)
        self.assertEqual(builder.stage_git(self.source, "status", "--porcelain"), "")
        self.assertEqual(builder.stage_git(self.source, "status", "--porcelain", "--untracked-files=all"),
                         "?? " + name)
        output = self.invoke("dirty")
        self.verify(output, True)
        record = builder.read(output / "component-provenance.json")
        self.assertEqual(record["sourceFileHashes"][name], builder.sha(path))
        with tarfile.open(output / "gateway-factory-defaults.tar.gz") as package:
            return package.extractfile("gateway-factory-defaults/" + name).read()

    def test_hidden_untracked_service_is_packaged_and_dirty(self):
        content = b"Review sample\n"
        self.assertEqual(self.package_untracked_input("deploy/example-review.service", content), content)

    def test_hidden_untracked_application_is_packaged_and_dirty(self):
        content = self.package_untracked_input("config/factory/runtime/apps/example-review.json",
                                               b'{"deviceConfigFiles": []}\n')
        self.assertEqual(json.loads(content), {"deviceConfigFiles": [], "runtimeMode": "gateway"})

    def test_tracked_change_with_hidden_untracked_files(self):
        builder.stage_git(self.source, "config", "--local", "status.showUntrackedFiles", "no")
        service = self.source / "deploy/ky-ems.service"
        service.write_bytes(service.read_bytes() + b"\n")
        self.verify(self.invoke("tracked"), True)

    def test_bad_input_provenance(self):
        self.invoke("wrong", "--program-commit", "b" * 40, error="unexpected binary source")
        self.data["sourceDirty"] = True
        builder.write(self.pin, self.data)
        self.invoke("dirty", error="unexpected binary source")
        self.data["sourceDirty"] = False
        self.data["components"][0]["sha256"] = "0" * 64
        builder.write(self.pin, self.data)
        self.invoke("bytes", error="program component hash mismatch")

    def test_staging_change_and_source_status_failure(self):
        shim = self.root / "git"
        shim.write_text('''#!/bin/sh
case "$2:$3" in
  */source:status)
    if [ "$FAULT" = change ]; then echo changed >> "$2/config/generic-scada-widgets.json"; fi ;;
  *:status) if [ "$FAULT" = status ]; then exit 128; fi ;;
esac
exec "$REAL_GIT" "$@"
''')
        shim.chmod(0o755)
        env = {"PATH": str(self.root) + os.pathsep + os.environ["PATH"], "REAL_GIT": shutil.which("git")}
        self.invoke("changed", error="package staging failed", FAULT="change", **env)
        self.invoke("status", error="CalledProcessError", FAULT="status", **env)

    def test_missing_source_and_staging_git_failure(self):
        shim = self.root / "git"
        shim.write_text('#!/bin/sh\ncase "$2" in */source) exit 128 ;; esac\nexec "$REAL_GIT" "$@"\n')
        shim.chmod(0o755)
        self.invoke("stage", error="CalledProcessError", PATH=str(self.root) + os.pathsep + os.environ["PATH"],
                    REAL_GIT=shutil.which("git"))
        (self.source / ".git").rename(self.root / "saved")
        self.invoke("missing", error="CalledProcessError")


if __name__ == "__main__":
    unittest.main()
