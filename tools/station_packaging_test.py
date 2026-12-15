#!/usr/bin/env python3
"""Offline only. Never use Windows bash.exe from System32 (WSL)."""
import ast
import hashlib
import hmac
import io
import importlib.util
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

DEPLOY = Path(__file__).resolve().parents[1] / "deploy"
sys.path.insert(0, str(DEPLOY))
import station_package as package

BASH = (Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/bin/bash.exe"
        if os.name == "nt" else Path("/bin/bash"))


class Offline(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name).resolve()

    def invoke(self, *args, ok=True):
        cmd = [str(v) for v in args]
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=str(self.home))
        self.assertEqual(result.returncode == 0, ok, (cmd, result.stdout, result.stderr))
        return result.stdout


class Syntax(Offline):
    def test_syntax(self):
        for name in ["provision-station-role.py", "station_policy.py", "station_package.py", Path(__file__).resolve()]:
            ast.parse((DEPLOY / name).read_text(encoding="utf8"), feature_version=(3, 8))
        if BASH.exists():
            for name in ["build-station-2.0-package.sh", "install-station-2.0.sh", "station-board-preflight.sh"]:
                self.invoke(BASH, "-n", DEPLOY / name)


class Roles(Offline):
    def provision(self, role, *flags, ok=True):
        return self.invoke(sys.executable, "-I", "-B", DEPLOY / "provision-station-role.py",
                           "--role", role, "--station-id", "17", "--output-dir", self.home / role, *flags, ok=ok)

    def test_roles(self):
        for role in ("ccu", "coord", "station-scada"):
            with self.subTest(role=role):
                root = self.home / role
                self.provision(role, "--dry-run")
                self.assertFalse(root.exists())
                self.provision(role)
                self.provision(role, "--check")
                for path in [root] + list(root.rglob("*")):
                    if os.name == "posix":
                        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o700 if path.is_dir() else 0o600)
                    if path.suffix == ".json":
                        json.loads(path.read_bytes())
                etc = root / "etc"
                self.assertTrue(json.loads((etc / "commissioning.json").read_bytes())["readOnly"])
                self.assertFalse((etc / "approval.json").exists())
                if role == "ccu":
                    self.assertEqual(json.loads((etc / "ccu.json").read_bytes())["adapterMode"], "dryRun")
                elif role == "coord":
                    self.assertTrue(json.loads((etc / "agc-avc.json").read_bytes())["agcAvc"]["shadowMode"])
                else:
                    for lane in ("history", "telemetry"):
                        cfg = json.loads((etc / (lane + "-main.json")).read_bytes())
                        self.assertEqual(cfg["flushIntervalMs"], 2000)
                for name in ["epochLedger", "clockEpochLedger"]:
                    ledger = root / "state" / name
                    self.assertEqual(ledger.read_bytes(), b"")
                    ledger.write_bytes(b"\0")
                key = next((root / "keys").iterdir())
                raw = key.read_bytes()
                self.assertEqual(len(raw), 32)
                self.provision(role)
                self.assertEqual(ledger.stat().st_size, 1)
                self.assertEqual(key.read_bytes(), raw)
                key.write_bytes(bytes(reversed(raw)))
                self.provision(role, "--check", ok=False)
                key.write_bytes(raw)
                (etc / "commissioning.json").write_bytes(b"{")
                self.provision(role, "--check", ok=False)
                self.provision(role, ok=False)

    def test_board_and_write(self):
        self.provision("station-scada", "--enable-commissioned-write", ok=False)
        self.provision("ccu", "--enable-commissioned-write")
        self.provision("ccu", "--check")
        self.assertEqual(json.loads((self.home / "ccu/etc/ccu.json").read_bytes())["adapterMode"], "mpstControlled")
        for args in [(), ("--max-jitter-us", "0"), ("--max-jitter-us", "5001")]:
            self.provision("coord", "--board-qualify", *args, ok=False)
        self.assertFalse((self.home / "coord").exists())
        self.provision("coord", "--board-qualify", "--max-jitter-us", "1200", "--enable-commissioned-write")
        self.provision("coord", "--check")
        etc = self.home / "coord/etc"
        cfg = json.loads((etc / "agc-avc.json").read_bytes())["agcAvc"]
        self.assertFalse(cfg["shadowMode"])
        rt = cfg["stationRt"]
        key = Path(rt["dispatchIngress"]["hmacKeyFile"]).read_bytes()
        self.assertNotEqual(key, Path(rt["ccuIpc"]["hmacKeyFile"]).read_bytes())
        board = Path(rt["boardQualificationFile"])
        obj = json.loads(board.read_bytes())
        tag = obj.pop("hmacSha256")
        self.assertEqual(obj, dict(machine=platform.machine(), kernelRelease=platform.release(),
                                   stationId="17", maxJitterUs=1200))
        payload = json.dumps(obj, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()
        self.assertEqual(tag, hmac.new(key, payload, hashlib.sha256).hexdigest())
        board.write_bytes(board.read_bytes().replace(b"1200", b"1201"))
        self.provision("coord", "--check", ok=False)

    def test_utf8_signature(self):
        spec = importlib.util.spec_from_file_location("provision", str(DEPLOY / "provision-station-role.py"))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        key = os.urandom(32)
        with mock.patch.object(module, "os") as system:
            system.uname.return_value = mock.Mock(machine="aarch64", release="6.1-定制")
            files = module.configuration(self.home, "coord", "17", False, True, {"dispatch": key}, 1)
        raw = files["etc/board-qualification.json"]
        payload = '{"kernelRelease":"6.1-定制","machine":"aarch64","maxJitterUs":1,"stationId":"17"}'.encode()
        tag = hmac.new(key, payload, hashlib.sha256).hexdigest().encode()
        self.assertEqual(raw, b'{"hmacSha256":"' + tag + b'",' + payload[1:])

    def test_hardlink_and_missing(self):
        self.provision("coord")
        key = self.home / "coord/keys/local"
        extra = self.home / "link"
        os.link(str(key), str(extra))
        self.provision("coord", "--check", ok=False)
        extra.unlink()
        (self.home / "coord/state/epochLedger").unlink()
        self.provision("coord", "--check", ok=False)
        self.provision("coord", ok=False)

    def test_mode_policy(self):
        spec = importlib.util.spec_from_file_location("provision", str(DEPLOY / "provision-station-role.py"))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        file = mock.Mock()
        file.is_symlink.return_value = False
        st = file.lstat.return_value
        st.st_uid, st.st_nlink = 0, 1
        with mock.patch.object(module, "os") as system:
            system.name = "posix"
            system.geteuid.return_value = 0
            for directory, kind, mode in [(True, stat.S_IFDIR, 0o700), (False, stat.S_IFREG, 0o600)]:
                st.st_mode = kind | mode
                module.private(file, directory)
                st.st_mode |= 0o004
                with self.assertRaises(ValueError):
                    module.private(file, directory)
            st.st_mode = stat.S_IFREG | 0o600
            st.st_uid = 1
            with self.assertRaises(ValueError):
                module.private(file)
            file.parents = ()
            file.exists.return_value = True
            st.st_uid, st.st_mode = 0, stat.S_IFDIR | 0o777
            with self.assertRaises(ValueError):
                module.trusted(file)

    @unittest.skipUnless(os.name == "posix", "POSIX ownership and mode bits required")
    def test_permissions(self):
        self.provision("ccu")
        for name in ["ccu/keys/ccu", "ccu/etc", "ccu", "."]:
            path = self.home / name
            old = stat.S_IMODE(path.stat().st_mode)
            path.chmod(0o777)
            try:
                self.provision("ccu", "--check", ok=False)
            finally:
                path.chmod(old)
        link = self.home / "ccu/etc/commissioning.json"
        original = self.home / "original"
        link.rename(original)
        link.symlink_to(original)
        self.provision("ccu", "--check", ok=False)


@unittest.skipUnless(BASH.exists(), "native Bash unavailable")
class Releases(Offline):
    def setUp(self):
        super().setUp()
        self.prefix = self.home / "release"
        self.prev = self.home / "release.prev"
        self.artifacts = self.home / "arm64"
        self.artifacts.mkdir()

    def build(self, version):
        for name in package.FILES:
            if name.startswith("bin/"):
                (self.artifacts / Path(name).name).write_bytes(version.encode())
        self.invoke(BASH, DEPLOY / "build-station-2.0-package.sh", self.artifacts, version, "--out", self.home)
        return self.home / ("gateway-station-2.0-" + version + "-arm64.tar.gz")

    def manage(self, *args, ok=True):
        return self.invoke(BASH, DEPLOY / "install-station-2.0.sh", "--no-systemd", "--prefix", self.prefix,
                           *args, ok=ok)

    def test_swap(self):
        self.manage("--rollback", ok=False)
        one = self.build("1")
        self.manage("--install", one)
        self.assertIn(b"1 arm64", self.manage("--status"))
        self.assertTrue((self.prefix / "systemd" / package.CPU).is_file())
        self.assertEqual((self.prefix / "systemd" / package.JOURNAL).read_bytes(),
                         (DEPLOY / "systemd" / package.JOURNAL).read_bytes().replace(b"\r\n", b"\n"))
        for version in ("2", "3", "3"):
            self.manage("--install", self.build(version))
        self.assertEqual(package.verify(self.prev)[0], "2")
        self.manage("--rollback")
        self.assertEqual((self.prefix / "bin/StationCcuGate").read_bytes(), b"2")
        self.assertEqual(package.verify(self.prev)[0], "3")
        (self.prev / "bin/StationCcuGate").write_bytes(b"x")
        self.manage("--rollback", ok=False)
        self.assertEqual(package.verify(self.prefix)[0], "2")

    def test_rehearsal_boundaries(self):
        one = self.build("1")
        with mock.patch.object(package, "PREFIX", self.prefix):
            for action in (["--install", str(one)], ["--rollback"]):
                with self.assertRaisesRegex(ValueError, "explicit"):
                    package.manage(["--no-systemd"] + action)
                for prefix in (self.prefix, self.prev, self.home, self.prefix / "sub", self.prev / "sub"):
                    with self.assertRaisesRegex(ValueError, "overlaps"):
                        package.manage(["--no-systemd", "--prefix", str(prefix)] + action)
        for bad in ("//opt/gateway-2.0", "//opt/gateway-2.0.prev"):
            for action in (["--install", str(one)], ["--rollback"]):
                with self.assertRaisesRegex(ValueError, "ambiguous"):
                    package.manage(["--no-systemd", "--prefix", bad] + action)
        self.assertFalse(self.prefix.exists())

    def test_reserved_sources_and_outputs(self):
        for base in ("opt", "etc", "run", "var/lib", "var/log", "data"):
            reserved = Path(self.home.anchor) / base / "modbus-gateway/sub"
            with self.assertRaisesRegex(ValueError, "reserved"):
                package.build([str(reserved), "1", "--out", str(self.home)])
            with self.assertRaisesRegex(ValueError, "reserved"):
                package.build([str(self.artifacts), "1", "--out", str(reserved)])
            with self.assertRaisesRegex(ValueError, "reserved"):
                package.manage(["--no-systemd", "--prefix", str(self.prefix), "--install", str(reserved / "a")])
        self.assertFalse(self.prefix.exists())

    def test_redirected_paths(self):
        one = self.build("1")
        alias = self.home / "alias"
        target = self.home / "real"
        target.mkdir()
        if os.name == "nt":
            import _winapi
            _winapi.CreateJunction(str(target), str(alias))
        else:
            alias.symlink_to(target, target_is_directory=True)
        for argv in ([str(alias), "1"], [str(self.artifacts), "1", "--out", str(alias / "sub")]):
            with self.assertRaisesRegex(ValueError, "unsafe link"):
                package.build(argv)
        with self.assertRaisesRegex(ValueError, "unsafe link"):
            package.manage(["--no-systemd", "--prefix", str(self.prefix), "--install", str(alias / one.name)])
        self.assertEqual(list(target.iterdir()), [])

    def test_rollback_damaged_active(self):
        for version in ("1", "2"):
            self.manage("--install", self.build(version))
        (self.prefix / "bin/StationCcuGate").write_bytes(b"broken")
        with mock.patch.object(sys, "stderr", new_callable=io.StringIO) as err:
            package.manage(["--no-systemd", "--prefix", str(self.prefix), "--rollback"])
        self.assertEqual(package.verify(self.prefix)[0], "1")
        self.assertFalse(self.prev.exists())
        saved, = self.home.glob(".station-*/quarantine")
        self.assertIn(str(saved), err.getvalue())
        self.assertEqual((saved / "bin/StationCcuGate").read_bytes(), b"broken")

    def test_reverse_failure_preserves_backup(self):
        for version in ("1", "2"):
            self.manage("--install", self.build(version))
        three = self.build("3")
        rename = package.rename

        def fault(src, dest):
            if src.name in ("new", "old"):
                raise OSError("rename failed " + src.name)
            rename(src, dest)

        with mock.patch.object(package, "rename", side_effect=fault), mock.patch.object(
                sys, "stderr", new_callable=io.StringIO) as err:
            with self.assertRaisesRegex(OSError, "rename failed old"):
                package.manage(["--no-systemd", "--prefix", str(self.prefix), "--install", str(three)])
        saved, = self.home.glob(".station-*/old")
        self.assertIn(str(saved.parent), err.getvalue())
        self.assertEqual(package.verify(saved)[0], "1")
        self.assertEqual(package.verify(self.prefix)[0], "2")

    def test_release_permissions(self):
        with mock.patch.object(package, "os") as system:
            system.name = "posix"
            system.geteuid.return_value = 0
            for name, mode in [("scripts/station_package.py", 0o755), ("bin/StationCcuGate", 0o755),
                               ("VERSION", 0o644)]:
                self.assertEqual(package.file_mode(name), mode)
                for uid, bits in [(1, mode), (0, mode | 0o020), (0, mode ^ 0o111)]:
                    with self.assertRaises(ValueError):
                        package.release_mode(name, mock.Mock(st_uid=uid, st_mode=bits), mode)
            for uid, bits in [(1, 0o755), (0, 0o775)]:
                with self.assertRaises(ValueError):
                    package.trusted_directory(self.home, mock.Mock(st_uid=uid, st_mode=bits))

    @unittest.skipUnless(os.name == "posix", "POSIX execution bits required")
    def test_status_and_rollback_reject_mode_changes(self):
        for version in ("1", "2"):
            self.manage("--install", self.build(version))
        for path, bits in [("scripts/station-board-preflight.sh", 0o644), ("bin/StationCcuGate", 0o644),
                           ("scripts", 0o775), ("", 0o777), ("VERSION", 0o666)]:
            target = self.prev / path
            mode = stat.S_IMODE(target.stat().st_mode)
            target.chmod(bits)
            try:
                self.manage("--status", ok=False)
                self.manage("--rollback", ok=False)
            finally:
                target.chmod(mode)
            self.assertEqual(package.verify(self.prefix)[0], "2")

    def test_archive(self):
        one = self.build("1")
        self.manage("--install", one)
        for attack in ("digest", "traversal", "link", "duplicate", "missing"):
            bad = self.home / "bad.tar.gz"
            with tarfile.open(str(one)) as src, tarfile.open(str(bad), "w:gz") as dst:
                for member in src:
                    blob = src.extractfile(member).read()
                    if member.name == "bin/StationCcuGate":
                        if attack == "digest":
                            blob = b"x"
                        if attack == "traversal":
                            member.name = "../../escape"
                        if attack == "link":
                            member.type = tarfile.SYMTYPE
                            member.linkname = "../../escape"
                            member.size = 0
                        if attack == "duplicate":
                            dst.addfile(member, io.BytesIO(blob))
                        if attack == "missing":
                            continue
                    dst.addfile(member, io.BytesIO(blob))
            self.manage("--install", bad, ok=False)
            self.assertEqual(package.verify(self.prefix)[0], "1")
            self.assertFalse(self.prev.exists())
            self.assertFalse((self.home / "escape").exists())

    def test_post_swap_failure(self):
        self.manage("--install", self.build("1"))
        self.manage("--install", self.build("2"))
        three = self.build("3")
        original = package.verify

        def fault(path):
            result = original(path)
            if path == self.prefix and result[0] == "3":
                raise ValueError("simulated post-swap failure")
            return result

        with mock.patch.object(package, "verify", side_effect=fault):
            with self.assertRaisesRegex(ValueError, "post-swap"):
                package.manage(["--no-systemd", "--prefix", str(self.prefix), "--install", str(three)])
        self.assertEqual(package.verify(self.prefix)[0], "2")
        self.assertEqual(package.verify(self.prev)[0], "1")

    def test_systemd_undo_in_temporary_tree(self):
        self.manage("--install", self.build("1"))
        base = self.home / "systemd"
        units = base / "system"
        units.mkdir(parents=True)
        original = units / package.CPU
        original.write_bytes(b"prior")
        original.chmod(0o640)
        mode = stat.S_IMODE(original.stat().st_mode)
        with mock.patch.object(package.subprocess, "run") as run:
            run.side_effect = [OSError("reload failed"), None]
            with self.assertRaisesRegex(OSError, "reload failed"):
                with package.ExitStack() as undo:
                    package.systemd(self.prefix, undo, base)
        self.assertEqual(original.read_bytes(), b"prior")
        self.assertEqual(stat.S_IMODE(original.stat().st_mode), mode)
        self.assertEqual(list(units.iterdir()), [original])
        self.assertFalse((base / "journald.conf.d" / package.JOURNAL).exists())

    def test_restore_unit_metadata(self):
        target = self.home / "unit"
        previous = mock.Mock(st_uid=37, st_gid=52, st_mode=stat.S_IFREG | 0o640)
        with mock.patch.object(package, "os") as system, mock.patch.object(Path, "chmod") as chmod:
            system.name = "posix"
            package.replace_file(target, b"prior", previous)
            system.chown.assert_called_once_with(mock.ANY, 37, 52)
            chmod.assert_called_once_with(0o640)
        self.assertEqual(target.read_bytes(), b"prior")

    def test_systemd_enablement(self):
        self.manage("--install", self.build("1"))
        base = self.home / "systemd"
        base.mkdir()
        for code, state in [(0, "enabled"), (1, "disabled"), (1, ""), (1, "masked"), (2, "disabled")]:
            with self.subTest(state=state, code=code), mock.patch.object(package.subprocess, "run") as run:
                run.return_value = subprocess.CompletedProcess([], code, stdout=state + "\n")
                with package.ExitStack() as undo:
                    if (code, state) in ((0, "enabled"), (1, "disabled")):
                        package.systemd(self.prefix, undo, base)
                    else:
                        with self.assertRaisesRegex(ValueError, "enablement"):
                            package.systemd(self.prefix, undo, base)
                commands = [call.args[0][1] for call in run.call_args_list]
                expected = ["enable", "disable"] if (code, state) == (1, "disabled") else []
                self.assertEqual(commands, ["daemon-reload", "is-enabled"] + expected + ["daemon-reload"])

    def test_reserved_and_ambiguous_paths(self):
        reserved = Path(self.home.anchor) / "opt/modbus-gateway/test"
        with self.assertRaises(ValueError):
            package.safe(reserved)
        with self.assertRaises(ValueError):
            package.safe(self.home / ".." / "escape")

    def test_unmanaged_prefix(self):
        self.prefix.mkdir()
        marker = self.prefix / "keep"
        marker.write_bytes(b"keep")
        self.manage("--install", self.build("1"), ok=False)
        self.assertEqual(marker.read_bytes(), b"keep")


if __name__ == "__main__":
    unittest.main(verbosity=2)
