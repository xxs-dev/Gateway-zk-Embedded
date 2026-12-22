#!/bin/sh
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP_ROOT="${TMPDIR:-/tmp}/factory-package-version-test.$$"

cleanup() {
  rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

mkdir -p "$TMP_ROOT/source/build-aarch64" "$TMP_ROOT/source/ky-ems" \
  "$TMP_ROOT/source/config/factory/runtime/apps" "$TMP_ROOT/source/config/factory/runtime/devices"

for binary in SystemMonitor MqttDriver MqttForwarder pointctl QtDisplayBridge KY-EMS; do
  if [ "$binary" = "KY-EMS" ]; then
    printf 'test\n' > "$TMP_ROOT/source/ky-ems/KY-EMS"
  else
    printf 'test\n' > "$TMP_ROOT/source/build-aarch64/$binary"
  fi
done

cat > "$TMP_ROOT/source/config/factory/runtime/apps/monitor-service.json" <<'JSON'
{"runtimeMode":"gateway","deviceConfigFiles":[]}
JSON
cat > "$TMP_ROOT/source/config/factory/runtime/apps/mqtt-service.json" <<'JSON'
{"runtimeMode":"gateway","deviceConfigFiles":[]}
JSON
cat > "$TMP_ROOT/manifest.json" <<'JSON'
{
  "packageProfile": "project",
  "requiredDrivers": [
    {"binary":"KY-EMS","version":"2.0.9-compact"}
  ]
}
JSON

cp -a "$ROOT_DIR/deploy" "$TMP_ROOT/source/deploy"
cp "$ROOT_DIR/config/generic-scada-widgets.json" "$TMP_ROOT/source/config/generic-scada-widgets.json"
chmod 0664 "$TMP_ROOT/source/deploy/local-kiosk.py"
if [ "$(id -u)" = 0 ]; then
  chown 65534:65534 "$TMP_ROOT/source/deploy/local-kiosk.py"
fi
(
  cd "$TMP_ROOT/source"
  git init -q
  printf '%s\n' '/build-aarch64/' > .gitignore
  git add .gitignore deploy config ky-ems
  git -c user.name=fixture -c user.email=fixture@example.invalid -c core.hooksPath=/dev/null -c commit.gpgSign=false commit -qm '建立制包测试基线'
  EDGE_PACKAGE_BUILD_DIR="$TMP_ROOT/source/build-aarch64" \
    sh deploy/build-factory-package.sh "$TMP_ROOT/package.tar.gz" \
    --profile project --manifest "$TMP_ROOT/manifest.json"
)

python3 - "$TMP_ROOT/package.tar.gz" <<'PY'
import sys
import tarfile

with tarfile.open(sys.argv[1]) as archive:
    for member in archive:
        assert member.uid == 0 and member.gid == 0, (member.name, member.uid, member.gid)
        assert member.mode & 0o022 == 0, (member.name, oct(member.mode))
print('factory archive ownership and write permissions verified')
PY

mkdir "$TMP_ROOT/unpacked"
tar -xzf "$TMP_ROOT/package.tar.gz" -C "$TMP_ROOT/unpacked"
python3 - "$TMP_ROOT/unpacked/gateway-factory-defaults/edge-package-manifest.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as fh:
    manifest = json.load(fh)

required = {item["binary"]: item["version"] for item in manifest["requiredDrivers"]}
components = {item["binary"]: item["version"] for item in manifest["components"]}
assert required["KY-EMS"] == "2.0.9-compact", required
assert components["KY-EMS"] == "2.0.9-compact", components
assert manifest['qtDataSource'] == 'legacy-bridge'
for binary in ("SystemMonitor", "MqttDriver", "MqttForwarder", "pointctl", "QtDisplayBridge"):
    assert required[binary] == "1.0", required
    assert components[binary] == "1.0", components
print("factory package component version test passed")
PY
for watchdog_file in gateway-health-watchdog.sh gateway-health-watchdog.service gateway-health-watchdog.default; do
  [ -f "$TMP_ROOT/unpacked/gateway-factory-defaults/deploy/$watchdog_file" ]
done

GATEWAY_HOME="$TMP_ROOT/gateway" \
INIT_WORK_DIR="$TMP_ROOT/init-work" \
INSTALL_SYSTEMD=0 \
sh "$ROOT_DIR/deploy/production-init.sh" \
  --auto \
  --package "$TMP_ROOT/package.tar.gz" \
  --runtime-mode gateway \
  --package-profile project \
  --machine-code TEST_FACTORY_PACKAGE \
  --no-mqtt-tls \
  --no-start \
  --no-smoke \
  --no-direct-maintenance

for binary in SystemMonitor MqttDriver MqttForwarder pointctl QtDisplayBridge; do
  [ -x "$TMP_ROOT/gateway/bin/$binary" ]
done
[ -x "$TMP_ROOT/gateway/ky-ems/KY-EMS" ]
[ -x "$TMP_ROOT/gateway/bin/gateway-health-watchdog.sh" ]

python3 - "$TMP_ROOT/gateway/bin/offline-runtime-upgrade.py" \
  "$TMP_ROOT/gateway/bin/runtime-upgrade-guard.py" "$ROOT_DIR/deploy/runtime-upgrade-guard.py" <<'PY'
import ast
from pathlib import Path
import sys
tree = ast.parse(Path(sys.argv[1]).read_text())
policy = [node.value.value for node in tree.body if isinstance(node, ast.Assign)
          and any(isinstance(t, ast.Name) and t.id == 'CORE_TEST_APPLY_ALLOWED' for t in node.targets)]
assert policy == [False], policy
assert Path(sys.argv[2]).read_bytes() == Path(sys.argv[3]).read_bytes()
print('external production init installed disabled core apply and unchanged guard')
PY

smoke_output="$TMP_ROOT/production-smoke.out"
GATEWAY_HOME="$TMP_ROOT/gateway" \
APP_CONFIG="$TMP_ROOT/gateway/config/runtime/apps/mqtt-service.json" \
MONITOR_CONFIG="$TMP_ROOT/gateway/config/runtime/apps/monitor-service.json" \
EDGE_PACKAGE_MANIFEST="$TMP_ROOT/gateway/config/runtime/edge-package-manifest.json" \
sh "$ROOT_DIR/deploy/production-smoke-test.sh" >"$smoke_output" 2>&1 || true
grep -F "[PASS] KY-EMS executable: $TMP_ROOT/gateway/ky-ems/KY-EMS" "$smoke_output"

echo "factory package external production init test passed"

printf 'selected native SCADA renderer\n' > "$TMP_ROOT/KY-SCADA"
EDGE_PACKAGE_BUILD_DIR="$TMP_ROOT/source/build-aarch64" \
  sh "$TMP_ROOT/source/deploy/build-factory-package.sh" "$TMP_ROOT/selected.tar.gz" \
  --profile project --manifest "$TMP_ROOT/manifest.json" --qt-binary "$TMP_ROOT/KY-SCADA"
mkdir "$TMP_ROOT/selected"
tar -xzf "$TMP_ROOT/selected.tar.gz" -C "$TMP_ROOT/selected"
python3 - "$TMP_ROOT" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
payload = root / 'selected/gateway-factory-defaults'
selected = (root / 'KY-SCADA').read_bytes()
assert (payload / 'ky-ems/KY-EMS').read_bytes() == selected
assert (root / 'source/ky-ems/KY-EMS').read_bytes() == b'test\n'
manifest = json.loads((payload / 'edge-package-manifest.json').read_text(encoding='utf-8'))
qt = next(item for item in manifest['components'] if item['binary'] == 'KY-EMS')
assert qt['sha256'] == hashlib.sha256(selected).hexdigest(), qt
print('selected Qt artifact and manifest hash verified; source binary unchanged')
PY
EDGE_PACKAGE_BUILD_DIR="$TMP_ROOT/source/build-aarch64" \
  sh "$TMP_ROOT/source/deploy/build-factory-package.sh" "$TMP_ROOT/native.tar.gz" \
  --profile project --manifest "$TMP_ROOT/manifest.json" --qt-binary "$TMP_ROOT/KY-SCADA" \
  --qt-data-source native-point-store
mkdir "$TMP_ROOT/native"
tar -xzf "$TMP_ROOT/native.tar.gz" -C "$TMP_ROOT/native"
python3 - "$TMP_ROOT" <<'PY'
import configparser
import json
from pathlib import Path
import sys
root = Path(sys.argv[1])
payload = root / 'native/gateway-factory-defaults'
unit = configparser.ConfigParser(strict=False, interpolation=None)
unit.read(str(payload / 'deploy/ky-ems.service'))
assert unit['Service']['ExecStart'].endswith('/gateway-qt-native-run.sh')
assert not unit['Unit'].get('Requires')
assert 'qt-display-bridge' not in unit['Unit']['After']
assert (payload / 'deploy/ky-ems.service').read_bytes() == (root / 'source/deploy/ky-ems-native.service.in').read_bytes()
assert 'Requires=qt-display-bridge.service' in (root / 'source/deploy/ky-ems.service').read_text()
manifest = json.loads((payload / 'edge-package-manifest.json').read_text())
assert manifest['qtDataSource'] == 'native-point-store'
assert (root / 'gateway/bin/gateway-qt-native-run.sh').is_file()
print('explicit native data source stages bridge-free unit; legacy source unchanged')
PY
GATEWAY_HOME="$TMP_ROOT/native-gateway" INIT_WORK_DIR="$TMP_ROOT/native-init-work" INSTALL_SYSTEMD=0 \
  sh "$ROOT_DIR/deploy/production-init.sh" --auto --package "$TMP_ROOT/native.tar.gz" \
  --runtime-mode gateway --package-profile project --machine-code TEST_FACTORY_NATIVE \
  --no-mqtt-tls --no-start --no-smoke --no-direct-maintenance
test -x "$TMP_ROOT/native-gateway/bin/gateway-qt-native-run.sh"
cmp "$ROOT_DIR/deploy/gateway-qt-native-run.sh" "$TMP_ROOT/native-gateway/bin/gateway-qt-native-run.sh"
cmp "$ROOT_DIR/deploy/gateway-qt-run.sh" "$TMP_ROOT/native-gateway/bin/gateway-qt-run.sh"
if sh "$TMP_ROOT/source/deploy/build-factory-package.sh" "$TMP_ROOT/native-missing.tar.gz" \
    --profile project --manifest "$TMP_ROOT/manifest.json" --qt-data-source native-point-store; then
  echo 'native data source must require explicitly selected binary' >&2
  exit 1
fi
[ ! -e "$TMP_ROOT/native-missing.tar.gz" ]
if sh "$TMP_ROOT/source/deploy/build-factory-package.sh" "$TMP_ROOT/native-typo.tar.gz" \
    --qt-data-source native; then
  echo 'invalid native data source must reject packaging' >&2
  exit 1
fi
[ ! -e "$TMP_ROOT/native-typo.tar.gz" ]
if sh "$TMP_ROOT/source/deploy/build-factory-package.sh" "$TMP_ROOT/missing.tar.gz" \
    --profile project --manifest "$TMP_ROOT/manifest.json" --qt-binary "$TMP_ROOT/missing"; then
  echo 'missing selected Qt artifact must reject packaging' >&2
  exit 1
fi
[ ! -e "$TMP_ROOT/missing.tar.gz" ]

# 源树保留带屏件，无屏项目和基础包都不能复制它，也不能只从清单里删掉名字。
printf '%s\n' '{"requiredDrivers":[]}' > "$TMP_ROOT/headless.json"
builder="$TMP_ROOT/source/deploy/build-factory-package.sh"
for profile in base project; do
  sh "$builder" --profile "$profile" --manifest "$TMP_ROOT/headless.json" --out "$TMP_ROOT/$profile.tar.gz"
  python3 - "$TMP_ROOT/$profile.tar.gz" <<'PY'
import json
import sys
import tarfile

with tarfile.open(sys.argv[1]) as package:
    assert all('ky-ems' not in member.name.split('/') for member in package)
    manifest = json.load(package.extractfile('gateway-factory-defaults/edge-package-manifest.json'))
    assert 'qtDataSource' not in manifest
    assert {item['binary'] for item in manifest['components']} == {
        'SystemMonitor', 'MqttDriver', 'MqttForwarder', 'pointctl'}
PY
done

reject_headless() {
  reason=$1
  shift
  result=0
  sh "$builder" --profile project --manifest "$TMP_ROOT/headless.json" --out "$TMP_ROOT/rejected.tar.gz" \
    "$@" 2>"$TMP_ROOT/reason" || result=$?
  [ "$result" -ne 0 ] && [ ! -e "$TMP_ROOT/rejected.tar.gz" ] || exit 1
  grep -F "$reason" "$TMP_ROOT/reason"
}
conflict='explicit Qt input requires KY-EMS'
reject_headless "$conflict" --qt-binary "$TMP_ROOT/KY-SCADA"
reject_headless "$conflict" --qt-binary "$TMP_ROOT/source/ky-ems"
reject_headless "$conflict" --qt-data-source legacy-bridge
# dash 给函数临时赋值时，子进程可能收不到变量。显式导出，并将影响限制在子进程。
(export EDGE_PACKAGE_QT_BINARY="$TMP_ROOT/KY-SCADA"; reject_headless "$conflict")
(export EDGE_PACKAGE_QT_DIR="$TMP_ROOT/source/ky-ems"; reject_headless "$conflict")
# 所有负例都检查退出值、拒绝原因和输出文件，避免其他早期失败冒充反例命中。
python3 - "$TMP_ROOT" <<'PY'
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

root = Path(sys.argv[1])
source = root / "source"
builder = source / "deploy/build-factory-package.sh"
manifest = root / "selection.json"
output = root / "checked.tar.gz"
head = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"]).decode().strip()
total = 0


def package(data="{}", reason=None, screen=False, dirty=False, **settings):
    global total
    manifest.write_text(data, encoding="utf-8")
    command = ["sh", str(builder), "--profile", "project", "--manifest", str(manifest), "--out", str(output)]
    result = subprocess.run(command, env=dict(os.environ, **settings), text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    if reason:
        if not result.returncode or output.exists() or reason not in result.stdout:
            raise AssertionError((data, reason, result.returncode, result.stdout))
    else:
        if result.returncode:
            raise AssertionError(result.stdout)
        with tarfile.open(output) as archive:
            selected = json.load(archive.extractfile("gateway-factory-defaults/edge-package-manifest.json"))
            assert selected["sourceCommit"] == head and selected["sourceDirty"] is dirty
            items = {item["binary"]: item["version"] for item in selected["components"]}
            assert ("KY-EMS" in items) == screen
            if screen:
                assert items["KY-EMS"] == "2.1" and "QtDisplayBridge" in items
        output.unlink()
    total += 1


screen = '[{"binary":"KY-EMS","version":"2.1"}]'
for field in ("requiredDrivers", "components", "runtimeComponents"):
    for left, right in (("[]", screen), (screen, "[]")):
        package('{"%s":%s,"%s":%s}' % (field, left, field, right), "duplicate key")
    for value in (None, False, 0, "KY-EMS", {"binary": "KY-EMS"}):
        package(json.dumps({field: value}), "must be an array")
    for item in (None, 42, True, [], {}, "", "../KY-EMS", {"binary": []},
                 {"name": "pointctl", "binary": "KY-EMS"}, {"binary": "KY-EMS", "version": 1},
                 {"binary": "KY-EMS", "required": False}):
        package(json.dumps({field: [item]}), "invalid factory manifest")
    package('{"%s":%s}' % (field, screen), screen=True)
package('{"metadata":[{"a":1,"a":2}]}', "duplicate key")
package('{"components":[{"binary":"KY-EMS","binary":"pointctl"}]}', "duplicate key")
package('{"components":["KY-EMS","KY-EMS"]}', "duplicate component")
package('{"components":[{"binary":"KY-EMS","version":"1"}],"runtimeComponents":%s}' % screen,
        "conflicting version")
package('{"components":["KY-EMS"],"requiredDrivers":%s}' % screen, screen=True)
print("manifest matrix", total)

# 有意允许已知的夹具改动，让负例到达文件检查，不能被 Git 脏树拒绝提前截断。
templates = source / "config/templates"
templates.mkdir()
extra = templates / ".added"
allowed = {"ALLOW_DIRTY_SOURCE": "1"}
extra.write_bytes(b"\x7fELF")
package(reason="unlisted ELF in headless project", **allowed)
extra.write_bytes(b"#!/bin/sh\nexit 0\n")
extra.chmod(0o755)
package(reason="unexpected executable permissions", **allowed)
extra.chmod(0o644)
second = templates / ".second"
os.link(extra, second)
package(reason="unexpected hard link", **allowed)
second.unlink()
extra.unlink()
extra.symlink_to("missing")
package(reason="unexpected link", **allowed)
extra.unlink()
os.mkfifo(extra)
package(reason="unexpected special file", **allowed)
extra.unlink()
component = source / "build-aarch64/pointctl"
component.rename(second)
component.symlink_to(second)
package(reason="unexpected link", **allowed)
component.unlink()
second.rename(component)
templates.rmdir()
print("file matrix", total)

external = root / "external"
shutil.copytree(source / "build-aarch64", external)
outside = {"EDGE_PACKAGE_BUILD_DIR": str(source / "../external")}
package()
package(**outside)
package(reason="expected a dedicated build directory", EDGE_PACKAGE_BUILD_DIR=str(source / "config"))
change = source / "config/generic-scada-widgets.json"
original = change.read_bytes()
change.write_bytes(original + b"\n")
package(reason="uncommitted source")
package(reason="uncommitted source", **outside)
package(dirty=True, **outside, **allowed)
change.write_bytes(original)
qt = source / "ky-ems/KY-EMS"
qt.write_bytes(b"changed\n")
package('{"components":%s}' % screen, "uncommitted source")
qt.write_bytes(b"test\n")
commands = root / "commands"
commands.mkdir()
shim = commands / "git"
real = shutil.which("git")
for action in ("status", "rev-parse", "all"):
    shim.write_text('#!/bin/sh\nif [ "$3" = "$FAIL" ] || [ "$FAIL" = all ]; then exit 128; fi\n'
                    'exec "$REAL_GIT" "$@"\n')
    shim.chmod(0o755)
    package(reason="cannot verify factory Git source", PATH=str(commands) + os.pathsep + os.environ["PATH"],
            FAIL=action, REAL_GIT=real, **allowed)
(source / ".git").rename(root / "saved-git")
package(reason="cannot verify factory Git source", **allowed)
(root / "saved-git").rename(source / ".git")
package()
print("all manifest, file and Git checks passed", total)
PY
printf 'test\n' | cmp - "$TMP_ROOT/source/ky-ems/KY-EMS"
