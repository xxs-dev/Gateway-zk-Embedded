#!/usr/bin/env python3
"""Offline installer regression: root + private Linux mount/PID/IPC namespaces only."""
import argparse
import hashlib
import io
import json
import os
import copy
import importlib.util
import re
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import struct
import sys
import tarfile
import tempfile
import time
import unittest
from unittest import mock
import zipfile


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(text, bytes):
        path.write_bytes(text)
    else:
        path.write_text(text, encoding="utf-8")


class InstallIsolationTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="gateway-install-test-", dir=PRIVATE_BACKING))
        self.root.chmod(0o755)
        self.addCleanup(shutil.rmtree, self.root)
        # These are private mounts, never the host directories.
        for directory in PROTECTED:
            for entry in Path(directory).iterdir():
                if entry.is_dir() and not entry.is_symlink():
                    shutil.rmtree(entry)
                else:
                    entry.unlink()
        self.marker = Path("/run/gateway-health-watchdog/applying")
        write(self.marker, "kind=other-install\npid=999999\n")
        write(Path("/run/gateway-health-watchdog/manual-stop"), "keep\n")
        write(Path("/dev/shm/gateway_point_store_fixture"), "keep-shm\n")
        write(Path("/tmp/unrelated"), "keep-tmp\n")
        self.log = self.root / "systemctl.log"
        write(self.log, "")
        mock = self.root / "mock"
        write(mock / "systemctl", """#!/bin/sh
printf '%s\\n' "$*" >> "$SYSTEMCTL_LOG"
[ "$1" != "${FAIL_SYSTEMCTL_ACTION:-none}" ] || exit 42
run_unit_pre() {
  unit="$1"
  transaction=$(cat /opt/modbus-gateway/data/runtime-upgrade-stop) || return 1
  path="/etc/systemd/system/$unit.d/90-offline-$transaction.conf"
  if [ ! -f "$path" ]; then
    template="${unit%%@*}@.service"
    path="/etc/systemd/system/$template.d/90-offline-$transaction.conf"
  fi
  [ -f "$path" ] || return 41
  pre=$(sed -n 's/^ExecStartPre=//p' "$path")
  [ -n "$pre" ] || return 41
  printf 'pre %s\\n' "$unit" >> "$SYSTEMCTL_LOG"
  set -- $pre
  "$@"
}
case "$1" in
  list-unit-files)
    echo 'ky-ems.service enabled'
    [ "${OFFLINE_WATCHDOG_DISCOVERED:-0}" != 1 ] || echo 'gateway-health-watchdog.service disabled'
    [ "${OFFLINE_TEST:-0}" != 1 ] || echo 'compute-engine@.service disabled' ;;
  stop|show)
    if [ "$1" = stop ]; then
      case " $* " in *' ky-ems.service '*) rm -f "$HOME/qt-started" ;; esac
    fi
    if [ "$1" = stop ] && [ "${MUTATE_MONITOR_DROPIN_ON_STOP:-0}" = 1 ]; then
      printf '# changed after preflight\n' >> /etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf
    fi
    if [ "$1" = stop ] && [ "${CREATE_MONITOR_SHM_ON_STOP:-0}" = 1 ]; then
      ln -s /dev/shm/missing-monitor-store /dev/shm/gateway_point_store_system_monitor
    fi
    case "$*" in *@.service*) echo 'cannot operate on uninstantiated template' >&2; exit 45 ;; esac
    if [ "$1" = show ]; then
      if [ "$2" = --property=Id,ActiveState,MainPID ]; then
        shift 2
        first=1
        for unit do
          [ "$first" = 1 ] || printf '\n'
          printf 'Id=%s\nActiveState=%s\nMainPID=%s\n' "$unit" "${BATCH_ACTIVE_STATE:-inactive}" "${BATCH_MAIN_PID:-0}"
          first=0
        done
        exit 0
      fi
      if [ "${OFFLINE_TEST:-0}" = 1 ]; then
        case "$*" in
          *UnitFileState*) echo "${OFFLINE_UNIT_STATE:-disabled}" ;;
          *--property=LoadState*gateway-health-watchdog.service*) echo "${OFFLINE_WATCHDOG_LOAD_STATE:-loaded}" ;;
          *--property=ActiveState*gateway-health-watchdog.service*) echo "${OFFLINE_WATCHDOG_ACTIVE_STATE:-inactive}" ;;
          *--property=FragmentPath*system-monitor@monitor-service.service*) echo /etc/systemd/system/system-monitor@.service ;;
          *--property=FragmentPath*gateway-services.service*) echo /etc/systemd/system/gateway-services.service ;;
          *--property=FragmentPath*gateway-health-watchdog.service*) echo /etc/systemd/system/gateway-health-watchdog.service ;;
          *--property=FragmentPath*ky-ems.service*) echo /etc/systemd/system/ky-ems.service ;;
          *--property=FragmentPath*qt-display-bridge.service*) echo /etc/systemd/system/qt-display-bridge.service ;;
          *--property=DropInPaths*system-monitor@monitor-service.service*)
            for path in /etc/systemd/system/system-monitor@monitor-service.service.d/90-offline-*.conf /etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf; do
              [ ! -f "$path" ] || printf '%s ' "$path"
            done
            [ -z "${MONITOR_EXTRA_DROPIN:-}" ] || printf '%s ' "$MONITOR_EXTRA_DROPIN"
            if [ -n "${MONITOR_EXTRA_DROPIN_AFTER_RELOAD:-}" ] && [ ! -e /etc/systemd/system/system-monitor@monitor-service.service.d/90-offline-fixture-offline.conf ]; then
              printf '%s ' "$MONITOR_EXTRA_DROPIN_AFTER_RELOAD"
            fi
            echo ;;
          *--property=DropInPaths*ky-ems.service*)
            for path in /etc/systemd/system/ky-ems.service.d/90-offline-*.conf; do
              [ ! -f "$path" ] || printf '%s ' "$path"
            done
            echo ;;
          *--property=DropInPaths*qt-display-bridge.service*)
            for path in /etc/systemd/system/qt-display-bridge.service.d/90-offline-*.conf; do
              [ ! -f "$path" ] || printf '%s ' "$path"
            done
            echo ;;
          *--property=DropInPaths*gateway-services.service*|*--property=DropInPaths*gateway-health-watchdog.service*)
            unit="${*##* }"
            for path in /etc/systemd/system/"$unit".d/90-offline-*.conf; do
              [ ! -f "$path" ] || printf '%s ' "$path"
            done
            [ -z "${ACTIVATION_EXTRA_DROPIN:-}" ] || printf '%s ' "$ACTIVATION_EXTRA_DROPIN"
            echo ;;
          *--property=MainPID*qt-display-bridge.service*)
            if [ "${BRIDGE_STARTS_WITH_QT:-0}" = 1 ] && [ -e "$HOME/qt-started" ]; then echo 4321; else echo 0; fi ;;
          *--property=MainPID*system-monitor@monitor-service.service*|*--property=MainPID*ky-ems.service*) echo 0 ;;
          *--property=MainPID*gateway-services.service*|*--property=MainPID*gateway-health-watchdog.service*) echo 0 ;;
          *--property=ActiveState*qt-display-bridge.service*)
            if [ "${BRIDGE_STARTS_WITH_QT:-0}" = 1 ] && [ -e "$HOME/qt-started" ]; then echo active; else echo inactive; fi ;;
          *--property=ActiveState*graphical.target*) echo "${GRAPHICAL_TARGET_STATE:-active}" ;;
          *--property=ConditionResult*qt-display-bridge.service*)
            if [ "${BRIDGE_STARTS_WITH_QT:-0}" = 1 ] && [ -e "$HOME/qt-started" ]; then echo yes; else echo "${BRIDGE_CONDITION_RESULT:-no}"; fi ;;
          *--property=EnvironmentFiles*ky-ems.service*)
            echo '/opt/modbus-gateway/config/runtime/qt-display.env (ignore_errors=yes)' ;;
          *--property=Environment\\ --value\\ ky-ems.service*)
            echo 'DISPLAY=:0 QT_QPA_PLATFORM=xcb XDG_RUNTIME_DIR=/run/ky-ems' ;;
          *--property=Environment\\ --value\\ system-monitor@monitor-service.service*)
            if [ -n "${MONITOR_ENV_SHOW_OVERRIDE:-}" ]; then
              echo "$MONITOR_ENV_SHOW_OVERRIDE"
            else
              sed -n '2s/^Environment=//p' /etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf
            fi ;;
          *--property=EnvironmentFiles*|*--property=UnsetEnvironment*|*--property=PassEnvironment*) : ;;
          *) echo inactive ;;
        esac
      else echo 4242; fi
    fi ;;
  start)
    if [ "${ACTIVATION_EMULATE_UNIT_LOAD:-0}" = 1 ]; then
      if [ "$2" = ky-ems.service ] && [ "${BRIDGE_FORCE_CONDITION_PASS:-0}" = 1 ]; then
        run_unit_pre qt-display-bridge.service || exit 43
      fi
      run_unit_pre "$2" || exit 43
    fi
    if [ "$2" = ky-ems.service ]; then
      [ "${FAIL_QT_START:-0}" != 1 ] || exit 42
      : > "$HOME/qt-started"
    fi ;;
  daemon-reload)
    if [ "${MUTATE_MONITOR_DROPIN_BEFORE_START:-0}" = 1 ] && [ ! -e /etc/systemd/system/system-monitor@monitor-service.service.d/90-offline-fixture-offline.conf ]; then
      printf '# changed before start\n' >> /etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf
    fi ;;
  restart) [ "${FAIL_RESTART:-0}" != 1 ] || exit 42 ;;
esac
exit 0
""")
        write(mock / "sleep", "#!/bin/sh\nexit 0\n")
        write(mock / "cp", """#!/bin/sh
for arg do
  case "$arg" in
    */bin/MqttDriver) [ "${FAIL_COPY:-0}" != 1 ] || exit 43 ;;
  esac
done
exec /bin/cp "$@"
""")
        for path in mock.iterdir():
            path.chmod(0o755)
        self.env = {"PATH": f"{mock}:/usr/sbin:/usr/bin:/sbin:/bin",
                    "HOME": str(self.root), "LANG": "C", "SYSTEMCTL_LOG": str(self.log)}
        self.before = self.snapshot()

    def snapshot(self):
        result = {}
        for directory in PROTECTED:
            for path in Path(directory).rglob("*"):
                result[str(path)] = ("link", os.readlink(path)) if path.is_symlink() else (
                    ("dir",) if path.is_dir() else ("file", path.read_bytes()))
        return result

    def run_script(self, script, args=(), env=None, timeout=30):
        command = ["sh", str(REPO / "deploy" / script), *map(str, args)]
        child = subprocess.Popen(command, env={**self.env, **(env or {})}, stdin=subprocess.DEVNULL,
                                 text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 start_new_session=True)
        try:
            stdout, _ = child.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            # Stop descendants before private fixture directories are removed.
            try:
                os.killpg(child.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            child.communicate(timeout=5)
            raise
        process = subprocess.CompletedProcess(command, child.returncode, stdout)
        with (EVIDENCE / (self.id().split(".")[-1] + ".log")).open("a") as output:
            output.write(f"script={script} args={args} exit={process.returncode}\n{process.stdout}\n")
        return process

    def factory(self):
        source = self.root / "source"
        shutil.copytree(REPO / "deploy", source / "deploy")
        write(source / "config/generic-scada-widgets.json", (REPO / "config/generic-scada-widgets.json").read_bytes())
        for binary in ("SystemMonitor", "MqttDriver", "MqttForwarder", "pointctl"):
            write(source / "build-aarch64" / binary, "fixture-not-executable\n")
        for app in ("monitor-service", "mqtt-service"):
            write(source / "config/factory/runtime/apps" / (app + ".json"),
                  '{"runtimeMode":"gateway","deviceConfigFiles":[]}\n')
        return {"GATEWAY_HOME": str(self.root / "gateway"), "SOURCE_ROOT": str(source),
                "DEFAULT_SOURCE_ROOT": str(source), "DEPLOY_DIR": str(source / "deploy"),
                "FACTORY_DIR": str(source / "config/factory"), "TEMPLATES_DIR": str(source / "none"),
                "EXAMPLES_DIR": str(source / "none"), "INSTALL_SYSTEMD": "0", "START_SERVICES": "0",
                "RESET_SHM": "0", "INIT_PROMPT": "0", "INIT_MQTT_TLS_ENABLED": "false",
                "INIT_DIRECT_MAINTENANCE_ENABLED": "0", "PACKAGE_PROFILE": "base"}

    def assert_isolated(self):
        self.assertEqual(self.before, self.snapshot(), "protected filesystem changed")
        self.assertEqual("", self.log.read_text(), "isolated mode invoked systemctl")

    def test_factory_isolated_success(self):
        env = self.factory()
        result = self.run_script("install-factory-config.sh", env=env)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertTrue((self.root / "gateway/bin/SystemMonitor").is_file())
        self.assert_isolated()

    def test_ota_rollback_service_failure_is_not_success(self):
        job = "rollback-failure"
        backup = self.root / "backup"
        staging = self.root / "staging"
        write(backup / job / "previous_version.txt", "old-version\n")
        write(staging / "applied_version.txt", "candidate-version\n")
        write(staging / job / "restart_services.txt", "compute-engine@test.service\n")
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.tar.gz", "candidate", job, backup, staging],
                                 {"FAIL_SYSTEMCTL_ACTION": "restart"})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertNotIn("success jobId=", result.stdout)
        self.assertEqual("candidate-version\n", (staging / "applied_version.txt").read_text())
        self.assertTrue(Path("/run/gateway-health-watchdog/manual-stop").is_file())

    def test_ota_rollback_service_boundaries(self):
        for action in ("daemon-reload", "enable", "reload-or-restart", "is-active"):
            with self.subTest(action=action):
                job = "rollback-" + action
                backup = self.root / "backup"
                staging = self.root / "staging"
                write(backup / job / "previous_version.txt", "old\n")
                write(staging / "applied_version.txt", "candidate\n")
                write(staging / job / "restart_services.txt", "gateway-services.service\n")
                result = self.run_script("ota-rollback.sh",
                                         [self.root / "artifact.tar.gz", "candidate", job, backup, staging],
                                         {"FAIL_SYSTEMCTL_ACTION": action})
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertNotIn("success jobId=", result.stdout)
                self.assertIn("status=failed", (staging / ("rollback_" + job + ".txt")).read_text())
                self.assertEqual("candidate\n", (staging / "applied_version.txt").read_text())

    def test_ota_rollback_preserves_identity_and_durable_data(self):
        job = "rollback-preserve"
        backup = self.root / "backup"
        staging = self.root / "staging"
        live = Path("/opt/modbus-gateway")
        preserved = {"data/control-dedup.sqlite": "new durable dedup state\n",
                     "data/cluster-membership.json": '{"membershipEpoch":2}\n',
                     "data/ems-cluster-consensus.json": '{"term":17}\n',
                     "config/runtime/device_identity.json": '{"machineCode":"LOCAL"}\n'}
        for name, value in preserved.items():
            write(live / name, value)
            write(backup / job / "opt/modbus-gateway" / name, "old snapshot must not replace live state\n")
        write(backup / job / "opt/modbus-gateway/config/runtime/apps/monitor.json", '{"old":true}\n')
        write(backup / job / "previous_version.txt", "old-version\n")
        write(staging / job / "restart_services.txt", "compute-engine@test.service\n")
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.tar.gz", "candidate", job, backup, staging])
        self.assertEqual(0, result.returncode, result.stdout)
        for name, value in preserved.items():
            self.assertEqual(value, (live / name).read_text(), name)
        self.assertEqual('{"old":true}\n', (live / "config/runtime/apps/monitor.json").read_text())
        self.assertEqual("old-version\n", (staging / "applied_version.txt").read_text())

    def test_scada_rollback_failure_does_not_stop_gateway(self):
        staging = self.root / "staging"
        job = "scada-failure"
        write(staging / job / "package-type.txt", "packageType=scada\n")
        write(staging / job / "scada-install-state.txt", "scadaRoot=/invalid\n")
        before = Path("/run/gateway-health-watchdog/manual-stop").read_bytes()
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.kyscada", "candidate", job, self.root / "backup", staging])
        self.assertNotEqual(0, result.returncode)
        self.assertEqual(before, Path("/run/gateway-health-watchdog/manual-stop").read_bytes())
        self.assertEqual("", self.log.read_text())

    def test_ota_rollback_marker_failure_still_cleans_up(self):
        staging = self.root / "staging"
        job = "marker-failure"
        write(staging / job / "restart_services.txt", "compute-engine@test.service\n")
        manual = Path("/run/gateway-health-watchdog/manual-stop")
        manual.unlink()
        manual.mkdir()
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.tar.gz", "candidate", job, self.root / "backup", staging],
                                 {"FAIL_SYSTEMCTL_ACTION": "restart"})
        self.assertEqual(42, result.returncode, result.stdout)
        self.assertFalse(self.marker.exists())
        self.assertIn("stop compute-engine@test.service", self.log.read_text())

    def test_ota_rollback_tls_implicit_unit_is_stopped_on_failure(self):
        job = "tls-failure"
        backup = self.root / "backup"
        staging = self.root / "staging"
        write(backup / job / "opt/modbus-gateway/config/runtime/tls/fixture", "test-only\n")
        write(staging / job / "restart_services.txt", "compute-engine@test.service\n")
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.tar.gz", "candidate", job, backup, staging],
                                 {"FAIL_SYSTEMCTL_ACTION": "reload-or-restart"})
        self.assertNotEqual(0, result.returncode)
        self.assertIn("stop gateway-services.service", self.log.read_text())
        self.assertNotIn("stop unrelated", self.log.read_text())

    def ota_package(self, target, contents, compatibility=None):
        package = self.root / "ota-package"
        write(package / "payload", contents)
        manifest = {"version": "fixture", "files": [{"path": "payload", "target": target,
                    "sha256": hashlib.sha256(contents.encode()).hexdigest()}], "restart": {"services": []}}
        if compatibility is not None:
            manifest["runtimeCompatibility"] = compatibility
        write(package / "manifest.json", json.dumps(manifest))
        artifact = self.root / "fixture.tar.gz"
        with tarfile.open(artifact, "w:gz") as archive:
            archive.add(package / "manifest.json", arcname="manifest.json")
            archive.add(package / "payload", arcname="payload")
        return [artifact, "fixture", "fixture-job", self.root / "backup", self.root / "staging"]

    def test_ota_runtime_rejected_before_any_live_change(self):
        target = Path("/opt/modbus-gateway/bin/ModbusRtu")
        write(target, "old runtime\n")
        args = self.ota_package(str(target), "candidate runtime\n",
                                {"pointStoreAbi": 11, "clusterProtocol": 2, "upgradeMode": "offline-all-participants"})
        result = self.run_script("ota-apply.sh", args)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn("offline all-participant", result.stdout)
        self.assertEqual("old runtime\n", target.read_text())
        self.assertEqual("", self.log.read_text())

    def test_ota_plain_config_is_not_blocked(self):
        target = Path("/opt/modbus-gateway/config/runtime/logic/fixture.json")
        result = self.run_script("ota-apply.sh", self.ota_package(str(target), '{"value":1}\n'))
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('{"value":1}\n', target.read_text())

    def test_ota_refuses_device_keys_and_certificates(self):
        tls = Path("/opt/modbus-gateway/config/runtime/tls")
        maintenance = Path("/opt/modbus-gateway/config/maintenance-v2")
        for target in (tls / "GW0001-client.key", tls / "GW0001-client.pem", tls / "ca.crt", tls / "GW0001-client.key.pending",
                       tls / ".previous-mqtt/ca.crt", maintenance / "server.key", maintenance / "server.crt"):
            with self.subTest(target=str(target)):
                write(target, "device credential\n")
                result = self.run_script("ota-apply.sh", self.ota_package(str(target), "from a package\n"))
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertIn("may not install device keys or certificates", result.stdout)
                self.assertEqual("device credential\n", target.read_text())

    def test_ota_still_installs_the_ticket_key_list(self):
        target = Path("/opt/modbus-gateway/config/maintenance-v2/trusted-ticket-keys.json")
        result = self.run_script("ota-apply.sh", self.ota_package(str(target), "{}\n"))
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual("{}\n", target.read_text())

    def test_ota_clean_skips_device_credentials(self):
        tls = Path("/opt/modbus-gateway/config/runtime/tls")
        write(tls / "GW0001-client.key", "key\n")
        write(tls / "old-stunnel.conf", "old\n")
        # The payload is plain config so no service restart runs in the background of this fixture.
        args = self.ota_package("/opt/modbus-gateway/config/runtime/logic/fixture.json", "{}\n")
        package = self.root / "ota-package"
        manifest = json.loads((package / "manifest.json").read_text())
        manifest["cleanBeforeApply"] = [{"target": str(tls), "patterns": ["*"]}]
        write(package / "manifest.json", json.dumps(manifest))
        with tarfile.open(args[0], "w:gz") as archive:
            archive.add(package / "manifest.json", arcname="manifest.json")
            archive.add(package / "payload", arcname="payload")
        result = self.run_script("ota-apply.sh", args)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual("key\n", (tls / "GW0001-client.key").read_text())
        self.assertFalse((tls / "old-stunnel.conf").exists())

    def test_ota_compatibility_type_missing_and_conflict_rejected(self):
        valid = {"pointStoreAbi": 11, "clusterProtocol": 2, "upgradeMode": "offline-all-participants"}
        for bad in ({}, {**valid, "pointStoreAbi": "11"}, {**valid, "clusterProtocol": True},
                    {**valid, "pointStoreAbi": 10}, {**valid, "upgradeMode": "rolling"},
                    {**valid, "unknown": 1}):
            with self.subTest(compatibility=bad):
                target = Path("/opt/modbus-gateway/config/runtime/logic/fixture.json")
                result = self.run_script("ota-apply.sh", self.ota_package(str(target), '{}\n', bad))
                self.assertNotEqual(0, result.returncode)
                self.assertIn("runtimeCompatibility", result.stdout)
                self.assertFalse(target.exists())

    def test_runtime_rollback_refuses_unknown_abi_backup(self):
        target = Path("/opt/modbus-gateway/bin/ComputeEngine")
        write(target, "current runtime\n")
        backup = self.root / "backup"
        write(backup / "job/opt/modbus-gateway/bin/ComputeEngine", "old runtime\n")
        result = self.run_script("ota-rollback.sh",
                                 [self.root / "artifact.tar.gz", "candidate", "job", backup, self.root / "staging"])
        self.assertNotEqual(0, result.returncode)
        self.assertIn("offline all-participant recovery", result.stdout)
        self.assertEqual("current runtime\n", target.read_text())
        self.assertTrue(Path("/run/gateway-health-watchdog/manual-stop").is_file())

    def test_legacy_v9_entrypoint_retired_without_side_effects(self):
        result = self.run_script("upgrade-legacy-runtime-v9.sh")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("retired", result.stdout)
        self.assert_isolated()

    def offline_fixture(self, modes=("create",)):
        fixture = EVIDENCE / "offline-upgrade-fixture"
        if not fixture.exists():
            command = ["g++", "-std=c++14", "-O0", "-pthread", str(REPO / "tools/offline_upgrade_fixture.cpp"), "-lrt", "-o", str(fixture)]
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
            write(EVIDENCE / "fixture-compile.log", result.stdout)
            self.assertEqual(0, result.returncode, result.stdout)
        home = Path('/opt/modbus-gateway')
        write(home / 'bin/ComputeEngine', 'old compute\n')
        write(home / 'bin/MqttDriver', 'old mqtt\n')
        write(home / 'config/runtime/device_identity.json', '{"machineCode":"A"}\n')
        write(home / 'data/cluster-membership.json', '{"schemaVersion":"1.0","clusterId":"OFFLINE_FIXTURE","membershipEpoch":1,"assignments":[{"nodeId":"A","cabinetNo":1},{"nodeId":"B","cabinetNo":2}]}\n')
        write(home / 'data/control-dedup.sqlite', 'current durable dedup\n')
        write(home / 'data/ems-cluster-consensus.json', '{"term":19}\n')
        segments = []
        for i, mode in enumerate(modes):
            source, target = 'offline_source_' + str(i), 'offline_target_' + str(i)
            subprocess.run([str(fixture), mode, source], check=True, stdout=subprocess.PIPE)
            segments.append({'source': source, 'target': target, 'sha256': hashlib.sha256((Path('/dev/shm') / source).read_bytes()).hexdigest()})
        write(home / 'config/runtime/apps/compute.json', json.dumps({'computeEngine': {'sharedMemoryNames': [s['source'] for s in segments], 'outputDefaultSharedMemoryName': segments[0]['source']}, 'emsCluster': {'enabled': True, 'clusterId': 'OFFLINE_FIXTURE', 'expectedMembers': 2, 'maxMembers': 2, 'lockedCabinetNo': 1, 'controlEnabled': False, 'virtualSharedMemoryName': segments[0]['source']}}))
        payload = self.root / 'payload'
        migration_cli = Path(os.environ.get('GATEWAY_TEST_MIGRATION_BINARY',
                                            str(REPO / 'build-aarch64/memory_point_store_migrate')))
        self.assertTrue(migration_cli.is_file() and os.access(migration_cli, os.X_OK),
                        'set GATEWAY_TEST_MIGRATION_BINARY to a verified test-host executable')
        products = [('ComputeEngine', Path('/usr/bin/true')), ('MqttDriver', Path('/usr/bin/false')),
                    ('memory_point_store_migrate', migration_cli)]
        components = []
        for name, source in products:
            dest = payload / 'programs/bin' / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, dest)
            dest.chmod(0o755)
            components.append({'kind': 'product', 'target': name, 'archivePath': 'programs/bin/' + name,
                               'bytes': dest.stat().st_size, 'sha256': hashlib.sha256(dest.read_bytes()).hexdigest()})
        write(EVIDENCE / 'native-fixture-provenance.json', json.dumps({
            'runtimeExecution': 'test-host CLI only, not installed program acceptance',
            'migrationCli': components[-1],
            'fixtureSourceSha256': hashlib.sha256((REPO / 'tools/offline_upgrade_fixture.cpp').read_bytes()).hexdigest(),
            'fixtureBinarySha256': hashlib.sha256(fixture.read_bytes()).hexdigest(),
            'runtimeRebuilds': 0}, indent=2) + '\n')
        manifest = self.root / 'program-manifest.json'
        write(manifest, json.dumps({'sourceCommit': 'native-fixture-not-ARM-release', 'components': components}))
        config = home / 'config/runtime'
        sha = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
        approval = {'schemaVersion': 'offline-shm11-2', 'mode': 'fixed-voter', 'transactionId': 'fixture-offline',
                    'runtimeCompatibility': {'pointStoreAbi': 11, 'clusterProtocol': 2, 'upgradeMode': 'offline-all-participants'},
                    'controlEnabled': False, 'expiresAtUnix': int(time.time()) + 300,
                    'gatewayHome': str(home), 'nodeId': 'A', 'programManifestSha256': sha(manifest),
                    'identitySha256': sha(config / 'device_identity.json'), 'membershipSha256': sha(home / 'data/cluster-membership.json'),
                    'installPaths': {c['target']: 'bin/' + c['target'] for c in components},
                    'installedRuntimeSha256': {'bin/' + n: sha(home / 'bin' / n) for n in ('ComputeEngine', 'MqttDriver')},
                    'configSha256': {str(p.relative_to(config)): sha(p) for p in config.rglob('*') if p.is_file()},
                    'units': ['gateway-services.service', 'gateway-health-watchdog.service', 'ky-ems.service', 'compute-engine@.service', 'compute-engine@fixture.service'],
                    'offlineVoters': {n: {'controlDisabled': True, 'participantsStopped': True, 'restartInhibited': True, 'evidenceSha256': 'a' * 64} for n in ('A', 'B')},
                    'segments': segments}
        write(self.root / 'approval.json', json.dumps(approval))
        return home, approval

    def monitor_binding_fixture(self):
        home, approval = self.offline_fixture()
        source = 'gateway_point_store_COMM202600998_monitor'
        Path('/dev/shm/offline_source_0').rename(Path('/dev/shm') / source)
        approval['segments'][0]['source'] = source
        config = home / 'config/runtime/apps/compute.json'
        document = json.loads(config.read_text())
        document['computeEngine']['sharedMemoryNames'] = [source]
        document['computeEngine']['outputDefaultSharedMemoryName'] = source
        document['emsCluster']['virtualSharedMemoryName'] = source
        write(config, json.dumps(document))
        approval['configSha256']['apps/compute.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
        approval['units'].append('system-monitor@monitor-service.service')
        dropin = Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf')
        body = ('[Service]\nEnvironment=GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=' + source + '\n').encode()
        self.assertEqual(106, len(body))
        self.assertEqual('5bb12c8ae5ddd2844b01a0c50ebc33cc6594b7a8c30b96e6c7d3f89544dc74fe',
                         hashlib.sha256(body).hexdigest())
        dropin.parent.mkdir(parents=True)
        dropin.write_bytes(body)
        dropin.chmod(0o644)
        approval['systemMonitorShmDropinSha256'] = hashlib.sha256(body).hexdigest()
        return home, approval, dropin, body

    def b_implicit_default_fixture(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        default = Path('/dev/shm/gateway_point_store')
        source = Path('/dev/shm/offline_source_1')
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'create', source.name], check=True,
                       stdout=subprocess.PIPE)
        source.rename(default)
        approval['segments'].append({'source': default.name, 'target': 'offline_target_1',
                                    'sha256': hashlib.sha256(default.read_bytes()).hexdigest()})
        apps = home / 'config/runtime/apps'
        (apps / 'compute.json').unlink()
        old_name = approval['segments'][0]['source']
        for name in ('camera-service.json', 'monitor-service.json', 'mqtt-service.json'):
            document = {'deviceConfigFiles': [],
                        'mqttDriver': {'sharedMemoryName': old_name, 'sharedMemoryNames': [old_name]},
                        'cameraService': {'enabled': False, 'sharedMemoryName': old_name},
                        'emsCluster': {'enabled': False, 'controlEnabled': False}}
            if name != 'camera-service.json':
                document['mqttDriver']['enabled'] = False
                document['computeEngine'] = {'enabled': False, 'sharedMemoryNames': [old_name],
                                             'outputDefaultSharedMemoryName': old_name}
                document['localDisplay'] = {'enabled': False, 'sharedMemoryNames': [old_name]}
            if name == 'monitor-service.json':
                document['systemMonitor'] = {'enabled': True}
            write(apps / name, json.dumps(document))
        identity = home / 'config/runtime/device_identity.json'
        write(identity, '{"machineCode":"COMM202600998"}\n')
        approval['nodeId'] = 'COMM202600998'
        approval['identitySha256'] = hashlib.sha256(identity.read_bytes()).hexdigest()
        approval['mode'] = 'standalone'
        approval['offlineLocal'] = dict(approval.pop('offlineVoters')['A'], nodeId=approval['nodeId'])
        approval.pop('membershipSha256')
        (home / 'data/cluster-membership.json').unlink()
        template = Path('/etc/systemd/system/system-monitor@.service')
        shutil.copyfile(REPO / 'deploy/system-monitor@.service', template)
        approval['units'].append('system-monitor@.service')
        archive = ACCEPTANCE / 'evidence/raw/GW-20260809-002/helper-r4-20260924T102700Z/r3-candidate-cd6b529.recovered.tar.gz'
        with tarfile.open(archive) as bundle:
            binary = bundle.extractfile('programs/bin/SystemMonitor').read()
        self.assertEqual('91f5ab7fd6a1221931defa8f4531b1734f0d2c9b17da9bc0ae6b677d121f0928',
                         hashlib.sha256(binary).hexdigest())
        product = self.root / 'payload/programs/bin/SystemMonitor'
        product.write_bytes(binary)
        product.chmod(0o755)
        write(home / 'bin/SystemMonitor', 'old system monitor\n')
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        manifest['components'].append({'kind': 'product', 'target': 'SystemMonitor',
                                       'archivePath': 'programs/bin/SystemMonitor', 'bytes': len(binary),
                                       'sha256': hashlib.sha256(binary).hexdigest()})
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        approval['installPaths']['SystemMonitor'] = 'bin/SystemMonitor'
        approval['installedRuntimeSha256']['bin/SystemMonitor'] = hashlib.sha256((home / 'bin/SystemMonitor').read_bytes()).hexdigest()
        config = home / 'config/runtime'
        approval['configSha256'] = {str(p.relative_to(config)): hashlib.sha256(p.read_bytes()).hexdigest()
                                   for p in config.rglob('*') if p.is_file()}
        return home, approval, dropin

    def test_offline_b_default_monitor_observe_roundtrip(self):
        home, approval, dropin = self.b_implicit_default_fixture()
        original = dropin.read_bytes()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertIs(True, state['unreferencedDefaultShm'])
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(approval['segments'][1]['sha256'],
                         hashlib.sha256(Path('/dev/shm/gateway_point_store').read_bytes()).hexdigest())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, dropin.read_bytes())

    def test_offline_monitor_dropin_precedence_systemd_loader(self):
        if not shutil.which('systemd-analyze', path=self.env['PATH']):
            self.skipTest('systemd-analyze unavailable')
        units = self.root / 'systemd-units'
        template = 'edge-dropin-probe@.service'
        instance = 'edge-dropin-probe@check.service'
        write(units / template, '[Unit]\nDescription=drop-in precedence probe\nDefaultDependencies=no\n'
              '[Service]\nType=oneshot\nExecStart=/usr/bin/true\n')
        write(units / (template + '.d/90-offline-probe.conf'), '[Unit]\nDescription=template\n')
        write(units / (instance + '.d/90-offline-probe.conf'), '[Unit]\nDescription=instance\n')
        write(units / (instance + '.d/998-shm.conf'), '[Service]\nEnvironment=PROBE_SHM=target\n')
        result = subprocess.run(['systemd-analyze', 'verify', instance],
                                env={**self.env, 'SYSTEMD_UNIT_PATH': str(units),
                                     'SYSTEMD_LOG_LEVEL': 'debug', 'SYSTEMD_LOG_TARGET': 'console'},
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=30)
        write(EVIDENCE / 'systemd-dropin-precedence.log', result.stdout)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('DropIn Path: ' + str(units / (instance + '.d/90-offline-probe.conf')), result.stdout)
        self.assertIn('DropIn Path: ' + str(units / (instance + '.d/998-shm.conf')), result.stdout)
        self.assertNotIn('DropIn Path: ' + str(units / (template + '.d/90-offline-probe.conf')), result.stdout)

    def test_offline_b_default_monitor_unknown_app_rejected(self):
        home, approval, dropin = self.b_implicit_default_fixture()
        config = home / 'config/runtime'
        write(config / 'apps/extra.json', '{}\n')
        approval['configSha256']['apps/extra.json'] = hashlib.sha256((config / 'apps/extra.json').read_bytes()).hexdigest()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('B monitor default', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_b_default_monitor_primary_camera_rejected(self):
        home, approval, _ = self.b_implicit_default_fixture()
        path = home / 'config/runtime/apps/monitor-service.json'
        doc = json.loads(path.read_text())
        doc['cameraService']['enabled'] = True
        write(path, json.dumps(doc))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(path.read_bytes()).hexdigest()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('B monitor default', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_b_default_monitor_enabled_cluster_rejected(self):
        home, approval, _ = self.b_implicit_default_fixture()
        path = home / 'config/runtime/apps/monitor-service.json'
        doc = json.loads(path.read_text())
        doc['emsCluster']['enabled'] = True
        write(path, json.dumps(doc))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(path.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('standalone cannot bypass an enabled EMS cluster', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_b_default_monitor_extra_dropin_rejected(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'MONITOR_EXTRA_DROPIN':
                                  '/etc/systemd/system/system-monitor@monitor-service.service.d/override.conf'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('effective drop-ins changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_b_default_monitor_dropin_change_before_start_rejected(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'MONITOR_EXTRA_DROPIN_AFTER_RELOAD':
                                  '/etc/systemd/system/system-monitor@monitor-service.service.d/override.conf'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('effective drop-ins changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_b_default_monitor_binding_change_before_start_rejected(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'MUTATE_MONITOR_DROPIN_BEFORE_START': '1'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('monitor SHM drop-in changed before start', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_monitor_binding_roundtrip(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        source = (REPO / 'src/system_monitor_points.cpp').read_text()
        self.assertIn('std::getenv("GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME")', source)
        self.assertIn('std::string(kSharedMemoryName)', source)
        self.assertIn('system_monitor_points::sharedMemoryName()', (REPO / 'system_monitor_main.cpp').read_text())
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        target = approval['segments'][0]['target']
        self.assertEqual(original.replace(approval['segments'][0]['source'].encode(), target.encode()), dropin.read_bytes())
        self.assertEqual(0o644, stat.S_IMODE(dropin.stat().st_mode))
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertEqual(0, self.offline_run('observe').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, dropin.read_bytes())
        self.assertEqual(0o644, stat.S_IMODE(dropin.stat().st_mode))

    def test_offline_monitor_binding_missing_or_unsupported_rejected(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        approval.pop('systemMonitorShmDropinSha256')
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('monitor SHM binding', result.stdout)
        self.assertEqual(original, dropin.read_bytes())
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_monitor_effective_env_mismatch_rejected(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'MONITOR_ENV_SHOW_OVERRIDE':
                                  'GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=' + approval['segments'][0]['source']})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('monitor SHM effective environment', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, dropin.read_bytes())

    def test_offline_monitor_binding_observe_changed_file_rejected(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        installed = dropin.read_bytes()
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        dropin.write_bytes(installed + b'# foreign change\n')
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('monitor SHM drop-in changed before observe', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertIn('monitor SHM drop-in changed since transaction', self.offline_run('recover').stdout)
        dropin.write_bytes(installed)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, dropin.read_bytes())

    def test_offline_monitor_binding_changed_or_unsupported_file_rejected(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        dropin.write_bytes(original + b'# extra\n')
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
        approval['systemMonitorShmDropinSha256'] = hashlib.sha256(dropin.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unsupported monitor SHM drop-in', result.stdout)
        dropin.write_bytes(original.replace(approval['segments'][0]['source'].encode(), b'\xff'))
        approval['systemMonitorShmDropinSha256'] = hashlib.sha256(dropin.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unsupported monitor SHM drop-in', result.stdout)

    def test_offline_monitor_binding_post_stop_change_rejected(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        result = self.offline_run(approval=approval, env={'MUTATE_MONITOR_DROPIN_ON_STOP': '1'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('monitor SHM drop-in changed during stop', result.stdout)
        self.assertNotEqual(original, dropin.read_bytes())
        self.assertFalse(Path('/dev/shm/offline_target_0').exists())

    def test_offline_monitor_binding_partial_recover(self):
        home, approval, dropin, original = self.monitor_binding_fixture()
        binary = home / 'bin/MqttDriver'
        subprocess.run(['mount', '--bind', str(binary), str(binary)], check=True)
        try:
            result = self.offline_run(approval=approval)
            self.assertNotEqual(0, result.returncode, result.stdout)
            self.assertNotEqual(original, dropin.read_bytes())
        finally:
            subprocess.run(['umount', str(binary)], check=True)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, dropin.read_bytes())
        self.assertEqual(0o644, stat.S_IMODE(dropin.stat().st_mode))

    def test_offline_absent_watchdog_not_found_roundtrip(self):
        home, approval = self.offline_fixture()
        approval['units'].remove('gateway-health-watchdog.service')
        env = {'OFFLINE_WATCHDOG_LOAD_STATE': 'not-found'}
        result = self.offline_run(approval=approval, env=env)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertNotIn('stop gateway-health-watchdog.service', self.log.read_text())
        self.assertFalse(Path('/etc/systemd/system/gateway-health-watchdog.service.d').exists())
        self.assertEqual(0, self.offline_run('recover', env=env).returncode)
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_absent_watchdog_requires_not_found(self):
        home, approval = self.offline_fixture()
        approval['units'].remove('gateway-health-watchdog.service')
        for state in ('loaded', 'unknown'):
            with self.subTest(load_state=state):
                result = self.offline_run(approval=approval, env={'OFFLINE_WATCHDOG_LOAD_STATE': state})
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
        result = self.offline_run(approval=approval, env={'OFFLINE_WATCHDOG_LOAD_STATE': 'not-found',
                                                          'OFFLINE_WATCHDOG_DISCOVERED': '1'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_existing_watchdog_failures_still_refuse(self):
        home, approval = self.offline_fixture()
        result = self.offline_run(approval=approval, env={'FAIL_SYSTEMCTL_ACTION': 'stop'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('systemctl failed: stop', result.stdout)
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_existing_watchdog_unknown_active_refused(self):
        home, approval = self.offline_fixture()
        result = self.offline_run(approval=approval, env={'OFFLINE_WATCHDOG_ACTIVE_STATE': 'unknown'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unit not stopped: gateway-health-watchdog.service=unknown', result.stdout)
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())

    def offline_run(self, action='apply', approval=None, env=None, state_name='transaction'):
        if approval is not None:
            write(self.root / 'approval.json', json.dumps(approval))
        pin = hashlib.sha256((self.root / 'approval.json').read_bytes()).hexdigest()
        command = ['python3', str(REPO / 'deploy/offline-runtime-upgrade.py'), action,
                   '--approval-sha256', pin, '--state', str(self.root / state_name)]
        if action == 'apply':
            command += ['--approval', str(self.root / 'approval.json'), '--manifest', str(self.root / 'program-manifest.json'), '--payload', str(self.root / 'payload')]
        if action in ('observe', 'activate'):
            command += ['--ready', str(self.root / 'ready.json'), '--ready-sha256', hashlib.sha256((self.root / 'ready.json').read_bytes()).hexdigest()]
        result = subprocess.run(command, env={**self.env, 'OFFLINE_TEST': '1', **(env or {})},
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
        with (EVIDENCE / (self.id().split('.')[-1] + '.log')).open('a') as stream:
            stream.write('action=' + action + ' exit=' + str(result.returncode) + '\n' + result.stdout + '\n')
        return result

    def qt_offline_fixture(self):
        home, approval = self.offline_fixture()
        write(home / 'ky-ems/KY-EMS', 'old real-path qt\n')
        write(home / 'ky-ems/resources/keep.txt', 'keep resources\n')
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        qt = self.root / 'payload/programs/ky-ems/KY-EMS'
        qt.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile('/usr/bin/true', qt)
        manifest['components'].append({'kind': 'product', 'target': 'LocalDisplayQtEms',
            'archivePath': 'programs/ky-ems/KY-EMS', 'bytes': qt.stat().st_size,
            'sha256': hashlib.sha256(qt.read_bytes()).hexdigest()})
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        approval['installPaths'] = {c['target']: ('ky-ems/KY-EMS' if c['target'] == 'LocalDisplayQtEms' else
                                    'bin/' + c['target']) for c in manifest['components']}
        approval['installedRuntimeSha256']['ky-ems/KY-EMS'] = hashlib.sha256((home / 'ky-ems/KY-EMS').read_bytes()).hexdigest()
        return home, approval

    def a_implicit_monitor_fixture(self):
        home, approval = self.qt_offline_fixture()
        monitor_name = 'gateway_point_store_system_monitor'
        monitor = Path('/dev/shm') / monitor_name
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'create', monitor_name], check=True,
                       stdout=subprocess.PIPE)
        approval['segments'].append({'source': monitor_name, 'target': 'offline_target_1',
                                     'sha256': hashlib.sha256(monitor.read_bytes()).hexdigest()})
        default = Path('/dev/shm/gateway_point_store')
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'create', default.name], check=True,
                       stdout=subprocess.PIPE)
        approval['segments'].append({'source': default.name, 'target': 'offline_target_2',
                                     'sha256': hashlib.sha256(default.read_bytes()).hexdigest()})
        config = home / 'config/runtime/apps/compute.json'
        doc = json.loads(config.read_text())
        doc['computeEngine']['sharedMemoryNames'] = ['offline_source_0']
        doc['emsCluster']['enabled'] = False
        write(config, json.dumps(doc))
        approval['configSha256']['apps/compute.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
        write(home / 'bin/SystemMonitor', 'old monitor\n')
        product = self.root / 'payload/programs/bin/SystemMonitor'
        shutil.copyfile('/usr/bin/true', product)
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        manifest['components'].append({'kind': 'product', 'target': 'SystemMonitor',
                                       'archivePath': 'programs/bin/SystemMonitor', 'bytes': product.stat().st_size,
                                       'sha256': hashlib.sha256(product.read_bytes()).hexdigest()})
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        approval['installPaths']['SystemMonitor'] = 'bin/SystemMonitor'
        approval['installedRuntimeSha256']['bin/SystemMonitor'] = hashlib.sha256((home / 'bin/SystemMonitor').read_bytes()).hexdigest()
        approval['units'].append('system-monitor@monitor-service.service')
        approval['mode'] = 'standalone'
        approval['offlineLocal'] = dict(approval.pop('offlineVoters')['A'], nodeId=approval['nodeId'])
        approval.pop('membershipSha256')
        (home / 'data/cluster-membership.json').unlink()
        self.assertFalse(Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf').exists())
        return home, approval

    def a_joint_monitor_fixture(self):
        home, approval = self.a_implicit_monitor_fixture()
        approval['units'].append('qt-display-bridge.service')
        archive = ACCEPTANCE / 'evidence/raw/GW-20260809-002/helper-r4-20260924T102700Z/r3-candidate-cd6b529.recovered.tar.gz'
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        with tarfile.open(archive) as bundle:
            for target, member, path in (
                    ('LocalDisplayQtEms', 'programs/qt/KY-SCADA', self.root / 'payload/programs/ky-ems/KY-EMS'),
                    ('SystemMonitor', 'programs/bin/SystemMonitor', self.root / 'payload/programs/bin/SystemMonitor')):
                raw = bundle.extractfile(member).read()
                path.write_bytes(raw)
                path.chmod(0o755)
                component = next(c for c in manifest['components'] if c['target'] == target)
                component['bytes'] = len(raw)
                component['sha256'] = hashlib.sha256(raw).hexdigest()
        self.assertEqual('27dcffc5dfa538640ac4d249f2fea934495fe49a87910d0693c4cbeb0994d4b6',
                         next(c['sha256'] for c in manifest['components'] if c['target'] == 'LocalDisplayQtEms'))
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        envfile = home / 'config/runtime/qt-display.env'
        write(envfile, 'DISPLAY=:0\nXDG_RUNTIME_DIR=/run/ky-ems\n')
        approval['qtDisplayEnvSha256'] = hashlib.sha256(envfile.read_bytes()).hexdigest()
        approval['configSha256']['qt-display.env'] = approval['qtDisplayEnvSha256']
        write(home / 'bin/gateway-qt-run.sh', (REPO / 'deploy/gateway-qt-run.sh').read_text())
        Path('/etc/systemd/system').mkdir(parents=True, exist_ok=True)
        shutil.copyfile(REPO / 'deploy/ky-ems.service', Path('/etc/systemd/system/ky-ems.service'))
        shutil.copyfile(REPO / 'deploy/qt-display-bridge.service', Path('/etc/systemd/system/qt-display-bridge.service'))
        shutil.copyfile(REPO / 'deploy/system-monitor@.service', Path('/etc/systemd/system/system-monitor@.service'))
        scada = home / 'scada'
        release = scada / 'releases/fixture-release'
        write(release / 'runtime-map.json', '[]\n')
        (scada / 'current').symlink_to('releases/fixture-release')
        apps = home / 'config/runtime/apps'
        (apps / 'compute.json').unlink()
        device = home / 'config/runtime/devices/device_modbusRTU_2_readonly.json'
        write(device, json.dumps({'memoryStore': {'sharedMemoryName': 'offline_source_0'}}))
        app = apps / 'monitor-service.json'
        write(app, json.dumps({'deviceConfigFiles': [str(device)], 'mqtt': {'enabled': False},
            'systemMonitor': {'enabled': True, 'directMaintenance': {'enabled': False}},
            'cameraService': {'enabled': False, 'sharedMemoryName': ''},
            'mqttDriver': {'sharedMemoryName': 'offline_source_0', 'sharedMemoryNames': ['offline_source_0']},
            'localDisplay': {'sharedMemoryNames': ['offline_source_0'], 'scada': {
                'enabled': True, 'projectDirectory': str(scada / 'current'), 'autoReload': True}},
            'emsCluster': {'enabled': False, 'controlEnabled': False}}))
        write(apps / 'mqtt-service.json', json.dumps({'deviceConfigFiles': [str(device)],
            'emsCluster': {'enabled': False, 'controlEnabled': False}}))
        write(apps / 'camera-service.json', json.dumps({'deviceConfigFiles': [],
            'cameraService': {'enabled': False, 'sharedMemoryName': ''}}))
        config = home / 'config/runtime'
        approval['configSha256'] = {str(p.relative_to(config)): hashlib.sha256(p.read_bytes()).hexdigest()
                                    for p in config.rglob('*') if p.is_file()}
        return home, approval, envfile

    def scada_readonly_fixture(self, successor=False):
        if successor:
            home, _, approval, _ = self.recovered_handoff_fixture('A')
        else:
            home, approval, _ = self.a_joint_monitor_fixture()
        target = next(s['target'] for s in approval['segments'] if s['source'] == 'gateway_point_store_system_monitor')
        release = home / 'scada/releases/readonly-fixture'
        documents = {
            'manifest.json': {'schemaVersion': '2.0', 'projectId': 'monitor-fixture', 'projectName': 'Monitor',
                              'packageVersion': '1.0.0', 'entryScreen': 'overview', 'packageRole': 'project'},
            'topology.json': {'mode': 'integrated', 'scadaHost': 'edge', 'emsHost': 'edge',
                              'dataTransport': 'sharedMemory', 'offlinePolicy': 'continueLocal'},
            'nodes.json': [{'nodeId': 'monitor', 'machineCode': approval['nodeId'], 'displayName': 'Monitor', 'roles': []}],
            'tags.json': [{'nodeId': 'monitor', 'tagId': 'monitor.signal', 'access': 'read',
                           'dataType': 'float64', 'unit': '%', 'indexFallback': 0}],
            'runtime-map.json': [{'nodeId': 'monitor', 'tagId': 'monitor.signal', 'sharedMemoryName': target,
                                  'index': 920000005, 'writable': False, 'dataType': 'float64', 'unit': '%'}],
            'screens/overview.json': {'screenId': 'overview', 'title': 'Monitor', 'width': 800, 'height': 480,
                'widgets': [{'widgetId': 'signal', 'type': 'metricCard', 'title': 'Signal',
                    'geometry': {'x': 10, 'y': 20, 'width': 220, 'height': 90}, 'zIndex': 1, 'visible': True,
                    'bindings': [{'nodeId': 'monitor', 'tagId': 'monitor.signal', 'slot': 'value'}], 'properties': {}}]}}
        for name, document in documents.items():
            write(release / name, json.dumps(document))
        pins = lambda root: {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
                             for p in root.rglob('*') if p.is_file()}
        approval['scadaReadOnlyProject'] = {
            'oldTarget': 'releases/fixture-release', 'oldFilesSha256': pins(home / 'scada/releases/fixture-release'),
            'newTarget': 'releases/readonly-fixture', 'newFilesSha256': pins(release)}
        return home, approval, release

    def test_offline_scada_readonly_activation_recovery(self):
        home, approval, release = self.scada_readonly_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        original = app.read_bytes()
        self.activation_scripts(home, approval, absent_guard=True)
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('releases/readonly-fixture', os.readlink(home / 'scada/current'))
        self.assertIs(False, json.loads(app.read_text())['localDisplay']['scada']['autoReload'])
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'])
        result = self.offline_run('activate', env={'ACTIVATION_EMULATE_UNIT_LOAD': '1'})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(0, self.activation_guard('activated-unit', 'ky-ems.service').returncode)
        mapping = release / 'runtime-map.json'
        saved = mapping.read_bytes()
        mapping.write_bytes(saved + b' ')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'ky-ems.service').returncode)
        # Recovery restores the old binding, never overwrites changed candidate bytes.
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(saved + b' ', mapping.read_bytes())
        self.assertEqual('releases/fixture-release', os.readlink(home / 'scada/current'))
        self.assertEqual(original, app.read_bytes())
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_scada_readonly_unqualified_map_refused(self):
        home, approval, release = self.scada_readonly_fixture()
        mapping = release / 'runtime-map.json'
        original = json.loads(mapping.read_text())
        for key, value in [('sharedMemoryName', 'gateway_point_store'), ('writable', True), ('index', 1)]:
            changed = copy.deepcopy(original)
            changed[0][key] = value
            write(mapping, json.dumps(changed))
            approval['scadaReadOnlyProject']['newFilesSha256']['runtime-map.json'] = hashlib.sha256(mapping.read_bytes()).hexdigest()
            result = self.offline_run(approval=approval)
            self.assertNotEqual(0, result.returncode, result.stdout)
            self.assertFalse((self.root / 'transaction').exists())
            self.assertEqual('releases/fixture-release', os.readlink(home / 'scada/current'))
        write(mapping, '[]')
        approval['scadaReadOnlyProject']['newFilesSha256']['runtime-map.json'] = hashlib.sha256(mapping.read_bytes()).hexdigest()
        self.assertNotEqual(0, self.offline_run(approval=approval).returncode)

    def test_offline_scada_readonly_non_a_scope_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        approval['scadaReadOnlyProject'] = {}
        self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
        self.assertFalse((self.root / 'transaction').exists())

    def test_offline_scada_readonly_native_monitor_value(self):
        home, approval, release = self.scada_readonly_fixture()
        target = next(s['target'] for s in approval['segments'] if s['source'] == 'gateway_point_store_system_monitor')
        binary = Path(os.environ.get('GATEWAY_TEST_SCADA_BINARY', EVIDENCE / 'scada_runtime_test'))
        self.assertTrue(binary.is_file(), 'explicit native fixture build required; no mock fallback')
        command = [str(binary), '--readonly-monitor', str(release)]
        result = subprocess.run(command, env={**self.env, 'GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME': target},
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=20)
        write(EVIDENCE / (self.id().split('.')[-1] + '.log'),
              json.dumps({'command': command, 'binarySha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
                          'exit': result.returncode}) + '\n' + result.stdout)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('index=920000005 value=42 quality=1', result.stdout)

    def test_offline_scada_readonly_project_drift_and_shape_refused(self):
        home, approval, release = self.scada_readonly_fixture()
        cases = [('tags.json', lambda v: v[0].update(indexFallback=920000005)),
                 ('tags.json', lambda v: v[0].update(access='readWrite')),
                 ('nodes.json', lambda v: v[0].update(machineCode='foreign')),
                 ('screens/overview.json', lambda v: v['widgets'][0].update(type='button'))]
        for name, mutate in cases:
            path = release / name
            original = path.read_bytes()
            original_pin = approval['scadaReadOnlyProject']['newFilesSha256'][name]
            value = json.loads(original)
            mutate(value)
            write(path, json.dumps(value))
            approval['scadaReadOnlyProject']['newFilesSha256'][name] = hashlib.sha256(path.read_bytes()).hexdigest()
            result = self.offline_run(approval=approval)
            self.assertNotEqual(0, result.returncode, name + result.stdout)
            self.assertFalse((self.root / 'transaction').exists())
            path.write_bytes(original)
            approval['scadaReadOnlyProject']['newFilesSha256'][name] = original_pin
        for name in approval['scadaReadOnlyProject']['newFilesSha256']:
            path = release / name
            original = path.read_bytes()
            path.write_bytes(original + b' ')
            self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
            path.write_bytes(original)
        extra = release / 'permissions.json'
        write(extra, '{}')
        self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
        extra.unlink()
        (release / 'runtime-map.json').unlink()
        (release / 'runtime-map.json').symlink_to(self.root / 'missing')
        self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
        self.assertFalse((self.root / 'transaction').exists())
        self.assertEqual('releases/fixture-release', os.readlink(home / 'scada/current'))

    def scada_readonly_interrupted(self, after):
        home, approval, _ = self.scada_readonly_fixture()
        write(self.root / 'approval.json', json.dumps(approval))
        app = home / 'config/runtime/apps/monitor-service.json'
        original = app.read_bytes()
        spec = importlib.util.spec_from_file_location('scada_under_test', str(REPO / 'deploy/offline-runtime-upgrade.py'))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        args = argparse.Namespace(approval=self.root / 'approval.json',
            approval_sha256=hashlib.sha256((self.root / 'approval.json').read_bytes()).hexdigest(),
            manifest=self.root / 'program-manifest.json', payload=self.root / 'payload', state=self.root / 'transaction')
        original_replace = os.replace
        def interrupted(src, dst):
            if dst == str(home / 'scada/current'):
                if after:
                    original_replace(src, dst)
                raise OSError('injected SCADA current switch interruption')
            return original_replace(src, dst)
        with mock.patch.dict(os.environ, dict(self.env, OFFLINE_TEST='1')), mock.patch.object(os, 'replace', interrupted):
            with self.assertRaisesRegex(OSError, 'SCADA current switch interruption'):
                module.apply(args)
        write(EVIDENCE / (self.id().split('.')[-1] + '-interrupted-state.json'), (args.state / 'state.json').read_text())
        self.assertEqual('releases/readonly-fixture' if after else 'releases/fixture-release', os.readlink(home / 'scada/current'))
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('releases/fixture-release', os.readlink(home / 'scada/current'))
        self.assertEqual(original, app.read_bytes())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_scada_readonly_interrupted_before_switch(self):
        self.scada_readonly_interrupted(False)

    def test_offline_scada_readonly_interrupted_after_switch(self):
        self.scada_readonly_interrupted(True)

    def test_offline_scada_readonly_observe_and_binding_drift(self):
        home, approval, _ = self.scada_readonly_fixture()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertNotIn('start qt-display-bridge.service', self.log.read_text())
        current = home / 'scada/current'
        current.unlink()
        current.symlink_to('releases/foreign-project')
        before = self.log.read_text()
        refused = self.offline_run('recover')
        self.assertNotEqual(0, refused.returncode)
        self.assertIn('current drift', refused.stdout)
        self.assertEqual('releases/foreign-project', os.readlink(current))
        stops = self.log.read_text()[len(before):]
        self.assertIn('stop ', stops)
        self.assertIn('ky-ems.service', stops)
        # Restore only our deliberate fixture corruption, then exercise normal recovery.
        current.unlink()
        current.symlink_to('releases/readonly-fixture')
        old = home / 'scada/releases/fixture-release/runtime-map.json'
        old.write_bytes(b'[]\n ')
        refused = self.offline_run('recover')
        self.assertNotEqual(0, refused.returncode)
        self.assertIn('file pin changed', refused.stdout)
        self.assertEqual('releases/readonly-fixture', os.readlink(current))
        old.write_bytes(b'[]\n')
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual('releases/fixture-release', os.readlink(current))

    def test_offline_scada_readonly_recovered_a_successor(self):
        home, approval, _ = self.scada_readonly_fixture(successor=True)
        result = self.offline_run(approval=approval, state_name='transaction-next')
        self.assertEqual(0, result.returncode, result.stdout)
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'],
                              state_name='transaction-next')
        result = self.offline_run('activate', state_name='transaction-next', env={'ACTIVATION_EMULATE_UNIT_LOAD': '1'})
        write(EVIDENCE / (self.id().split('.')[-1] + '-systemctl.log'), self.log.read_text())
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('releases/readonly-fixture', os.readlink(home / 'scada/current'))
        self.assertEqual(0, self.offline_run('recover', state_name='transaction-next').returncode)
        self.assertEqual('releases/fixture-release', os.readlink(home / 'scada/current'))
        self.assertFalse((home / 'bin/runtime-upgrade-guard.py').exists())

    def test_offline_a_joint_binding_apply_recover(self):
        home, approval, envfile = self.a_joint_monitor_fixture()
        before = envfile.read_bytes()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        target = next(s['target'] for s in approval['segments'] if s['source'] == 'gateway_point_store_system_monitor')
        self.assertIn(('GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=' + target).encode(), envfile.read_bytes())
        dropin = Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf')
        self.assertEqual(('[Service]\nEnvironment=GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=' + target + '\n').encode(), dropin.read_bytes())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(before, envfile.read_bytes())
        self.assertFalse(dropin.exists())

    def test_offline_a_joint_approved_inbound_disable_roundtrip(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source['mqtt']['enabled'] = True
        source['systemMonitor']['directMaintenance']['enabled'] = True
        original = json.dumps(source).encode()
        app.write_bytes(original)
        app.chmod(0o640)
        original_mode = stat.S_IMODE(app.stat().st_mode)
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(original).hexdigest()
        approval['aInboundDisableSourceSha256'] = approval['configSha256']['apps/monitor-service.json']
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        switched = json.loads(app.read_text())
        self.assertIs(False, switched['mqtt']['enabled'])
        self.assertIs(False, switched['systemMonitor']['directMaintenance']['enabled'])
        self.assertEqual(source['deviceConfigFiles'], switched['deviceConfigFiles'])
        self.assertEqual(source['cameraService'], switched['cameraService'])
        self.assertEqual(source['localDisplay']['scada'], switched['localDisplay']['scada'])
        self.assertEqual(source['emsCluster'], switched['emsCluster'])
        self.assertEqual(source['mqttDriver']['sharedMemoryName'].replace('offline_source_0', 'offline_target_0'),
                         switched['mqttDriver']['sharedMemoryName'])
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertEqual(0, self.offline_run('observe').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, app.read_bytes())
        self.assertEqual(original_mode, stat.S_IMODE(app.stat().st_mode))

    def test_offline_a_joint_absent_camera_default_observe(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source.pop('cameraService')
        source['mqtt']['enabled'] = True
        source['systemMonitor']['directMaintenance']['enabled'] = True
        original = json.dumps(source).encode()
        app.write_bytes(original)
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(original).hexdigest()
        approval['aInboundDisableSourceSha256'] = approval['configSha256']['apps/monitor-service.json']
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.assertNotIn('cameraService', json.loads(app.read_text()))
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, app.read_bytes())

    def a_camera_device_list_case(self, value, present, accepted):
        home, approval, _ = self.a_joint_monitor_fixture()
        camera = home / 'config/runtime/apps/camera-service.json'
        document = json.loads(camera.read_text())
        if present:
            document['deviceConfigFiles'] = value
        else:
            del document['deviceConfigFiles']
        write(camera, json.dumps(document))
        approval['configSha256']['apps/camera-service.json'] = hashlib.sha256(camera.read_bytes()).hexdigest()
        applied = self.offline_run(approval=approval)
        self.assertEqual(0, applied.returncode, applied.stdout)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        observed = self.offline_run('observe')
        if accepted:
            self.assertEqual(0, observed.returncode, observed.stdout)
        else:
            self.assertNotEqual(0, observed.returncode, observed.stdout)
            self.assertIn('A joint monitor loader or disabled camera shape changed', observed.stdout)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_camera_device_list_absent(self):
        self.a_camera_device_list_case(None, False, True)

    def test_offline_a_camera_device_list_null(self):
        self.a_camera_device_list_case(None, True, True)

    def test_offline_a_camera_device_list_nonempty_refused(self):
        self.a_camera_device_list_case(['/opt/modbus-gateway/config/runtime/devices/unknown.json'], True, False)

    def test_offline_a_camera_device_list_wrong_type_refused(self):
        self.a_camera_device_list_case('not-an-array', True, False)

    def test_offline_non_a_inbound_disable_pin_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        approval['aInboundDisableSourceSha256'] = approval['configSha256']['apps/monitor-service.json']
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('requires A joint binding', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_inbound_null_refused(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source['systemMonitor']['directMaintenance']['enabled'] = None
        write(app, json.dumps(source))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('source shape changed', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_inbound_disable_requires_source_pin(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source['mqtt']['enabled'] = True
        source['systemMonitor']['directMaintenance']['enabled'] = True
        write(app, json.dumps(source))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('A inbound maintenance disable approval', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_inbound_disable_rejects_wrong_pin_or_partial_source(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source['mqtt']['enabled'] = True
        source['systemMonitor']['directMaintenance']['enabled'] = True
        write(app, json.dumps(source))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        approval['aInboundDisableSourceSha256'] = '0' * 64
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_inbound_disable_rejects_partial_source(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source['mqtt']['enabled'] = True
        write(app, json.dumps(source))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        approval['aInboundDisableSourceSha256'] = approval['configSha256']['apps/monitor-service.json']
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('source shape changed', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_partial_switch_recover(self):
        home, approval, envfile = self.a_joint_monitor_fixture()
        before = envfile.read_bytes()
        binary = home / 'bin/MqttDriver'
        subprocess.run(['mount', '--bind', str(binary), str(binary)], check=True)
        try:
            result = self.offline_run(approval=approval)
            self.assertNotEqual(0, result.returncode, result.stdout)
            dropin = Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf')
            self.assertTrue(dropin.exists())
        finally:
            subprocess.run(['umount', str(binary)], check=True)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(before, envfile.read_bytes())
        self.assertFalse(dropin.exists())

    def test_offline_a_joint_rejects_changed_env_before_apply(self):
        home, approval, envfile = self.a_joint_monitor_fixture()
        envfile.write_bytes(envfile.read_bytes() + b'GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=foreign\n')
        approval['qtDisplayEnvSha256'] = hashlib.sha256(envfile.read_bytes()).hexdigest()
        approval['configSha256']['qt-display.env'] = approval['qtDisplayEnvSha256']
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('Qt monitor environment', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_joint_monitor_only_observe(self):
        home, approval, envfile = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('start system-monitor@monitor-service.service', self.log.read_text())
        self.assertNotIn('start ky-ems.service', self.log.read_text())
        self.assertNotIn('start qt-display-bridge.service', self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertNotIn(b'GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME', envfile.read_bytes())

    def test_offline_a_joint_qt_start_and_nonempty_map_refused(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['ky-ems.service', 'system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertNotEqual(0, self.offline_run('observe').returncode)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        mapping = home / 'scada/releases/fixture-release/runtime-map.json'
        write(mapping, '[{"sharedMemoryName":"offline_target_1"}]\n')
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('SCADA runtime map is not empty', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_a_joint_monitor_qt_observe_and_recover(self):
        home, approval, envfile = self.a_joint_monitor_fixture()
        original = envfile.read_bytes()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        lines = self.log.read_text().splitlines()
        self.assertLess(lines.index('start system-monitor@monitor-service.service'), lines.index('start ky-ems.service'))
        self.assertNotIn('start qt-display-bridge.service', lines)
        for unit in ready['startUnits']:
            self.assertTrue((Path('/etc/systemd/system') / (unit + '.d') / '90-offline-fixture-offline.conf').exists())
        self.assertTrue(Path('/etc/systemd/system/qt-display-bridge.service.d/90-offline-fixture-offline.conf').exists())
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertEqual('OBSERVING_CONTROL_DISABLED', state['phase'])
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, envfile.read_bytes())

    def test_offline_a_joint_qt_start_failure_refences_and_stops_both(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'FAIL_QT_START': '1'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('systemctl failed: start ky-ems.service', result.stdout)
        lines = self.log.read_text().splitlines()
        self.assertIn('stop system-monitor@monitor-service.service ky-ems.service qt-display-bridge.service', lines)
        for unit in ready['startUnits']:
            self.assertTrue((Path('/etc/systemd/system') / (unit + '.d') / '90-offline-fixture-offline.conf').exists())
        self.assertEqual('FAILED_OBSERVER_START', json.loads((self.root / 'transaction/state.json').read_text())['phase'])
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_joint_bridge_unexpected_start_refused(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'BRIDGE_STARTS_WITH_QT': '1'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('bridge must remain pinned, fenced and stopped', result.stdout)
        self.assertIn('stop system-monitor@monitor-service.service ky-ems.service qt-display-bridge.service',
                      self.log.read_text().splitlines())
        self.assertFalse((self.root / 'qt-started').exists())
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_joint_qt_requires_existing_graphical_target(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'GRAPHICAL_TARGET_STATE': 'inactive'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('already active graphical target', result.stdout)
        self.assertNotIn('start ky-ems.service', self.log.read_text().splitlines())
        self.assertEqual('UPGRADED_STOPPED', json.loads((self.root / 'transaction/state.json').read_text())['phase'])
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_joint_qt_requires_skipped_bridge_condition(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service', 'ky-ems.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe', env={'BRIDGE_CONDITION_RESULT': 'yes'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('bridge inhibition condition did not skip', result.stdout)
        self.assertIn('stop system-monitor@monitor-service.service ky-ems.service qt-display-bridge.service',
                      self.log.read_text().splitlines())
        self.assertEqual(0, self.offline_run('recover').returncode)

    def a_joint_inbound_gate_case(self, section, key, value):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        doc = json.loads(app.read_text())
        if section == 'mqtt':
            doc['mqtt'][key] = value
        else:
            doc['systemMonitor']['directMaintenance'][key] = value
        write(app, json.dumps(doc))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('A inbound maintenance source shape changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_a_joint_mqtt_inbound_refused(self):
        self.a_joint_inbound_gate_case('mqtt', 'enabled', True)

    def test_offline_a_joint_direct_maintenance_refused(self):
        self.a_joint_inbound_gate_case('directMaintenance', 'enabled', True)

    def test_offline_a_joint_legacy_direct_maintenance_ambiguity_refused(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/monitor-service.json'
        doc = json.loads(app.read_text())
        del doc['systemMonitor']['directMaintenance']
        doc['systemMonitor']['listenPort'] = 9443
        write(app, json.dumps(doc))
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('A inbound maintenance source shape changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_a_joint_sibling_camera_enabled_refused(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        app = home / 'config/runtime/apps/mqtt-service.json'
        doc = json.loads(app.read_text())
        doc['cameraService'] = {'enabled': True, 'sharedMemoryName': 'offline_source_0'}
        write(app, json.dumps(doc))
        approval['configSha256']['apps/mqtt-service.json'] = hashlib.sha256(app.read_bytes()).hexdigest()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('A joint monitor loader or disabled camera shape changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_real_qt_path_roundtrip(self):
        home, approval = self.qt_offline_fixture()
        original = (home / 'ky-ems/KY-EMS').read_bytes()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(Path('/usr/bin/true').read_bytes(), (home / 'ky-ems/KY-EMS').read_bytes())
        self.assertFalse((home / 'bin/KY-EMS').exists())
        self.assertFalse((home / 'bin/LocalDisplayQtEms').exists())
        self.offline_ready(approval)
        self.assertEqual(0, self.offline_run('observe').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, (home / 'ky-ems/KY-EMS').read_bytes())
        self.assertEqual('keep resources\n', (home / 'ky-ems/resources/keep.txt').read_text())

    def standalone_fixture(self):
        home, approval = self.offline_fixture(('create', 'create'))
        (home / 'config/runtime/apps/compute.json').unlink()
        provenance = {}
        for source in sorted((REPO / 'config/runtime/apps').glob('*.json')):
            raw = source.read_bytes()
            write(home / 'config/runtime/apps' / source.name, raw.decode('utf-8'))
            provenance[str(source.relative_to(REPO))] = hashlib.sha256(raw).hexdigest()
        # Complete repository non-cluster apps are representative, not live A/B config.
        Path('/dev/shm/offline_source_0').rename('/dev/shm/gateway_point_store')
        approval['segments'][0]['source'] = 'gateway_point_store'
        Path('/dev/shm/offline_source_1').rename('/dev/shm/gateway_point_store_agc_avc')
        approval['segments'][1]['source'] = 'gateway_point_store_agc_avc'
        approval['mode'] = 'standalone'
        approval['offlineLocal'] = dict(approval.pop('offlineVoters')['A'], nodeId=approval['nodeId'])
        approval.pop('membershipSha256')
        (home / 'data/cluster-membership.json').unlink()
        config = home / 'config/runtime'
        approval['configSha256'] = {str(p.relative_to(config)): hashlib.sha256(p.read_bytes()).hexdigest()
                                   for p in config.rglob('*') if p.is_file()}
        write(EVIDENCE / 'standalone-fixture-provenance.json', json.dumps({
            'scope': 'complete repository noncluster app examples; not full live A/B configuration',
            'sources': provenance, 'rosterFabricated': False}, indent=2) + '\n')
        return home, approval

    def test_offline_standalone_full_app_roundtrip(self):
        home, approval = self.standalone_fixture()
        before = {str(p.relative_to(home)): p.read_bytes() for p in (home / 'config/runtime').rglob('*') if p.is_file()}
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertFalse((home / 'data/cluster-membership.json').exists())
        self.offline_ready(approval)
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(before, {str(p.relative_to(home)): p.read_bytes() for p in (home / 'config/runtime').rglob('*') if p.is_file()})
        self.assertFalse((home / 'data/cluster-membership.json').exists())
        self.assertNotIn('start ems-cluster@', self.log.read_text())

    def test_offline_program_paths_reject_unsafe_or_uncovered(self):
        home, approval = self.qt_offline_fixture()
        for path in ('/tmp/KY-EMS', '../KY-EMS', 'ky-ems/../bin/KY-EMS', 'ky-ems//KY-EMS',
                     'bin/MqttDriver', 'data/KY-EMS'):
            broken = copy.deepcopy(approval)
            broken['installPaths']['LocalDisplayQtEms'] = path
            with self.subTest(path=path):
                result = self.offline_run(approval=broken)
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
        broken = copy.deepcopy(approval)
        broken['installedRuntimeSha256']['ky-ems/KY-EMS'] = '0' * 64
        self.assertNotEqual(0, self.offline_run(approval=broken).returncode)
        broken = copy.deepcopy(approval)
        del broken['installedRuntimeSha256']['ky-ems/KY-EMS']
        self.assertNotEqual(0, self.offline_run(approval=broken).returncode)
        hidden = home / 'ky-ems/resources/unapproved-runtime'
        shutil.copyfile('/usr/bin/true', hidden)
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('installed runtime absent', result.stdout)
        hidden.unlink()
        link = home / 'ky-ems/resources/link'
        link.symlink_to(home / 'ky-ems/KY-EMS')
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('symlink', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_program_duplicate_destinations_refused(self):
        home, approval = self.qt_offline_fixture()
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        duplicate = copy.deepcopy(manifest['components'][-1])
        duplicate['target'] = 'KY-EMS'
        manifest['components'].append(duplicate)
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        approval['installPaths']['KY-EMS'] = 'ky-ems/KY-EMS'
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('duplicate program destination', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_observe_rejects_added_runtime_path(self):
        home, approval = self.qt_offline_fixture()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.offline_ready(approval)
        extra = home / 'ky-ems/resources/extra-elf'
        shutil.copyfile('/usr/bin/true', extra)
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('installed runtime absent', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_standalone_requires_explicit_mode_and_local_evidence(self):
        home, approval = self.standalone_fixture()
        cases = []
        for field, value in (('mode', None), ('mode', 'fixed-voter'), ('mode', 'other'),
                             ('schemaVersion', 'offline-shm11-1'), ('offlineLocal', {}),
                             ('offlineVoters', {}), ('membershipSha256', 'a' * 64)):
            broken = copy.deepcopy(approval)
            if value is None:
                broken.pop(field)
            else:
                broken[field] = value
            cases.append(broken)
        for field in ('controlDisabled', 'participantsStopped', 'restartInhibited'):
            broken = copy.deepcopy(approval)
            broken['offlineLocal'][field] = False
            cases.append(broken)
        broken = copy.deepcopy(approval)
        broken['offlineLocal']['nodeId'] = 'FOREIGN'
        cases.append(broken)
        for broken in cases:
            with self.subTest(approval=broken):
                self.assertNotEqual(0, self.offline_run(approval=broken).returncode)
                self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
        config = home / 'config/runtime/apps/monitor-service.json'
        original = json.loads(config.read_text())
        for enabled in (True, 'true', 1):
            changed = copy.deepcopy(original)
            changed['emsCluster'] = {'enabled': enabled, 'controlEnabled': False}
            write(config, json.dumps(changed))
            approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
            self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
            self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_standalone_observe_rejects_cluster_and_physical(self):
        home, approval = self.standalone_fixture()
        approval['units'].extend(['ems-cluster@fixture.service', 'modbus-rtu@fixture.service'])
        write(home / 'data/cluster-membership.json', 'preserved disabled historical roster\n')
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        for unit in ('ems-cluster@fixture.service', 'modbus-rtu@fixture.service'):
            ready = self.offline_ready(approval)
            ready['startUnits'] = [unit]
            write(self.root / 'ready.json', json.dumps(ready))
            result = self.offline_run('observe')
            self.assertNotEqual(0, result.returncode, result.stdout)
            self.assertIn('physical participants remain inhibited', result.stdout)
        ready = self.offline_ready(approval)
        ready['mode'] = 'fixed-voter'
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertNotEqual(0, self.offline_run('observe').returncode)
        ready = self.offline_ready(approval)
        ready['local']['stateSha256'] = 'a' * 64
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertNotEqual(0, self.offline_run('observe').returncode)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual('preserved disabled historical roster\n', (home / 'data/cluster-membership.json').read_text())

    def test_offline_standalone_disabled_absent_ems_roundtrip(self):
        home, approval = self.standalone_fixture()
        config = home / 'config/runtime/apps/mqtt-service.json'
        document = json.loads(config.read_text())
        document['emsCluster'] = {'enabled': False, 'controlEnabled': False,
                                  'virtualSharedMemoryName': 'ems_cluster_store'}
        write(config, json.dumps(document))
        approval['configSha256']['apps/mqtt-service.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
        self.assertFalse(Path('/dev/shm/ems_cluster_store').exists())
        self.assertNotIn('ems_cluster_store', {item['source'] for item in approval['segments']})
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertFalse(Path('/dev/shm/ems_cluster_store').exists())
        self.assertEqual('ems_cluster_store', json.loads(config.read_text())['emsCluster']['virtualSharedMemoryName'])
        self.assertFalse((home / 'data/cluster-membership.json').exists())
        self.offline_ready(approval)
        self.assertEqual(0, self.offline_run('observe').returncode)
        self.assertNotIn('ems-cluster', self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertFalse(Path('/dev/shm/ems_cluster_store').exists())

    def test_offline_unreferenced_default_stopped_only(self):
        home, approval = self.offline_fixture(('create', 'create'))
        Path('/dev/shm/offline_source_0').rename('/dev/shm/gateway_point_store')
        approval['segments'][0]['source'] = 'gateway_point_store'
        config = home / 'config/runtime/apps/compute.json'
        document = json.loads(config.read_text())
        only_referenced = approval['segments'][1]['source']
        document['computeEngine']['sharedMemoryNames'] = [only_referenced]
        document['computeEngine']['outputDefaultSharedMemoryName'] = only_referenced
        document['emsCluster']['virtualSharedMemoryName'] = only_referenced
        write(config, json.dumps(document))
        approval['configSha256']['apps/compute.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertEqual('UPGRADED_STOPPED', state['phase'])
        self.assertEqual(approval['segments'][0]['sha256'],
                         hashlib.sha256(Path('/dev/shm/gateway_point_store').read_bytes()).hexdigest())
        self.assertEqual(10, struct.unpack('<II', Path('/dev/shm/gateway_point_store').read_bytes()[:8])[1])
        self.assertTrue((self.root / 'transaction/gateway_point_store.v10.bak').is_file())
        self.assertTrue(Path('/dev/shm/offline_target_0').is_file())
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'verify', 'offline_target_0'], check=True)
        self.offline_ready(approval)
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unreferenced default SHM', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_implicit_monitor_stopped_only(self):
        home, approval = self.a_implicit_monitor_fixture()
        monitor = Path('/dev/shm/gateway_point_store_system_monitor')
        old = hashlib.sha256(monitor.read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertIs(True, state['implicitMonitorShmUnqualified'])
        self.assertEqual(old, hashlib.sha256(monitor.read_bytes()).hexdigest())
        self.assertTrue((self.root / 'transaction/gateway_point_store_system_monitor.v10.bak').is_file())
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'verify', 'offline_target_1'], check=True)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        observed = self.offline_run('observe')
        self.assertNotEqual(0, observed.returncode, observed.stdout)
        self.assertIn('implicit SystemMonitor SHM', observed.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(old, hashlib.sha256(monitor.read_bytes()).hexdigest())
        self.assertFalse(Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf').exists())

    def test_offline_a_implicit_monitor_omission_rejected(self):
        home, approval = self.a_implicit_monitor_fixture()
        approval['segments'] = [segment for segment in approval['segments']
                                if segment['source'] != 'gateway_point_store_system_monitor']
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('uncovered implicit SystemMonitor SHM', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_implicit_monitor_unknown_dropin_rejected(self):
        home, approval = self.a_implicit_monitor_fixture()
        dropin = Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf')
        write(dropin, '[Service]\nEnvironment=GATEWAY_SYSTEM_MONITOR_SHARED_MEMORY_NAME=unknown\n')
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unbound implicit SystemMonitor SHM', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_implicit_monitor_dangling_dropin_rejected(self):
        home, approval = self.a_implicit_monitor_fixture()
        dropin = Path('/etc/systemd/system/system-monitor@monitor-service.service.d/998-shm.conf')
        dropin.parent.mkdir(parents=True)
        dropin.symlink_to('/etc/systemd/system/missing-monitor-binding.conf')
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('unbound implicit SystemMonitor SHM', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_implicit_monitor_dangling_alias_rejected(self):
        home, approval = self.a_implicit_monitor_fixture()
        monitor = Path('/dev/shm/gateway_point_store_system_monitor')
        monitor.unlink()
        monitor.symlink_to('/dev/shm/missing-monitor-store')
        approval['segments'] = [segment for segment in approval['segments'] if segment['source'] != monitor.name]
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('uncovered implicit SystemMonitor SHM', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_a_implicit_monitor_appears_during_stop_rejected(self):
        home, approval = self.a_implicit_monitor_fixture()
        monitor = Path('/dev/shm/gateway_point_store_system_monitor')
        monitor.unlink()
        approval['segments'] = [segment for segment in approval['segments'] if segment['source'] != monitor.name]
        result = self.offline_run(approval=approval, env={'CREATE_MONITOR_SHM_ON_STOP': '1'})
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('uncovered implicit SystemMonitor SHM', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_arbitrary_extra_segment_rejected(self):
        home, approval = self.offline_fixture()
        approval['segments'].append({'source': 'offline_unreferenced_extra',
                                     'target': 'offline_extra_target', 'sha256': 'a' * 64})
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn('all SHM references must be explicit and covered exactly', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_standalone_ems_reference_boundaries(self):
        home, approval = self.standalone_fixture()
        config = home / 'config/runtime/apps/mqtt-service.json'
        original = json.loads(config.read_text())
        for enabled, extra, expected in ((True, False, 'standalone cannot bypass'),
                                         ('false', False, 'ambiguous EMS'),
                                         (None, False, 'all SHM references'),
                                         (False, True, 'all SHM references')):
            with self.subTest(enabled=enabled, other_reader=extra):
                document = copy.deepcopy(original)
                cluster = {'controlEnabled': False, 'virtualSharedMemoryName': 'ems_cluster_store'}
                if enabled is not None:
                    cluster['enabled'] = enabled
                document['emsCluster'] = cluster
                if extra:
                    document['mqttDriver']['sharedMemoryNames'].append('ems_cluster_store')
                write(config, json.dumps(document))
                approval['configSha256']['apps/mqtt-service.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
                result = self.offline_run(approval=approval)
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertIn(expected, result.stdout)
                self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
                self.assertFalse(Path('/dev/shm/ems_cluster_store').exists())

    def test_startup_guard_disabled_ems_reference_scope(self):
        home = self.root / 'gateway'
        config = home / 'config/runtime/apps/mqtt-service.json'
        segment = Path('/dev/shm/ems_cluster_store')
        segment.write_bytes(struct.pack('<II', 0x4d505354, 10))
        document = {'emsCluster': {'enabled': False, 'virtualSharedMemoryName': 'ems_cluster_store'},
                    'cameraService': {'sharedMemoryName': ''}}
        command = ['python3', '-B', str(REPO / 'deploy/runtime-upgrade-guard.py'), 'startup', str(home)]
        def startup():
            write(config, json.dumps(document))
            return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, timeout=10)
        self.assertEqual(0, startup().returncode)
        document['emsCluster']['enabled'] = True
        self.assertIn('point-store ABI mismatch', startup().stdout)
        document['emsCluster']['enabled'] = False
        document['mqttDriver'] = {'enabled': True, 'sharedMemoryName': 'ems_cluster_store'}
        self.assertIn('point-store ABI mismatch', startup().stdout)
        del document['mqttDriver']
        document['cameraService']['sharedMemoryName'] = 'ems_cluster_store'
        self.assertIn('point-store ABI mismatch', startup().stdout)

    def test_offline_upgrade_actual_cli_and_stopped_recovery(self):
        home, approval = self.offline_fixture()
        originals = {str(p): p.read_bytes() for p in (home / 'config').rglob('*') if p.is_file()}
        data = {str(p): p.read_bytes() for p in (home / 'data').iterdir()}
        result = self.offline_run()
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('UPGRADED_STOPPED', result.stdout)
        target = Path('/dev/shm/offline_target_0')
        target_sha = hashlib.sha256(target.read_bytes()).hexdigest()
        subprocess.run([str(EVIDENCE / 'offline-upgrade-fixture'), 'verify', 'offline_target_0'], check=True)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        write(EVIDENCE / 'fixture-upgraded-state.json', json.dumps(state, indent=2) + '\n')
        self.assertEqual(target_sha, state['segments'][0]['targetSha256'])
        self.assertEqual(approval['segments'][0]['sha256'], hashlib.sha256(Path('/dev/shm/offline_source_0').read_bytes()).hexdigest())
        self.assertIn('offline_target_0', (home / 'config/runtime/apps/compute.json').read_text())
        self.assertNotIn('offline_source_0', (home / 'config/runtime/apps/compute.json').read_text())
        self.assertNotEqual(b'old compute\n', (home / 'bin/ComputeEngine').read_bytes())
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertNotIn('unmask', self.log.read_text())
        self.assertNotIn('disable ', self.log.read_text())
        blocked = self.run_script('gateway-services.sh', ['start'])
        self.assertNotEqual(0, blocked.returncode)
        self.assertIn('persistent offline upgrade fence', blocked.stdout)
        write(home / 'data/control-dedup.sqlite', 'newer durable state after upgrade\n')
        data[str(home / 'data/control-dedup.sqlite')] = b'newer durable state after upgrade\n'
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('RECOVERED_STOPPED', result.stdout)
        self.assertEqual(b'old compute\n', (home / 'bin/ComputeEngine').read_bytes())
        for name, value in {**originals, **data}.items():
            self.assertEqual(value, Path(name).read_bytes(), name)
        self.assertEqual(target_sha, hashlib.sha256(target.read_bytes()).hexdigest())
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        write(EVIDENCE / 'fixture-recovered-state.json', (self.root / 'transaction/state.json').read_text())

    def test_offline_upgrade_pending_owner_and_partial_migration_refused(self):
        home, approval = self.offline_fixture(('create', 'pending'))
        result = self.offline_run()
        self.assertNotEqual(0, result.returncode)
        self.assertIn('migration refused/failed', result.stdout)
        self.assertTrue(Path('/dev/shm/offline_target_0').exists())
        self.assertFalse(Path('/dev/shm/offline_target_1').exists())
        self.assertEqual('old compute\n', (home / 'bin/ComputeEngine').read_text())
        self.assertIn('offline_source_0', (home / 'config/runtime/apps/compute.json').read_text())
        for segment in approval['segments']:
            self.assertEqual(segment['sha256'], hashlib.sha256((Path('/dev/shm') / segment['source']).read_bytes()).hexdigest())
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)

    def test_offline_upgrade_owner_refused(self):
        home, _ = self.offline_fixture(('owner',))
        result = self.offline_run()
        self.assertNotEqual(0, result.returncode)
        self.assertIn('migration refused/failed', result.stdout)
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        self.assertFalse(Path('/dev/shm/offline_target_0').exists())

    def test_offline_upgrade_live_mapping_refused(self):
        home, _ = self.offline_fixture()
        child = subprocess.Popen(['python3', '-c', "import mmap,sys,time; f=open('/dev/shm/offline_source_0','r+b'); m=mmap.mmap(f.fileno(),0); print('mapped',flush=True); sys.stdin.read()"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual('mapped\n', child.stdout.readline())
            result = self.offline_run()
            self.assertNotEqual(0, result.returncode)
            self.assertIn('migration refused/failed', result.stdout)
            self.assertFalse(Path('/dev/shm/offline_target_0').exists())
        finally:
            child.communicate('', timeout=5)
        self.assertEqual('old compute\n', (home / 'bin/ComputeEngine').read_text())

    def test_offline_upgrade_external_pins_and_full_voters_required(self):
        home, approval = self.offline_fixture()
        del approval['offlineVoters']['B']
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('all fixed voters', result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
        write(self.root / 'payload/programs/bin/ComputeEngine', 'tampered\n')
        result = self.offline_run()
        self.assertNotEqual(0, result.returncode)
        self.assertIn('component hash/size mismatch', result.stdout)
        self.assertNotIn('\nstop ', '\n' + self.log.read_text())

    def test_offline_upgrade_partial_file_switch_recovers_stopped(self):
        home, _ = self.offline_fixture()
        target = home / 'bin/MqttDriver'
        subprocess.run(['mount', '--bind', str(target), str(target)], check=True)
        try:
            result = self.offline_run()
            self.assertNotEqual(0, result.returncode)
            self.assertNotEqual('old compute\n'.encode(), (home / 'bin/ComputeEngine').read_bytes())
            self.assertEqual('old mqtt\n', target.read_text())
        finally:
            subprocess.run(['umount', str(target)], check=True)
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('old compute\n', (home / 'bin/ComputeEngine').read_text())
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_upgrade_stop_failure_changes_no_runtime(self):
        home, _ = self.offline_fixture()
        result = self.offline_run(env={'FAIL_SYSTEMCTL_ACTION': 'stop'})
        self.assertNotEqual(0, result.returncode)
        self.assertEqual('old compute\n', (home / 'bin/ComputeEngine').read_text())
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        self.assertFalse(Path('/dev/shm/offline_target_0').exists())

    def offline_ready(self, approval, state_name='transaction'):
        state_pin = hashlib.sha256((self.root / state_name / 'state.json').read_bytes()).hexdigest()
        ready = {'schemaVersion': 'offline-shm11-observe-2', 'mode': approval['mode'], 'controlEnabled': False,
                 'transactionId': approval['transactionId'], 'expiresAtUnix': int(time.time()) + 300,
                 'approvalSha256': hashlib.sha256((self.root / 'approval.json').read_bytes()).hexdigest(),
                 'programManifestSha256': approval['programManifestSha256'], 'stateSha256': state_pin,
                 'startUnits': ['compute-engine@fixture.service'],
                 'voters': {n: {'phase': 'UPGRADED_STOPPED', 'controlEnabled': False,
                                'programManifestSha256': approval['programManifestSha256'], 'stateSha256': state_pin} for n in ('A', 'B')}}
        if approval['mode'] == 'standalone':
            ready['local'] = dict(ready.pop('voters')['A'], nodeId=approval['nodeId'])
        write(self.root / 'ready.json', json.dumps(ready))
        return ready

    def activation_ready(self, approval, readers, state_name='transaction'):
        ready = self.offline_ready(approval, state_name)
        ready['schemaVersion'] = 'offline-shm11-activate-1'
        ready['startUnits'] = readers
        write(self.root / 'ready.json', json.dumps(ready))
        return ready

    def activation_scripts(self, home, approval, watchdog=True, absent_guard=False):
        approval['activationStartupScripts'] = {}
        for name in ('runtime-upgrade-guard.py', 'gateway-services.sh'):
            path = home / 'bin' / name
            if not (absent_guard and name == 'runtime-upgrade-guard.py'):
                write(path, '#!/bin/sh\necho old-startup-fixture\n')
                path.chmod(0o755)
            approval['activationStartupScripts'][name] = {
                'oldSha256': hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else None,
                'newSha256': hashlib.sha256((REPO / 'deploy' / name).read_bytes()).hexdigest(),
                'mode': 0o755}
        if watchdog:
            shutil.copyfile(REPO / 'deploy/gateway-health-watchdog.sh', home / 'bin/gateway-health-watchdog.sh')
        for name in (('gateway-services.service', 'gateway-health-watchdog.service') if watchdog else ('gateway-services.service',)):
            shutil.copyfile(REPO / 'deploy' / name, Path('/etc/systemd/system') / name)

    def recovered_handoff_fixture(self, profile):
        home, old, _ = (self.a_joint_monitor_fixture() if profile == 'A' else self.b_implicit_default_fixture())
        self.activation_scripts(home, old, absent_guard=True)
        pins = old.pop('activationStartupScripts')
        self.assertEqual(0, self.offline_run(approval=old).returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        old_dir = self.root / 'transaction'
        sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
        receipt = {'schemaVersion': 'offline-shm11-recovered-1', 'phase': 'RECOVERED_STOPPED',
                   'transactionId': old['transactionId'], 'nodeId': old['nodeId'],
                   'gatewayHome': str(home), 'controlEnabled': False,
                   'stateSha256': sha(old_dir / 'state.json'), 'approvalSha256': sha(old_dir / 'approval.json'),
                   'retainedTargetsSha256': {s['target']: sha(Path('/dev/shm') / s['target']) for s in old['segments']}}
        receipt_path = self.root / 'recovery-receipt.json'
        write(receipt_path, json.dumps(receipt))
        new = copy.deepcopy(old)
        new['transactionId'] = 'fixture-next'
        for i, segment in enumerate(new['segments']):
            segment['target'] = 'next_target_' + str(i)
        new['activationStartupScripts'] = pins
        new['recoveredFrom'] = {'stateDir': str(old_dir), 'stateSha256': receipt['stateSha256'],
                                'approvalSha256': receipt['approvalSha256'],
                                'receiptPath': str(receipt_path), 'receiptSha256': sha(receipt_path)}
        self.assertFalse((home / 'bin/runtime-upgrade-guard.py').exists())
        return home, old, new, receipt

    def recovered_handoff_roundtrip(self, profile):
        home, old, new, receipt = self.recovered_handoff_fixture(profile)
        result = self.offline_run(approval=new, state_name='transaction-next')
        self.assertEqual(0, result.returncode, result.stdout)
        readers = ['system-monitor@monitor-service.service'] + (['ky-ems.service'] if profile == 'A' else [])
        self.activation_ready(new, readers, 'transaction-next')
        result = self.offline_run('activate', state_name='transaction-next')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(0, self.offline_run('recover', state_name='transaction-next').returncode)
        self.assertFalse((home / 'bin/runtime-upgrade-guard.py').exists())
        self.assertEqual('current durable dedup\n', (home / 'data/control-dedup.sqlite').read_text())
        for name, pin in receipt['retainedTargetsSha256'].items():
            self.assertEqual(pin, hashlib.sha256((Path('/dev/shm') / name).read_bytes()).hexdigest())
        for segment in old['segments']:
            self.assertEqual(segment['sha256'], hashlib.sha256((Path('/dev/shm') / segment['source']).read_bytes()).hexdigest())
        self.assertEqual(receipt['stateSha256'], hashlib.sha256((self.root / 'transaction/state.json').read_bytes()).hexdigest())
        self.assertEqual(receipt['approvalSha256'], hashlib.sha256((self.root / 'transaction/approval.json').read_bytes()).hexdigest())
        for unit in old['units']:
            previous = Path('/etc/systemd/system') / (unit + '.d/90-offline-fixture-offline.conf')
            self.assertFalse(previous.exists())
            self.assertTrue((self.root / 'transaction-next/previous-fences' / (unit + '.conf')).is_file())
        denied = self.offline_run('recover', approval=old)
        self.assertNotEqual(0, denied.returncode)
        self.assertEqual('fixture-next\n', (home / 'data/runtime-upgrade-stop').read_text())

    def test_offline_recovered_b_handoff_activation_roundtrip(self):
        self.recovered_handoff_roundtrip('B')

    def test_offline_recovered_a_absent_guard_handoff_activation_roundtrip(self):
        self.recovered_handoff_roundtrip('A')

    def test_offline_recovered_handoff_ancestor_id_reuse_refused(self):
        home, first, second, receipt = self.recovered_handoff_fixture('B')
        self.assertEqual(0, self.offline_run(approval=second, state_name='transaction-next').returncode)
        self.assertEqual(0, self.offline_run('recover', state_name='transaction-next').returncode)
        second_dir = self.root / 'transaction-next'
        sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
        receipt.update(transactionId=second['transactionId'], stateSha256=sha(second_dir / 'state.json'),
                       approvalSha256=sha(second_dir / 'approval.json'),
                       retainedTargetsSha256={s['target']: sha(Path('/dev/shm') / s['target']) for s in second['segments']})
        receipt_path = self.root / 'second-recovered.json'
        write(receipt_path, json.dumps(receipt))
        third = copy.deepcopy(second)
        third['transactionId'] = first['transactionId']
        for i, segment in enumerate(third['segments']):
            segment['target'] = 'third_target_' + str(i)
        third['recoveredFrom'] = dict(stateDir=str(second_dir), stateSha256=receipt['stateSha256'],
            approvalSha256=receipt['approvalSha256'], receiptPath=str(receipt_path), receiptSha256=sha(receipt_path))
        first_state = sha(self.root / 'transaction/state.json')
        result = self.offline_run(approval=third, state_name='transaction-third')
        old_recover = self.offline_run('recover', approval=first)
        write(EVIDENCE / (self.id().split('.')[-1] + '-observed.json'), json.dumps({
            'reuseApplyExit': result.returncode, 'firstRecoverExit': old_recover.returncode,
            'firstStateChanged': first_state != sha(self.root / 'transaction/state.json')}))
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertNotEqual(0, old_recover.returncode)
        self.assertEqual(first_state, sha(self.root / 'transaction/state.json'))
        self.assertEqual(second['transactionId'] + '\n', (home / 'data/runtime-upgrade-stop').read_text())
        self.assertFalse((self.root / 'transaction-third').exists())

    def test_offline_recovered_handoff_drift_refused_before_ownership(self):
        home, old, new, _ = self.recovered_handoff_fixture('B')
        marker = home / 'data/runtime-upgrade-stop'
        before_calls = self.log.read_text()
        cases = [
            (marker, b'foreign-transaction\n'),
            (self.root / 'transaction/state.json', b'{}\n'),
            (self.root / 'transaction/files/0', b'corrupt backup\n'),
            (self.root / 'recovery-receipt.json', b'{}\n'),
            (Path('/dev/shm') / old['segments'][0]['source'], b'corrupt source\n'),
            (Path('/dev/shm') / old['segments'][0]['target'], b'corrupt retained target\n'),
            (Path('/etc/systemd/system/gateway-services.service.d/90-offline-fixture-offline.conf'), b'foreign fence\n')]
        for path, changed in cases:
            original = path.read_bytes()
            try:
                path.write_bytes(changed)
                refused = self.offline_run(approval=new, state_name='transaction-next')
                self.assertNotEqual(0, refused.returncode, str(path))
                self.assertFalse((self.root / 'transaction-next').exists())
                self.assertEqual(changed, path.read_bytes())
            finally:
                path.write_bytes(original)
        for key, value in (('mode', 'fixed-voter'), ('units', new['units'] + ['camera-service@unknown.service'])):
            changed = copy.deepcopy(new)
            changed[key] = value
            self.assertNotEqual(0, self.offline_run(approval=changed, state_name='transaction-next').returncode)
            self.assertFalse((self.root / 'transaction-next').exists())
        target = Path('/dev/shm') / old['segments'][0]['target']
        missing_target = target.read_bytes()
        receipt_path = self.root / 'recovery-receipt.json'
        receipt_bytes = receipt_path.read_bytes()
        target.unlink()
        try:
            receipt = json.loads(receipt_bytes)
            receipt['retainedTargetsSha256'].pop(target.name)
            write(receipt_path, json.dumps(receipt))
            omitted = copy.deepcopy(new)
            omitted['recoveredFrom']['receiptSha256'] = hashlib.sha256(receipt_path.read_bytes()).hexdigest()
            refused = self.offline_run(approval=omitted, state_name='transaction-next')
            self.assertNotEqual(0, refused.returncode)
            self.assertIn('completed target missing', refused.stdout)
        finally:
            target.write_bytes(missing_target)
            receipt_path.write_bytes(receipt_bytes)
        foreign = Path('/etc/systemd/system/gateway-services.service.d/90-offline-fixture-next.conf')
        write(foreign, '[Unit]\nConditionPathExists=!/opt/modbus-gateway/data/runtime-upgrade-stop\n')
        self.assertNotEqual(0, self.offline_run(approval=new, state_name='transaction-next').returncode)
        self.assertTrue(foreign.exists())
        self.assertNotIn('\nstart ', '\n' + self.log.read_text()[len(before_calls):])
        self.assertEqual(old['transactionId'] + '\n', marker.read_text())

    def recovered_handoff_interrupted(self, boundary):
        home, old, new, receipt = self.recovered_handoff_fixture('B')
        write(self.root / 'approval.json', json.dumps(new))
        spec = importlib.util.spec_from_file_location('handoff_under_test', str(REPO / 'deploy/offline-runtime-upgrade.py'))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        args = argparse.Namespace(approval=self.root / 'approval.json',
            approval_sha256=hashlib.sha256((self.root / 'approval.json').read_bytes()).hexdigest(),
            manifest=self.root / 'program-manifest.json', payload=self.root / 'payload', state=self.root / 'transaction-next')
        marker = home / 'data/runtime-upgrade-stop'
        original_write, original_replace, original_unlink = module.write_new, module.replace, Path.unlink
        original_sync, original_cdll = module.sync_dir, module.ctypes.CDLL
        partial_files = []
        def interrupted_write(path, *args, **kwargs):
            if boundary == 'new-fence' and '90-offline-fixture-next.conf' in path.name:
                raise OSError('injected interruption before first successor fence')
            if boundary == 'partial-fence' and '90-offline-fixture-next.conf' in path.name:
                original_write(path, args[0][:8], *args[1:], **kwargs)
                partial_files.append(path)
                raise OSError('injected interruption after partial successor fence write')
            return original_write(path, *args, **kwargs)
        def interrupted_replace(path, *args, **kwargs):
            if boundary == 'marker' and path == marker:
                raise OSError('injected interruption before marker replacement')
            return original_replace(path, *args, **kwargs)
        def interrupted_unlink(path, *args, **kwargs):
            if boundary == 'archive' and path == Path('/etc/systemd/system/gateway-health-watchdog.service.d/90-offline-fixture-offline.conf'):
                raise OSError('injected interruption during predecessor fence archival')
            return original_unlink(path, *args, **kwargs)
        def interrupted_sync(path):
            original_sync(path)
            if boundary == 'published-fence' and (path / '90-offline-fixture-next.conf').exists():
                raise OSError('injected interruption after complete successor fence publication')
        def interrupted_cdll(*args, **kwargs):
            if boundary == 'no-publish':
                raise OSError('injected interruption: atomic publication unavailable')
            return original_cdll(*args, **kwargs)
        with mock.patch.dict(os.environ, dict(self.env, OFFLINE_TEST='1')), \
                mock.patch.object(module, 'write_new', interrupted_write), \
                mock.patch.object(module, 'replace', interrupted_replace), \
                mock.patch.object(module, 'sync_dir', interrupted_sync), \
                mock.patch.object(module.ctypes, 'CDLL', interrupted_cdll), \
                mock.patch.object(Path, 'unlink', interrupted_unlink):
            with self.assertRaisesRegex(OSError, 'injected interruption'):
                module.apply(args)
        write(EVIDENCE / (self.id().split('.')[-1] + '-interrupted-state.json'), (args.state / 'state.json').read_text())
        expected_owner = old['transactionId'] if boundary in ('marker', 'no-publish') else new['transactionId']
        self.assertEqual(expected_owner + '\n', marker.read_text())
        for unit in old['units']:
            directory = Path('/etc/systemd/system') / (unit + '.d')
            self.assertTrue(any(p.read_text() == '[Unit]\nConditionPathExists=!' + str(marker) + '\n'
                                for p in directory.glob('90-offline-*.conf')))
        if boundary not in ('marker', 'no-publish'):
            self.assertNotEqual(0, self.offline_run('recover', approval=old).returncode)
        result = self.offline_run('recover', approval=new, state_name='transaction-next')
        self.assertEqual(0, result.returncode, result.stdout)
        for path in partial_files:
            self.assertEqual(b'[Unit]\nC', path.read_bytes())
        self.assertEqual(0, self.offline_run('recover', state_name='transaction-next').returncode)
        self.assertNotEqual(0, self.offline_run(approval=new, state_name='transaction-next').returncode)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())
        self.assertEqual(receipt['stateSha256'], hashlib.sha256((self.root / 'transaction/state.json').read_bytes()).hexdigest())
        # A recovered interruption can itself hand off; it is not a new terminal state.
        receipt.update(transactionId=new['transactionId'],
                       stateSha256=hashlib.sha256((args.state / 'state.json').read_bytes()).hexdigest(),
                       approvalSha256=hashlib.sha256((args.state / 'approval.json').read_bytes()).hexdigest(),
                       retainedTargetsSha256={})
        write(self.root / 'next-recovery-receipt.json', json.dumps(receipt))
        third = copy.deepcopy(new)
        third['transactionId'] = 'fixture-third'
        for i, segment in enumerate(third['segments']):
            segment['target'] = 'third_target_' + str(i)
        third['recoveredFrom'] = dict(stateDir=str(args.state), stateSha256=receipt['stateSha256'],
            approvalSha256=receipt['approvalSha256'], receiptPath=str(self.root / 'next-recovery-receipt.json'),
            receiptSha256=hashlib.sha256((self.root / 'next-recovery-receipt.json').read_bytes()).hexdigest())
        result = self.offline_run(approval=third, state_name='transaction-third')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(0, self.offline_run('recover', state_name='transaction-third').returncode)

    def test_offline_recovered_handoff_interrupted_before_marker(self):
        self.recovered_handoff_interrupted('marker')

    def test_offline_recovered_handoff_interrupted_before_new_fence(self):
        self.recovered_handoff_interrupted('new-fence')

    def test_offline_recovered_handoff_interrupted_during_archive(self):
        self.recovered_handoff_interrupted('archive')

    def test_offline_recovered_handoff_interrupted_after_partial_fence_write(self):
        self.recovered_handoff_interrupted('partial-fence')

    def test_offline_recovered_handoff_interrupted_after_fence_publication(self):
        self.recovered_handoff_interrupted('published-fence')

    def test_offline_recovered_handoff_publication_unavailable_before_marker(self):
        self.recovered_handoff_interrupted('no-publish')

    def test_offline_successor_atomic_publication_no_clobber(self):
        spec = importlib.util.spec_from_file_location('publish_under_test', str(REPO / 'deploy/offline-runtime-upgrade.py'))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        body = b'[Unit]\nConditionPathExists=!/fixture\n'
        target = self.root / 'fence.conf'
        original_write = module.write_new
        # Destination appears after staging, so a precheck plus rename/replace is insufficient.
        def concurrent_file(path, *args, **kwargs):
            original_write(path, *args, **kwargs)
            original_write(target, b'foreign bytes', 0o644)
        with mock.patch.object(module, 'write_new', concurrent_file):
            with self.assertRaises(FileExistsError):
                module.publish_new(target, body, 0o644)
        self.assertEqual(b'foreign bytes', target.read_bytes())
        stages = list(self.root.glob('.fence.conf.stage-*'))
        self.assertEqual(1, len(stages))
        self.assertEqual(body, stages[0].read_bytes())
        alias = self.root / 'alias.conf'
        alias.symlink_to(self.root / 'absent')
        with self.assertRaises(FileExistsError):
            module.publish_new(alias, body, 0o644)
        self.assertTrue(alias.is_symlink())
        libc = module.ctypes.CDLL(None, use_errno=True)
        # Exercise the actual native syscall path used when old libc lacks renameat2.
        with mock.patch.object(module.ctypes, 'CDLL', return_value=argparse.Namespace(syscall=libc.syscall)):
            published = self.root / 'fallback.conf'
            module.publish_new(published, body, 0o644)
        self.assertEqual(body, published.read_bytes())
        self.assertEqual(1, published.stat().st_nlink)
        self.assertEqual(0o644, stat.S_IMODE(published.stat().st_mode))
        self.assertFalse(list(self.root.glob('.fallback.conf.stage-*')))
        def unsupported(*args):
            module.ctypes.set_errno(38)  # ENOSYS, not an overwrite fallback.
            return -1
        with mock.patch.object(module.ctypes, 'CDLL', return_value=argparse.Namespace(renameat2=unsupported)):
            with self.assertRaises(OSError) as refused:
                module.publish_new(self.root / 'unsupported.conf', body, 0o644)
        self.assertEqual(38, refused.exception.errno)
        self.assertFalse((self.root / 'unsupported.conf').exists())
        self.assertEqual(body, next(self.root.glob('.unsupported.conf.stage-*')).read_bytes())

    def activation_guard(self, action, unit=None, extra_env=None):
        command = ['python3', str(REPO / 'deploy/runtime-upgrade-guard.py'), action, '/opt/modbus-gateway']
        if unit:
            command.append(unit)
        return subprocess.run(command, env={**self.env, 'OFFLINE_TEST': '1', **(extra_env or {})}, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=45)

    def test_offline_b_activate_recover_fixed_readers(self):
        home, approval, dropin = self.b_implicit_default_fixture()
        old = dropin.read_bytes()
        self.activation_scripts(home, approval)
        old_scripts = {name: (home / 'bin' / name).read_bytes() for name in
                       ('runtime-upgrade-guard.py', 'gateway-services.sh')}
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        for name in old_scripts:
            live = home / 'bin' / name
            self.assertEqual((REPO / 'deploy' / name).read_bytes(), live.read_bytes())
            self.assertEqual(0o755, stat.S_IMODE(live.stat().st_mode))
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        result = self.offline_run('activate')
        self.assertEqual(0, result.returncode, result.stdout)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertEqual('ACTIVATED_CONTROL_DISABLED', state['phase'])
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        before_list = self.log.read_text()
        self.assertEqual('system-monitor@monitor-service.service\n', self.activation_guard('activated-list').stdout)
        self.assertEqual(before_list, self.log.read_text())
        checked = self.activation_guard('activated-unit', 'system-monitor@monitor-service.service')
        self.assertEqual(0, checked.returncode, checked.stdout)
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'compute-engine@fixture.service').returncode)
        listed = self.run_script('gateway-services.sh', ['list'], {'GATEWAY_HOME': str(home)})
        self.assertEqual('system-monitor@monitor-service.service\n', listed.stdout)
        stopped = self.run_script('gateway-services.sh', ['stop'], {'GATEWAY_HOME': str(home)})
        self.assertEqual(0, stopped.returncode, stopped.stdout)
        self.assertNotIn('\ndisable ', '\n' + self.log.read_text())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(old, dropin.read_bytes())
        for name, content in old_scripts.items():
            live = home / 'bin' / name
            self.assertEqual(content, live.read_bytes())
            self.assertEqual(0o755, stat.S_IMODE(live.stat().st_mode))
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_denied_unit_own_prestart_blocks_dependency(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'])
        self.assertEqual(0, self.offline_run('activate', env={'ACTIVATION_EMULATE_UNIT_LOAD': '1'}).returncode)
        before = self.log.read_text()
        result = subprocess.run(['systemctl', 'start', 'compute-engine@fixture.service'], env={**self.env,
                                'ACTIVATION_EMULATE_UNIT_LOAD': '1'}, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=45)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('pre compute-engine@fixture.service', self.log.read_text()[len(before):])
        before = self.log.read_text()
        result = subprocess.run(['systemctl', 'start', 'compute-engine@another.service'], env={**self.env,
                                'ACTIVATION_EMULATE_UNIT_LOAD': '1'}, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True, timeout=45)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('pre compute-engine@another.service', self.log.read_text()[len(before):])
        before = self.log.read_text()
        result = subprocess.run(['systemctl', 'start', 'ky-ems.service'], env={**self.env,
                                'ACTIVATION_EMULATE_UNIT_LOAD': '1', 'BRIDGE_FORCE_CONDITION_PASS': '1'},
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=45)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('pre qt-display-bridge.service', self.log.read_text()[len(before):])
        self.assertNotIn('pre ky-ems.service', self.log.read_text()[len(before):])
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_drift_still_stops_and_recovers(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        dropin = Path('/etc/systemd/system/compute-engine@fixture.service.d/90-offline-fixture-offline.conf')
        original = dropin.read_bytes()
        changed = original + b'#drift\n'
        dropin.write_bytes(changed)
        before = self.log.read_text()
        result = self.offline_run('recover')
        self.assertNotEqual(0, result.returncode)
        self.assertEqual(changed, dropin.read_bytes())
        stop_calls = [line for line in self.log.read_text()[len(before):].splitlines() if line.startswith('stop ')]
        self.assertEqual(1, len(stop_calls))
        self.assertIn('system-monitor@monitor-service.service', stop_calls[0])
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertEqual('FAILED_STOP_UNCONFIRMED', state['phase'])
        self.assertTrue(all(row['stopOk'] for row in state['activationStopResult']))
        dropin.write_bytes(original)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_batch_stop_or_status_failure_unconfirmed(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.activation_scripts(home, approval, absent_guard=True)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        for failure in ('stop', 'show'):
            before = self.log.read_text()
            result = self.offline_run('recover', env={'FAIL_SYSTEMCTL_ACTION': failure})
            self.assertNotEqual(0, result.returncode)
            calls = self.log.read_text()[len(before):]
            stop_calls = [line for line in calls.splitlines() if line.startswith('stop ')]
            self.assertEqual(1, len(stop_calls))
            self.assertTrue(all(unit in stop_calls[0] for unit in
                            ('gateway-services.service', 'system-monitor@monitor-service.service', 'ky-ems.service')))
            state = json.loads((self.root / 'transaction/state.json').read_text())
            self.assertEqual('FAILED_STOP_UNCONFIRMED', state['phase'])
            self.assertTrue({'gateway-services.service', 'system-monitor@monitor-service.service', 'ky-ems.service'} <=
                            {row['unit'] for row in state['activationStopResult']})
            if failure == 'stop':
                self.assertFalse(any(row['stopOk'] for row in state['activationStopResult']))
            else:
                self.assertTrue(all(row['activeState'] == 'unknown' for row in state['activationStopResult']))
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_effective_dropin_override_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        result = self.activation_guard('activated-unit', 'system-monitor@monitor-service.service',
                                       {'ACTIVATION_EXTRA_DROPIN': '/etc/systemd/system/gateway-services.service.d/99-other.conf'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('effective unit gate changed', result.stdout)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_dangling_marker_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        marker = home / 'data/runtime-upgrade-stop'
        marker.unlink()
        marker.symlink_to('/dev/shm/no-such-marker')
        self.assertNotEqual(0, self.activation_guard('startup').returncode)
        listed = self.run_script('gateway-services.sh', ['list'], {'GATEWAY_HOME': str(home)})
        self.assertNotEqual(0, listed.returncode)
        self.assertNotIn('compute-engine@', listed.stdout)

    def test_offline_activation_approval_config_and_binding_tamper_refused(self):
        home, approval, dropin = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        approval_file = self.root / 'transaction/approval.json'
        old_approval = approval_file.read_bytes()
        approval_file.write_bytes(old_approval + b' ')
        self.assertNotEqual(0, self.activation_guard('activated-list').returncode)
        approval_file.write_bytes(old_approval)
        config = home / 'config/runtime/apps/monitor-service.json'
        old_config = config.read_bytes()
        config.write_bytes(old_config + b' ')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        config.write_bytes(old_config)
        old_dropin = dropin.read_bytes()
        dropin.write_bytes(old_dropin + b'#changed\n')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        dropin.write_bytes(old_dropin)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_old_source_change_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        source = Path('/dev/shm') / approval['segments'][0]['source']
        with source.open('r+b') as stream:
            stream.seek(-1, os.SEEK_END)
            stream.write(b'\x01')
        result = self.activation_guard('activated-unit', 'system-monitor@monitor-service.service')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('old SHM metadata changed', result.stdout)

    def test_offline_b_activation_without_missing_watchdog(self):
        home, approval, _ = self.b_implicit_default_fixture()
        approval['units'].remove('gateway-health-watchdog.service')
        self.activation_scripts(home, approval, watchdog=False)
        env = {'OFFLINE_WATCHDOG_LOAD_STATE': 'not-found'}
        self.assertEqual(0, self.offline_run(approval=approval, env=env).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate', env=env).returncode)
        self.assertNotIn('start gateway-health-watchdog.service', self.log.read_text())
        self.assertEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        self.assertEqual(0, self.offline_run('recover', env=env).returncode)

    def test_offline_activation_does_not_promote_observing(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['system-monitor@monitor-service.service']
        write(self.root / 'ready.json', json.dumps(ready))
        self.assertEqual(0, self.offline_run('observe').returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        result = self.offline_run('activate')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('requires unchanged upgraded/stopped state', result.stdout)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_activation_unapproved_fence_and_watchdog_env_refused(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        fence_file = Path('/etc/systemd/system/compute-engine@fixture.service.d/90-offline-fixture-offline.conf')
        original = fence_file.read_bytes()
        fence_file.write_bytes(b'[Unit]\nConditionPathExists=\n')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        fence_file.write_bytes(original)
        envfile = Path('/etc/default/gateway-health-watchdog')
        write(envfile, 'GATEWAY_SERVICES_SCRIPT=/tmp/unapproved\n')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'gateway-health-watchdog.service').returncode)
        envfile.unlink()
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_a_activation_qt_start_failure_stops_both(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'])
        result = self.offline_run('activate', env={'FAIL_QT_START': '1'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('stop gateway-services.service', self.log.read_text())
        self.assertIn('system-monitor@monitor-service.service', self.log.read_text())
        self.assertEqual('FAILED_ACTIVATION_STOPPED', json.loads((self.root / 'transaction/state.json').read_text())['phase'])
        self.assertNotEqual(0, self.activation_guard('activated-list').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def test_offline_b_activation_same_boot_change_and_cold_boot(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        self.assertEqual(0, self.offline_run('activate').returncode)
        target = Path('/dev/shm/offline_target_0')
        with target.open('r+b') as stream:
            stream.seek(-1, os.SEEK_END)
            stream.write(b'\x01')
        checked = self.activation_guard('activated-unit', 'system-monitor@monitor-service.service')
        self.assertEqual(0, checked.returncode, checked.stdout)
        old_default = Path('/dev/shm/gateway_point_store')
        with old_default.open('r+b') as stream:
            stream.seek(-1, os.SEEK_END)
            stream.write(b'\x01')
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        state_path = self.root / 'transaction/state.json'
        state = json.loads(state_path.read_text())
        state['activationBootId'] = '00000000-0000-0000-0000-000000000000'
        write(state_path, json.dumps(state))
        active_path = home / 'data/runtime-upgrade-active.json'
        active = json.loads(active_path.read_text())
        active['stateSha256'] = hashlib.sha256(state_path.read_bytes()).hexdigest()
        write(active_path, json.dumps(active))
        for segment in approval['segments']:
            (Path('/dev/shm') / segment['source']).unlink()
            (Path('/dev/shm') / segment['target']).unlink()
        self.assertEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual('current durable dedup\n', (home / 'data/control-dedup.sqlite').read_text())

    def test_offline_a_activation_joint_binding(self):
        home, approval, _ = self.a_joint_monitor_fixture()
        self.activation_scripts(home, approval, absent_guard=True)
        self.assertFalse((home / 'bin/runtime-upgrade-guard.py').exists())
        watchdog_env = Path('/etc/default/gateway-health-watchdog')
        write(watchdog_env, 'UNKNOWN_A_WATCHDOG_SETTING=unchanged\n')
        app = home / 'config/runtime/apps/monitor-service.json'
        source = json.loads(app.read_text())
        source.pop('cameraService')
        source['mqtt']['enabled'] = True
        source['systemMonitor']['directMaintenance']['enabled'] = True
        write(app, json.dumps(source))
        original = app.read_bytes()
        approval['configSha256']['apps/monitor-service.json'] = hashlib.sha256(original).hexdigest()
        approval['aInboundDisableSourceSha256'] = approval['configSha256']['apps/monitor-service.json']
        camera = home / 'config/runtime/apps/camera-service.json'
        camera_source = json.loads(camera.read_text())
        camera_source.pop('deviceConfigFiles')
        write(camera, json.dumps(camera_source))
        approval['configSha256']['apps/camera-service.json'] = hashlib.sha256(camera.read_bytes()).hexdigest()
        unexpected_guard = home / 'bin/runtime-upgrade-guard.py'
        write(unexpected_guard, 'unapproved old guard\n')
        self.assertNotEqual(0, self.offline_run(approval=approval).returncode)
        unexpected_guard.unlink()
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.assertEqual((REPO / 'deploy/runtime-upgrade-guard.py').read_bytes(),
                         (home / 'bin/runtime-upgrade-guard.py').read_bytes())
        self.activation_ready(approval, ['system-monitor@monitor-service.service', 'ky-ems.service'])
        result = self.offline_run('activate')
        self.assertEqual(0, result.returncode, result.stdout)
        checked = self.activation_guard('activated-unit', 'ky-ems.service')
        self.assertEqual(0, checked.returncode, checked.stdout)
        self.assertNotIn('start gateway-health-watchdog.service', self.log.read_text())
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'gateway-health-watchdog.service').returncode)
        self.assertEqual('UNKNOWN_A_WATCHDOG_SETTING=unchanged\n', watchdog_env.read_text())
        self.assertNotIn('start qt-display-bridge.service', self.log.read_text().splitlines())
        self.assertEqual(0, self.offline_run('recover').returncode)
        self.assertEqual(original, app.read_bytes())
        self.assertFalse((home / 'bin/runtime-upgrade-guard.py').exists())
        state = json.loads((self.root / 'transaction/state.json').read_text())
        guard_index = next(i for i, item in enumerate(state['files']) if item['path'] == 'bin/runtime-upgrade-guard.py')
        self.assertEqual((REPO / 'deploy/runtime-upgrade-guard.py').read_bytes(),
                         (self.root / 'transaction' / ('recovered-new-' + str(guard_index))).read_bytes())

    def test_offline_b_activation_start_failure_refences(self):
        home, approval, _ = self.b_implicit_default_fixture()
        self.activation_scripts(home, approval)
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        self.activation_ready(approval, ['system-monitor@monitor-service.service'])
        result = self.offline_run('activate', env={'FAIL_SYSTEMCTL_ACTION': 'start'})
        self.assertNotEqual(0, result.returncode)
        state = json.loads((self.root / 'transaction/state.json').read_text())
        self.assertEqual('FAILED_ACTIVATION_STOPPED', state['phase'])
        self.assertFalse((home / 'data/runtime-upgrade-active.json').exists())
        self.assertNotEqual(0, self.activation_guard('activated-unit', 'system-monitor@monitor-service.service').returncode)
        self.assertEqual(0, self.offline_run('recover').returncode)

    def real_offline_fixture(self, scope='r4'):
        home, approval = self.offline_fixture()
        actual = ACCEPTANCE / 'tests/e2e/GW-20260809-002/ems-shadow-20260924/pair-recovery-r4/actual-inputs'
        roster_raw = (actual / 'membership.json').read_bytes()
        self.assertEqual('da8b016f579bdb6436d9569bf8234a26f4ac1c90d298840bb4080b554537361c', hashlib.sha256(roster_raw).hexdigest())
        roster = json.loads(roster_raw)
        app = json.loads((actual / 'A/app.public.json').read_text())
        pinned = json.loads((actual / 'manifest.json').read_text())['files']
        self.assertEqual(pinned['A/app.public.json']['sha256'], hashlib.sha256((actual / 'A/app.public.json').read_bytes()).hexdigest())
        self.assertEqual('EMS_SHADOW_20260924_RECOVERY_R4', app['emsCluster']['clusterId'])
        if scope == 's2':
            def relocate(value):
                if isinstance(value, dict):
                    return {k: relocate(v) for k, v in value.items()}
                if isinstance(value, list):
                    return [relocate(v) for v in value]
                if isinstance(value, str):
                    for directory in ('data', 'run'):
                        old = '/opt/modbus-gateway/' + directory + '/ems-shadow-20260924-r4'
                        if value.startswith(old + '/'):
                            return '/opt/modbus-gateway/' + directory + '/ems-sustained-20260924-s2' + value[len(old):]
                    if value == 'EMS_SHADOW_20260924_RECOVERY_R4':
                        return 'EMS_SUSTAINED_20260924_S2'
                return value
            app, roster = relocate(app), relocate(roster)
            roster_raw = (json.dumps(roster, separators=(',', ':'), allow_nan=False) + '\n').encode()
            app_raw = (json.dumps(app, separators=(',', ':'), allow_nan=False) + '\n').encode()
            reviewed = json.loads((actual.parent.parent / 'sustained-20260924/sustained-review-s2.json').read_text())['payloadHashes']['A']
            self.assertEqual(reviewed['app.public.json'], hashlib.sha256(app_raw).hexdigest())
            self.assertEqual(reviewed['membership.json'], hashlib.sha256(roster_raw).hexdigest())
        write(EVIDENCE / ('real-fixture-provenance-' + scope + '.json'), json.dumps({'scope': scope,
              'rosterSha256': hashlib.sha256(roster_raw).hexdigest(),
              'sourceAppSha256': hashlib.sha256((actual / 'A/app.public.json').read_bytes()).hexdigest(),
              'adaptations': ['controlEnabled=false', 'canonical private identity and membership paths', 'native fixture SHM bytes']}, indent=2) + '\n')
        app['emsCluster']['controlEnabled'] = False
        app['emsCluster']['membershipFile'] = str(home / 'data/cluster-membership.json')
        app['identityConfigFile'] = str(home / 'config/runtime/device_identity.json')
        write(home / 'config/runtime/apps/compute.json', json.dumps(app))
        identity_raw = (actual / 'A/identity.json').read_bytes()
        (home / 'config/runtime/device_identity.json').write_bytes(identity_raw)
        (home / 'data/cluster-membership.json').write_bytes(roster_raw)
        node = json.loads(identity_raw)['machineCode']
        approval['nodeId'] = node
        approval['identitySha256'] = hashlib.sha256(identity_raw).hexdigest()
        approval['membershipSha256'] = hashlib.sha256(roster_raw).hexdigest()
        approval['offlineVoters'] = {v['nodeId']: copy.deepcopy(approval['offlineVoters']['A']) for v in roster['assignments']}
        config = home / 'config/runtime'
        approval['configSha256'] = {str(p.relative_to(config)): hashlib.sha256(p.read_bytes()).hexdigest() for p in config.rglob('*') if p.is_file()}
        old = approval['segments'][0]
        source = Path('/dev/shm/ems_shadow_20260924_pair')
        Path('/dev/shm/offline_source_0').rename(source)
        old['source'] = source.name
        return home, approval, roster, app

    def test_offline_real_r4_roster_and_app(self):
        self.real_offline_roundtrip('r4')

    def test_offline_real_s2_roster_and_app(self):
        self.real_offline_roundtrip('s2')

    def real_offline_roundtrip(self, scope):
        home, approval, roster, app = self.real_offline_fixture(scope)
        before_identity = (home / 'config/runtime/device_identity.json').read_bytes()
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        installed = json.loads((home / 'config/runtime/apps/compute.json').read_text())
        self.assertEqual('offline_target_0', installed['computeEngine']['outputDefaultSharedMemoryName'])
        self.assertEqual('offline_target_0', installed['emsCluster']['virtualSharedMemoryName'])
        self.assertEqual('offline_target_0', installed['mqttDriver']['sharedMemoryName'])
        self.assertEqual(['offline_target_0'], installed['computeEngine']['sharedMemoryNames'])
        self.assertTrue(all(p['sharedMemoryName'] == 'offline_target_0' for p in installed['computeEngine']['rules'][0]['outputs']))
        self.assertNotIn('ems_shadow_20260924_pair', json.dumps(installed))
        self.offline_ready(approval)
        ready = json.loads((self.root / 'ready.json').read_text())
        receipt = ready['voters']['A']
        ready['voters'] = {v['nodeId']: copy.deepcopy(receipt) for v in roster['assignments']}
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(app, json.loads((home / 'config/runtime/apps/compute.json').read_text()))
        self.assertEqual(before_identity, (home / 'config/runtime/device_identity.json').read_bytes())

    def test_offline_real_roster_invalid_assignments_refused(self):
        home, approval, roster, app = self.real_offline_fixture()
        cases = []
        for field, value in (('nodeId', roster['assignments'][0]['nodeId']), ('cabinetNo', 1), ('cabinetNo', True), ('cabinetNo', 0), ('cabinetNo', 3)):
            broken = copy.deepcopy(roster)
            broken['assignments'][1][field] = value
            cases.append(broken)
        broken = copy.deepcopy(roster)
        broken['assignments'][0]['nodeId'] = 'FOREIGN'
        cases.append(broken)
        broken = copy.deepcopy(roster)
        broken['assignments'].pop()
        cases.append(broken)
        for field, value in (('schemaVersion', '2.0'), ('membershipEpoch', 0), ('membershipEpoch', True), ('clusterId', 'FOREIGN')):
            broken = copy.deepcopy(roster)
            broken[field] = value
            cases.append(broken)
        broken = copy.deepcopy(roster)
        broken['members'] = broken.pop('assignments')
        cases.append(broken)
        for broken in cases:
            with self.subTest(roster=broken):
                write(home / 'data/cluster-membership.json', json.dumps(broken))
                approval['membershipSha256'] = hashlib.sha256((home / 'data/cluster-membership.json').read_bytes()).hexdigest()
                result = self.offline_run(approval=approval)
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertFalse((home / 'data/runtime-upgrade-stop').exists())
                self.assertFalse(Path('/dev/shm/offline_target_0').exists())

    def test_offline_real_roster_config_and_hash_mismatch_refused(self):
        home, approval, roster, app = self.real_offline_fixture()
        write(home / 'data/cluster-membership.json', json.dumps(roster))
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('SHA256 mismatch', result.stdout)
        approval['membershipSha256'] = hashlib.sha256((home / 'data/cluster-membership.json').read_bytes()).hexdigest()
        for changes in ({'expectedMembers': 3, 'maxMembers': 3}, {'lockedCabinetNo': 2},
                        {'expectedMembers': True}, {'membershipFile': '/unsupported/membership.json'}):
            changed = copy.deepcopy(app)
            changed['emsCluster'].update(changes)
            config = home / 'config/runtime/apps/compute.json'
            write(config, json.dumps(changed))
            approval['configSha256']['apps/compute.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
            result = self.offline_run(approval=approval)
            self.assertNotEqual(0, result.returncode, result.stdout)
            self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_offline_observe_starts_only_observers_and_recovers(self):
        home, approval = self.offline_fixture()
        result = self.offline_run()
        self.assertEqual(0, result.returncode, result.stdout)
        self.offline_ready(approval)
        result = self.offline_run('observe')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn('OBSERVING_CONTROL_DISABLED', result.stdout)
        self.assertIn('start compute-engine@fixture.service', self.log.read_text())
        self.assertNotIn('start gateway-services.service', self.log.read_text())
        for unit in approval['units']:
            self.assertTrue((Path('/etc/systemd/system') / (unit + '.d/90-offline-fixture-offline.conf')).exists())
        self.assertTrue((home / 'data/runtime-upgrade-stop').exists())
        self.assertNotEqual(0, self.offline_run('observe').returncode, 'ready receipt must not be replayed')
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)

    def test_offline_observe_start_failure_refences(self):
        home, approval = self.offline_fixture()
        self.assertEqual(0, self.offline_run().returncode)
        self.offline_ready(approval)
        result = self.offline_run('observe', env={'FAIL_SYSTEMCTL_ACTION': 'start'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('stop compute-engine@fixture.service', self.log.read_text())
        self.assertTrue(Path('/etc/systemd/system/compute-engine@.service.d/90-offline-fixture-offline.conf').is_file())
        self.assertTrue((home / 'data/runtime-upgrade-stop').is_file())

    def test_offline_observe_rejects_masked_units_and_foreign_voters(self):
        _, approval = self.offline_fixture()
        result = self.offline_run(env={'OFFLINE_UNIT_STATE': 'masked'})
        self.assertEqual(0, result.returncode, result.stdout)
        ready = self.offline_ready(approval)
        result = self.offline_run('observe', env={'OFFLINE_UNIT_STATE': 'masked'})
        self.assertNotEqual(0, result.returncode)
        self.assertIn('was masked', result.stdout)
        del ready['voters']['B']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('all fixed voters', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_offline_output_only_reference_and_qt_alias(self):
        home, approval = self.offline_fixture(('create', 'create'))
        config = home / 'config/runtime/apps/compute.json'
        app = json.loads(config.read_text())
        app['computeEngine'] = {'outputDefaultSharedMemoryName': 'offline_source_1'}
        write(config, json.dumps(app))
        approval['configSha256']['apps/compute.json'] = hashlib.sha256(config.read_bytes()).hexdigest()
        write(home / 'bin/KY-EMS', 'old qt\n')
        approval['installedRuntimeSha256']['bin/KY-EMS'] = hashlib.sha256((home / 'bin/KY-EMS').read_bytes()).hexdigest()
        qt = self.root / 'payload/programs/qt/KY-SCADA'
        qt.parent.mkdir(parents=True)
        shutil.copyfile('/usr/bin/true', qt)
        manifest = json.loads((self.root / 'program-manifest.json').read_text())
        manifest['components'].append({'kind': 'product', 'target': 'LocalDisplayQtEms', 'archivePath': 'programs/qt/KY-SCADA',
                                       'bytes': qt.stat().st_size, 'sha256': hashlib.sha256(qt.read_bytes()).hexdigest()})
        write(self.root / 'program-manifest.json', json.dumps(manifest))
        approval['programManifestSha256'] = hashlib.sha256((self.root / 'program-manifest.json').read_bytes()).hexdigest()
        result = self.offline_run(approval=approval)
        self.assertNotEqual(0, result.returncode)
        self.assertIn('exact installPaths product mapping', result.stdout)
        approval['installPaths']['LocalDisplayQtEms'] = 'bin/KY-EMS'
        result = self.offline_run(approval=approval)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual(qt.read_bytes(), (home / 'bin/KY-EMS').read_bytes())
        self.assertFalse((home / 'bin/LocalDisplayQtEms').exists())
        self.assertIn('offline_target_0', config.read_text())
        self.assertIn('offline_target_1', config.read_text())
        result = self.offline_run('recover')
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual('old qt\n', (home / 'bin/KY-EMS').read_text())

    def test_offline_shm_keys_match_runtime_parsers(self):
        sys.dont_write_bytecode = True
        spec = importlib.util.spec_from_file_location('offline_test', str(REPO / 'deploy/offline-runtime-upgrade.py'))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        keys = set()
        for source in ('src/config_loader.cpp', 'src/scada_project_loader.cpp'):
            keys.update(re.findall(r'"([A-Za-z]*[sS]haredMemoryNames?)"', (REPO / source).read_text()))
        self.assertEqual(keys, module.guard.SINGLE_SHM_KEYS | module.guard.MULTI_SHM_KEYS)
        for key in keys:
            original = {key: ['old'] if key in module.guard.MULTI_SHM_KEYS else 'old'}
            self.assertEqual({'old'}, module.guard.configured_names(original))
            updated = module.switch_names(original, {'old': 'new'})
            self.assertEqual({'new'}, module.guard.configured_names(updated))
            module.no_old_references(updated, {'old': 'new'})
        for invalid in ({'sharedMemoryNames': ['old', 1]}, {'sharedMemoryName': 1},
                        {'outputDefaultSharedMemoryName': '//old'}, {'unknownSharedMemoryName': 'old'}):
            with self.assertRaises(ValueError):
                module.guard.configured_names(invalid)
        for enabled in (True, 'false', 0, None):
            cluster = {'virtualSharedMemoryName': 'ems_cluster_store'}
            if enabled is not None:
                cluster['enabled'] = enabled
            self.assertEqual({'ems_cluster_store'}, module.guard.configured_names({'emsCluster': cluster}))
        disabled = {'emsCluster': {'enabled': False, 'virtualSharedMemoryName': 'ems_cluster_store'}}
        self.assertEqual(set(), module.guard.configured_names(disabled))
        self.assertEqual({'ems_cluster_store'}, module.guard.configured_names({
            **disabled, 'mqttDriver': {'sharedMemoryName': 'ems_cluster_store'}}))
        self.assertEqual({'ems_cluster_store'}, module.guard.configured_names({
            'cameraService': {'enabled': False, 'sharedMemoryName': 'ems_cluster_store'}}))
        with self.assertRaises(ValueError):
            module.guard.configured_names({'emsCluster': {
                'enabled': False, 'virtualSharedMemoryName': '//invalid'}})
        with self.assertRaises(ValueError):
            module.no_old_references({'unrecognizedStore': 'old'}, {'old': 'new'})
        write(EVIDENCE / 'runtime-shm-key-coverage.json', json.dumps({'runtimeParserKeys': sorted(keys),
              'guardKeys': sorted(module.guard.SINGLE_SHM_KEYS | module.guard.MULTI_SHM_KEYS)}, indent=2) + '\n')

    def test_offline_observe_rejects_physical_and_changed_inputs(self):
        home, approval = self.offline_fixture()
        approval['units'].append('modbus-rtu@fixture.service')
        self.assertEqual(0, self.offline_run(approval=approval).returncode)
        ready = self.offline_ready(approval)
        ready['startUnits'] = ['modbus-rtu@fixture.service']
        write(self.root / 'ready.json', json.dumps(ready))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('physical participants remain inhibited', result.stdout)
        self.offline_ready(approval)
        config = home / 'config/runtime/apps/compute.json'
        changed = json.loads(config.read_text())
        changed['emsCluster']['controlEnabled'] = True
        write(config, json.dumps(changed))
        result = self.offline_run('observe')
        self.assertNotEqual(0, result.returncode)
        self.assertIn('configuration changed', result.stdout)
        self.assertNotIn('\nstart ', '\n' + self.log.read_text())

    def test_full_factory_contains_migration_cli_and_offline_scripts(self):
        from factory_lifecycle_install_test import commit_factory_fixture
        env = self.factory()
        source = self.root / 'source'
        commit_factory_fixture(source)
        for name in ('ModbusRtu', 'Dlt645Driver', 'DioDriver', 'CanDriver', 'IecDriver', 'EventEngine',
                     'ComputeEngine', 'EmsParityCheck', 'EmsClusterCoordinator', 'memory_point_store_migrate'):
            write(source / 'build-aarch64' / name, 'fixture-not-executable\n')
        archive_path = self.root / 'full-factory.tar.gz'
        result = self.run_script(str(source / 'deploy/build-factory-package.sh'), ['--profile', 'full', '--out', archive_path],
                                 {'TMPDIR': str(self.root), 'EDGE_PACKAGE_BUILD_DIR': str(source / 'build-aarch64')})
        self.assertEqual(0, result.returncode, result.stdout)
        with tarfile.open(archive_path) as archive:
            names = set(archive.getnames())
            for name in ('build-aarch64/memory_point_store_migrate', 'deploy/offline-runtime-upgrade.py', 'deploy/runtime-upgrade-guard.py'):
                self.assertIn('gateway-factory-defaults/' + name, names)
            manifest = json.load(archive.extractfile('gateway-factory-defaults/edge-package-manifest.json'))
            self.assertIn('memory_point_store_migrate', {c['binary'] for c in manifest['components']})
        result = self.run_script('install-factory-config.sh', env={**env, 'PACKAGE_PROFILE': 'full'})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertTrue((self.root / 'gateway/bin/memory_point_store_migrate').is_file())

    def test_offline_pairing_provenance(self):
        scripts = ['build-factory-package.sh', 'gateway-services.sh', 'install-factory-config.sh',
                   'ota-apply.sh', 'ota-rollback.sh', 'upgrade-legacy-runtime-v9.sh',
                   'runtime-upgrade-guard.py', 'offline-runtime-upgrade.py']
        rows = []
        for name in scripts:
            raw = (REPO / 'deploy' / name).read_bytes()
            self.assertNotIn(b'\r', raw, name + ' must use LF')
            rows.append({'path': 'deploy/' + name, 'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()})
        write(EVIDENCE / 'paired-deploy-delta.json', json.dumps({
            'qualifiedRuntimeSource': '9ccfce8822a2504524c29d9505179ab9e94aa775',
            'approvedProgramManifestSha256': '75c7018d4d78d93e67f8239c041b5f1003d460f0266f549e0c25053cc9795ca6',
            'runtimeElfRebuildRequired': False, 'deviceMigrationExecuted': False,
            'files': rows}, indent=2) + '\n')

    def test_offline_r5_actual_twenty_component_preflight(self):
        home, approval = self.offline_fixture()
        coordinator = Path(os.environ.get('GATEWAY_TEST_PROGRAM_MANIFEST', '/mnt/d/workspace/GatewaySuite-workspaces/realese1.0/coordinator/evidence/GW-20260809-002/ems-cluster-20260924/stage16-recovery-arm/program-manifest.json'))
        manifest_pin = '75c7018d4d78d93e67f8239c041b5f1003d460f0266f549e0c25053cc9795ca6'
        self.assertEqual(manifest_pin, hashlib.sha256(coordinator.read_bytes()).hexdigest())
        manifest = json.loads(coordinator.read_text())
        raw = ACCEPTANCE / 'evidence/raw/GW-20260809-002'
        archives = [(raw / 'helper-r4-20260924T102700Z/r3-candidate-cd6b529.recovered.tar.gz', '0232f029a66b9df5a502ee8d10e3e24eac807edea82ee7346ae1042c8901a2d9'),
                    (raw / 'arm-r5-20260924/r5-reelection-9ccfce8-delta.tar.gz', '2dc8582535ea8358c839eec95ba509df2001915b91989132793164866ca3a652')]
        products = [c for c in manifest['components'] if c['kind'] == 'product']
        self.assertEqual(20, len(products))
        payload = self.root / 'r5-payload'
        for archive_path, pin in archives:
            self.assertEqual(pin, hashlib.sha256(archive_path.read_bytes()).hexdigest())
            with tarfile.open(archive_path) as archive:
                members = {m.name: m for m in archive.getmembers()}
                for component in products:
                    member = members.get(component['archivePath'])
                    if member is not None:
                        self.assertTrue(member.isfile())
                        data = archive.extractfile(member).read()
                        if hashlib.sha256(data).hexdigest() == component['sha256']:
                            dest = payload / component['archivePath']
                            dest.parent.mkdir(parents=True, exist_ok=True)
                            dest.write_bytes(data)
        write(home / 'bin/KY-EMS', 'old qt\n')
        approval['installPaths'] = {c['target']: ('bin/KY-EMS' if c['target'] == 'LocalDisplayQtEms' else
                                    'bin/' + c['target']) for c in products}
        approval['installedRuntimeSha256']['bin/KY-EMS'] = hashlib.sha256((home / 'bin/KY-EMS').read_bytes()).hexdigest()
        approval['programManifestSha256'] = manifest_pin
        write(self.root / 'approval.json', json.dumps(approval))
        approval_pin = hashlib.sha256((self.root / 'approval.json').read_bytes()).hexdigest()
        command = ['python3', '-B', '-c', 'import importlib.util,types,pathlib,sys; s=importlib.util.spec_from_file_location("offline",sys.argv[1]); m=importlib.util.module_from_spec(s); s.loader.exec_module(m); a=types.SimpleNamespace(approval=pathlib.Path(sys.argv[2]),approval_sha256=sys.argv[3],manifest=pathlib.Path(sys.argv[4]),payload=pathlib.Path(sys.argv[5])); p,doc,components,home=m.read_inputs(a); print("R5 20-product preflight PASS; Qt="+m.install_paths(components,p)["LocalDisplayQtEms"]);', str(REPO / 'deploy/offline-runtime-upgrade.py'), str(self.root / 'approval.json'), approval_pin, str(coordinator), str(payload)]
        result = subprocess.run(command, env={**self.env, 'OFFLINE_TEST': '1'}, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        write(EVIDENCE / 'r5-twenty-component-preflight.log', result.stdout)
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertFalse((home / 'data/runtime-upgrade-stop').exists())

    def test_factory_refuses_existing_runtime_and_shm_reset(self):
        env = self.factory()
        home = Path(env["GATEWAY_HOME"])
        write(home / "config/runtime/device_identity.json", '{"machineCode":"KEEP"}\n')
        result = self.run_script("install-factory-config.sh", env=env)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("not an in-place runtime upgrade", result.stdout)
        self.assertEqual('{"machineCode":"KEEP"}\n', (home / "config/runtime/device_identity.json").read_text())
        self.assert_isolated()
        result = self.run_script("install-factory-config.sh", env={**env, "INSTALL_SYSTEMD": "1", "RESET_SHM": "1"})
        self.assertNotEqual(0, result.returncode)
        self.assertIn("RESET_SHM is unsupported", result.stdout)
        self.assert_isolated()

    def test_service_apply_preserves_v11_and_refuses_v10(self):
        home = self.root / "gateway"
        segment = Path("/dev/shm/gateway_point_store")
        for version in (10, 11):
            with self.subTest(version=version):
                before = struct.pack('<II', 0x4d505354, version) + b'preserve-all-bytes'
                segment.write_bytes(before)
                write(self.log, "")
                result = self.run_script("gateway-services.sh", ["apply"], {"GATEWAY_HOME": str(home)})
                self.assertEqual(before, segment.read_bytes())
                if version == 10:
                    self.assertNotEqual(0, result.returncode)
                    self.assertIn("ABI mismatch", result.stdout)
                    self.assertNotIn("start ", self.log.read_text())
                    self.assertTrue(Path("/run/gateway-health-watchdog/manual-stop").is_file())
                else:
                    self.assertEqual(0, result.returncode, result.stdout)

    def test_service_stop_failure_does_not_start_or_touch_shm(self):
        home = self.root / "gateway"
        write(home / "config/runtime/apps/monitor-service.json",
              '{"localDisplay":{"enabled":true,"renderer":"nativeQt"}}\n')
        for action in ("list-units", "list-unit-files", "stop"):
            with self.subTest(action=action):
                write(self.log, "")
                result = self.run_script("gateway-services.sh", ["apply"],
                                         {"GATEWAY_HOME": str(home), "FAIL_SYSTEMCTL_ACTION": action})
                self.assertNotEqual(0, result.returncode)
                self.assertNotIn("start ", self.log.read_text())
                self.assertNotIn("disable ", self.log.read_text())
                self.assertNotIn("reset-failed ", self.log.read_text())
                self.assertTrue(Path("/run/gateway-health-watchdog/manual-stop").is_file())
                self.assertEqual(b"keep-shm\n", Path("/dev/shm/gateway_point_store_fixture").read_bytes())

    def test_factory_isolated_preflight_failure(self):
        env = self.factory()
        (self.root / "source/build-aarch64/SystemMonitor").unlink()
        result = self.run_script("install-factory-config.sh", env=env)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("required binary missing", result.stdout)
        self.assert_isolated()

    def test_factory_isolated_copy_failure(self):
        result = self.run_script("install-factory-config.sh", env={**self.factory(), "FAIL_COPY": "1"})
        self.assertNotEqual(0, result.returncode)
        self.assert_isolated()

    def test_factory_normal_success(self):
        result = self.run_script("install-factory-config.sh", env={**self.factory(), "INSTALL_SYSTEMD": "1"})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertTrue(Path("/etc/default/gateway-network-failover").is_file())
        self.assertTrue(Path("/etc/systemd/system/gateway-services.service").is_file())
        self.assertIn("stop gateway-services.service", self.log.read_text())
        self.assertIn("daemon-reload", self.log.read_text())
        self.assertFalse(self.marker.exists(), "own applying marker must be removed")
        self.assertEqual(b"keep-shm\n", Path("/dev/shm/gateway_point_store_fixture").read_bytes())

    def test_factory_normal_copy_failure(self):
        result = self.run_script("install-factory-config.sh", env={**self.factory(), "INSTALL_SYSTEMD": "1", "FAIL_COPY": "1"})
        self.assertNotEqual(0, result.returncode)
        self.assertFalse(self.marker.exists(), "own applying marker leaked on failure")
        self.assertNotIn("start gateway-services.service", self.log.read_text())

    def test_factory_rejects_isolated_side_effect_flags(self):
        env = self.factory()
        for flag in ("START_SERVICES", "RESET_SHM"):
            result = self.run_script("install-factory-config.sh", env={**env, flag: "1"})
            self.assertEqual(2, result.returncode, result.stdout)
        self.assert_isolated()

    def test_factory_archive_extraction_cleanup(self):
        env = self.factory()
        package = self.root / "factory.tar.gz"
        with tarfile.open(package, "w:gz") as archive:
            archive.add(self.root / "source", arcname="gateway-factory-defaults")
        temporary = self.root / "extract"
        result = self.run_script("install-factory-config.sh", env={**env, "FACTORY_PACKAGE": str(package),
                                 "FACTORY_TMP_DIR": str(temporary)})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertEqual([], list(temporary.iterdir()))
        self.assert_isolated()

    def test_factory_corrupt_archive_fails_closed(self):
        env = self.factory()
        package = self.root / "corrupt.tar.gz"
        write(package, "not a tar archive\n")
        temporary = self.root / "extract"
        result = self.run_script("install-factory-config.sh", env={**env, "FACTORY_PACKAGE": str(package),
                                 "FACTORY_TMP_DIR": str(temporary)})
        self.assertNotEqual(0, result.returncode)
        self.assertFalse((self.root / "gateway/bin/SystemMonitor").exists(), "silently used fallback source")
        self.assertEqual([], list(temporary.iterdir()))
        self.assert_isolated()

    def scada(self):
        documents = {"manifest.json": {"schemaVersion": "2.0", "projectId": "fixture", "packageVersion": "1"},
                     "topology.json": {"mode": "integrated"},
                     "nodes.json": [{"nodeId": "edge", "machineCode": "TEST"}],
                     "tags.json": [], "runtime-map.json": []}
        contents = {key: json.dumps(value).encode() for key, value in documents.items()}
        contents["checksums.json"] = json.dumps({key: hashlib.sha256(value).hexdigest()
                                                 for key, value in contents.items()}).encode()
        package = self.root / "fixture.kyscada"
        with zipfile.ZipFile(package, "w") as archive:
            for key, value in contents.items():
                archive.writestr(key, value)
        self.app = self.root / "monitor.json"
        write(self.app, '{"marker":"old","localDisplay":{"enabled":true}}\n')
        self.app_before = self.app.read_bytes()
        self.scada_root = self.root / "scada"
        write(self.scada_root / "releases/old/keep", "old-release\n")
        (self.scada_root / "current").symlink_to("releases/old")
        return ["--package", package, "--machine-code", "TEST", "--app-config", self.app,
                "--scada-root", self.scada_root]

    def assert_scada_clean(self):
        self.assertEqual([], list(self.root.rglob("gateway-scada-meta.*")), "metadata leaked")
        self.assertEqual([], list(self.scada_root.glob("current.*")), "temporary activation link leaked")
        self.assertEqual([], list(self.scada_root.rglob("*.staging")), "staging leaked")

    def test_scada_default_restart(self):
        result = self.run_script("install-scada-project.sh", [*self.scada(), "--restart"])
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertIn("restart ky-ems.service", self.log.read_text())
        self.assertIn("show ky-ems.service -p MainPID --value", self.log.read_text())
        self.assert_scada_clean()
        self.assertEqual(self.before, self.snapshot())

    def test_scada_isolated_restart_rejected(self):
        result = self.run_script("install-scada-project.sh", [*self.scada(), "--restart"], {"INSTALL_SYSTEMD": "0"})
        self.assertEqual(2, result.returncode, result.stdout)
        self.assertEqual(self.app_before, self.app.read_bytes())
        self.assertEqual("releases/old", os.readlink(self.scada_root / "current"))
        self.assert_scada_clean()
        self.assert_isolated()

    def test_scada_isolated_success(self):
        result = self.run_script("install-scada-project.sh", self.scada(), {"INSTALL_SYSTEMD": "0"})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assertNotEqual("releases/old", os.readlink(self.scada_root / "current"))
        self.assert_scada_clean()
        self.assert_isolated()

    def test_scada_isolated_rollback(self):
        args = self.scada()
        write(self.root / "not-a-directory", "block state-file write\n")
        result = self.run_script("install-scada-project.sh", [*args, "--state-file", self.root / "not-a-directory/state"],
                                 {"INSTALL_SYSTEMD": "0"})
        self.assertNotEqual(0, result.returncode)
        self.assertIn("rolling back", result.stdout)
        self.assertEqual(self.app_before, self.app.read_bytes())
        self.assertEqual("releases/old", os.readlink(self.scada_root / "current"))
        self.assertEqual(["old"], sorted(p.name for p in (self.scada_root / "releases").iterdir()))
        self.assert_scada_clean()
        self.assert_isolated()

    def test_scada_restart_failure_rollback(self):
        result = self.run_script("install-scada-project.sh", [*self.scada(), "--restart"], {"FAIL_RESTART": "1"})
        self.assertNotEqual(0, result.returncode)
        self.assertIn("rolling back", result.stdout)
        self.assertEqual(2, self.log.read_text().count("restart ky-ems.service"))
        self.assertEqual(self.app_before, self.app.read_bytes())
        self.assertEqual("releases/old", os.readlink(self.scada_root / "current"))
        self.assert_scada_clean()

    def test_init_preserves_preexisting_work_directory(self):
        work = self.root / "existing-work"
        write(work / "keep", "another invocation\n")
        result = self.run_script("production-init.sh", ["--auto", "--package", self.root / "missing.tar.gz",
                                 "--no-start", "--no-smoke"],
                                 {"INSTALL_SYSTEMD": "0", "INIT_WORK_DIR": str(work),
                                  "GATEWAY_HOME": str(self.root / "gateway")})
        self.assertNotEqual(0, result.returncode)
        self.assertTrue((work / "keep").is_file(), "removed unowned work directory")
        self.assert_isolated()

    def test_init_rejects_isolated_side_effect_flags(self):
        for flags in (["--start", "--no-smoke"], ["--no-start", "--smoke"],
                      ["--no-start", "--no-smoke", "--reset-shm"]):
            result = self.run_script("production-init.sh", ["--auto", *flags],
                                     {"INSTALL_SYSTEMD": "0", "GATEWAY_HOME": str(self.root / "gateway")})
            self.assertEqual(2, result.returncode, result.stdout)
        self.assert_isolated()

    def assert_mixed_case_flag_rejected(self, flag, message):
        self.factory()
        source = self.root / "source"
        write(source / "deploy/production-smoke-test.sh",
              '#!/bin/sh\nprintf "SMOKE_INVOKED\\n" >> "$SYSTEMCTL_LOG"\n')
        package = self.root / "factory.tar.gz"
        with tarfile.open(package, "w:gz") as archive:
            archive.add(source, arcname="gateway-factory-defaults")
        for value in ("tRuE", "yEs", "oN"):
            with self.subTest(flag=flag, value=value):
                home = self.root / value
                result = self.run_script(str(source / "deploy/production-init.sh"),
                                         ["--auto", "--package", package, "--package-profile", "base",
                                          "--no-mqtt-tls", "--no-direct-maintenance"],
                                         {"INSTALL_SYSTEMD": "0", "GATEWAY_HOME": str(home),
                                          "INIT_START_SERVICES": "0", "INIT_RESET_SHM": "0",
                                          "INIT_RUN_SMOKE": "0", flag: value})
                self.assertEqual(2, result.returncode, result.stdout)
                self.assertIn(message, result.stdout)
                self.assertFalse(home.exists(), "guard ran after extraction or installation")
                self.assert_isolated()

    def test_init_mixed_case_start_rejected(self):
        self.assert_mixed_case_flag_rejected("INIT_START_SERVICES", "requires --no-start")

    def test_init_mixed_case_reset_rejected(self):
        self.assert_mixed_case_flag_rejected("INIT_RESET_SHM", "forbids --reset-shm")

    def test_init_mixed_case_smoke_rejected(self):
        self.assert_mixed_case_flag_rejected("INIT_RUN_SMOKE", "requires --no-smoke")

    def test_init_existing_directory_valid_package_rejected(self):
        package = self.root / "empty.tar.gz"
        with tarfile.open(package, "w:gz"):
            pass
        work = self.root / "existing-work"
        write(work / "keep", "another invocation\n")
        result = self.run_script("production-init.sh", ["--auto", "--package", package, "--no-start", "--no-smoke"],
                                 {"INSTALL_SYSTEMD": "0", "INIT_WORK_DIR": str(work),
                                  "GATEWAY_HOME": str(self.root / "gateway")})
        self.assertNotEqual(0, result.returncode)
        self.assertIn("must not already exist", result.stdout)
        self.assertEqual("another invocation\n", (work / "keep").read_text())
        self.assert_isolated()

    def test_init_corrupt_archive_cleans_owned_directory(self):
        package = self.root / "corrupt.tar.gz"
        write(package, "not a tar archive\n")
        work = self.root / "owned-work"
        result = self.run_script("production-init.sh", ["--auto", "--package", package, "--no-start", "--no-smoke"],
                                 {"INSTALL_SYSTEMD": "0", "INIT_WORK_DIR": str(work),
                                  "GATEWAY_HOME": str(self.root / "gateway")})
        self.assertNotEqual(0, result.returncode)
        self.assertFalse(work.exists())
        self.assert_isolated()

    def test_existing_shell_regressions(self):
        for script in ("scada_install_test.sh", "scada_rollback_test.sh",
                       "factory_package_component_version_test.sh"):
            with self.subTest(script=script):
                result = self.run_script("../tools/" + script, env={"TMPDIR": str(self.root)},
                                         timeout=120 if script == 'factory_package_component_version_test.sh' else 30)
                self.assertEqual(0, result.returncode, result.stdout)

    def test_script_timeout_retires_descendants_before_cleanup(self):
        marker = self.root / 'late-child-write'
        script = self.root / 'timeout.sh'
        write(script, '#!/bin/sh\n(/bin/sleep 1; /usr/bin/touch "' + str(marker) + '") &\nwait\n')
        with self.assertRaises(subprocess.TimeoutExpired):
            self.run_script(str(script), timeout=0.2)
        time.sleep(1.1)
        self.assertFalse(marker.exists(), 'timed-out script left a live child')
        self.assert_isolated()

    def test_runtime_mode_packages_with_fixture(self):
        self.factory()
        source = self.root / "source"
        for binary in ("ModbusRtu", "Dlt645Driver", "DioDriver", "CanDriver", "IecDriver", "EventEngine",
                       "ComputeEngine", "EmsParityCheck", "EmsClusterCoordinator", "memory_point_store_migrate"):
            write(source / "build-aarch64" / binary, "fixture-not-executable\n")
        package = self.root / "factory.tar.gz"
        with tarfile.open(package, "w:gz") as archive:
            archive.add(source, arcname="gateway-factory-defaults",
                        filter=lambda entry: None if "agc" in entry.name.lower() else entry)
        overlay = self.root / "overlay"
        write(overlay / "build-aarch64/AgcAvcController", "fixture-not-executable\n")
        write(overlay / "config/factory/runtime/apps/agc-avc-service.json", '{"agcAvc":{}}\n')
        write(overlay / "config/factory/runtime/devices/device_agc_avc_virtual.json", '{}\n')
        runtime = self.root / "agc.tar.gz"
        with tarfile.open(runtime, "w:gz") as archive:
            archive.add(overlay, arcname="gateway-factory-defaults")
        result = self.run_script("../tools/runtime_mode_package_test.sh", [package, runtime],
                                 {"TMPDIR": str(self.root)})
        self.assertEqual(0, result.returncode, result.stdout)
        self.assert_isolated()


PROTECTED = ("/etc/default", "/etc/systemd", "/run", "/tmp", "/dev/shm", "/opt")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--evidence", required=True, type=Path)
    parser.add_argument("--parent-mount-ns")
    parser.add_argument("--persistent-root", type=Path, default=Path("/var/tmp"),
                        help="private test backing parent on an ext-family/XFS/Btrfs filesystem")
    parser.add_argument("--private-backing", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--test", action="append", help="run only named regression methods")
    options = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("requires root for private mounts; never run installers outside the namespace")
    EVIDENCE = options.evidence.resolve()
    REPO = Path(__file__).resolve().parent.parent
    ACCEPTANCE = Path(os.environ.get('GATEWAY_TEST_ACCEPTANCE_ROOT',
                                    REPO.parent.parent / 'acceptance-evidence-20260924'))
    if not options.parent_mount_ns:
        selection = [item for name in options.test or [] for item in ("--test", name)]
        with tempfile.TemporaryDirectory(prefix="gateway-install-private-", dir=options.persistent_root) as backing:
            Path(backing).chmod(0o755)
            sys.exit(subprocess.call(["unshare", "--mount", "--net", "--ipc", "--pid", "--mount-proc", "--fork", sys.executable, str(Path(__file__).resolve()),
                                      "--evidence", str(EVIDENCE), "--parent-mount-ns", os.readlink("/proc/self/ns/mnt"),
                                      "--private-backing", backing, *selection]))
    if options.parent_mount_ns == os.readlink("/proc/self/ns/mnt"):
        parser.error("private mount namespace was not created")
    if not options.private_backing:
        parser.error("private persistent backing was not created")
    PRIVATE_BACKING = options.private_backing.resolve(strict=True)
    subprocess.run(["mount", "--make-rprivate", "/"], check=True)
    for directory in PROTECTED:
        if directory == "/opt":
            private_opt = PRIVATE_BACKING / "opt"
            private_opt.mkdir(mode=0o755)
            subprocess.run(["mount", "--bind", str(private_opt), directory], check=True)
        else:
            subprocess.run(["mount", "-t", "tmpfs", "-o", "mode=755", "tmpfs", directory], check=True)
    EVIDENCE.mkdir(parents=True, exist_ok=True)
    output = io.StringIO()
    suite = (unittest.TestSuite(InstallIsolationTest(name) for name in options.test) if options.test else
             unittest.defaultTestLoader.loadTestsFromTestCase(InstallIsolationTest))
    result = unittest.TextTestRunner(stream=output, verbosity=2).run(suite)
    report = output.getvalue()
    with (EVIDENCE / "result.txt").open("w") as stream:
        stream.write(report)
        stream.flush()
        os.fsync(stream.fileno())
    if (EVIDENCE / "result.txt").read_text() != report or '\0' in report:
        raise RuntimeError('result receipt readback mismatch')
    print(report)
    sys.exit(0 if result.wasSuccessful() else 1)
