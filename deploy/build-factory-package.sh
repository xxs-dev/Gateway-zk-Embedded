#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT_DIR=$(realpath -e -- "$SCRIPT_DIR/..")
OUT="$ROOT_DIR/gateway-factory-defaults.tar.gz"
PACKAGE_PROFILE="${PACKAGE_PROFILE:-full}"
EDGE_PACKAGE_MANIFEST="${EDGE_PACKAGE_MANIFEST:-}"
COMPONENT_VERSION="${COMPONENT_VERSION:-1.0}"
EDGE_TOOLCHAIN_ID="${EDGE_TOOLCHAIN_ID:-unknown}"
EDGE_PACKAGE_BUILD_DIR="${EDGE_PACKAGE_BUILD_DIR:-}"
QT_INPUT=false
if [ -n "${EDGE_PACKAGE_QT_BINARY:-}${EDGE_PACKAGE_QT_DATA_SOURCE:-}${EDGE_PACKAGE_QT_DIR:-}${EDGE_PACKAGE_KY_EMS_DIR:-}" ]; then
  QT_INPUT=true
fi
EDGE_PACKAGE_QT_BINARY="${EDGE_PACKAGE_QT_BINARY:-}"
EDGE_PACKAGE_QT_DATA_SOURCE="${EDGE_PACKAGE_QT_DATA_SOURCE:-legacy-bridge}"
ALLOW_DIRTY_SOURCE="${ALLOW_DIRTY_SOURCE:-0}"
# Public half of the OTA signing key (see doc/评审/OTA签名说明.md); shipped as
# ota/ota.pub and installed to /etc/modbus-gateway/ota.pub by install-factory-config.sh.
OTA_SIGNING_PUBKEY="${OTA_SIGNING_PUBKEY:-}"
TMP_DIR=""
OUT_TMP=""

usage() {
  cat >&2 <<'EOF'
Usage: build-factory-package.sh [OUT] [--profile base|project|full] [--manifest FILE] [--out OUT] [--ota-pubkey FILE] [--qt-binary FILE] [--qt-data-source legacy-bridge|native-point-store]

  --ota-pubkey FILE  OTA signature public key (PEM) to ship; env OTA_SIGNING_PUBKEY.
                     Without it, devices reject every OTA until ota.pub is provisioned.
  --qt-binary FILE   Selected AArch64 Qt executable (e.g. KY-SCADA), packaged as
                     ky-ems/KY-EMS; env EDGE_PACKAGE_QT_BINARY. Source stays unchanged.
  --qt-data-source  Default legacy-bridge retains the old SysV/XML dependency.
                     native-point-store requires an explicitly selected compatible
                     Qt binary and stages a bridge-free ky-ems.service.

Profiles:
  base     Package SystemMonitor, MqttDriver, MqttForwarder and pointctl.
  project  Package base components plus drivers listed in edge-package-manifest.json.
  full     Package all current drivers and tools; default for backward compatibility.

Components default to version 1.0. A project manifest may declare a component-specific
version, for example KY-EMS 2.0.9-compact, and that version is preserved.
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile)
      [ "$#" -ge 2 ] || { echo "--profile requires a value" >&2; exit 2; }
      PACKAGE_PROFILE="$2"
      shift 2
      ;;
    --manifest)
      [ "$#" -ge 2 ] || { echo "--manifest requires a value" >&2; exit 2; }
      EDGE_PACKAGE_MANIFEST="$2"
      shift 2
      ;;
    --out)
      [ "$#" -ge 2 ] || { echo "--out requires a value" >&2; exit 2; }
      OUT="$2"
      shift 2
      ;;
    --ota-pubkey)
      [ "$#" -ge 2 ] || { echo "--ota-pubkey requires a value" >&2; exit 2; }
      OTA_SIGNING_PUBKEY="$2"
      shift 2
      ;;
    --qt-binary)
      [ "$#" -ge 2 ] && [ -n "$2" ] || { echo "--qt-binary requires a value" >&2; exit 2; }
      QT_INPUT=true
      EDGE_PACKAGE_QT_BINARY="$2"
      shift 2
      ;;
    --qt-data-source)
      [ "$#" -ge 2 ] || { echo "--qt-data-source requires a value" >&2; exit 2; }
      QT_INPUT=true
      EDGE_PACKAGE_QT_DATA_SOURCE="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    --*)
      echo "unsupported factory package option: $1" >&2
      exit 2
      ;;
    *)
      OUT="$1"
      shift
      ;;
  esac
done

case "$PACKAGE_PROFILE" in
  base|project|full) ;;
  *) echo "invalid profile: $PACKAGE_PROFILE" >&2; usage; exit 2 ;;
esac

case "$EDGE_PACKAGE_QT_DATA_SOURCE" in
  legacy-bridge) ;;
  native-point-store)
    [ -n "$EDGE_PACKAGE_QT_BINARY" ] || { echo "native-point-store requires --qt-binary" >&2; exit 2; }
    ;;
  *) echo "invalid Qt data source: $EDGE_PACKAGE_QT_DATA_SOURCE" >&2; exit 2 ;;
esac

# 保留原路径和软链检查，只给短横线开头的相对路径加上当前目录前缀。
case "$OUT" in -*) OUT="./$OUT" ;; esac
case "$OTA_SIGNING_PUBKEY" in -*) OTA_SIGNING_PUBKEY="./$OTA_SIGNING_PUBKEY" ;; esac
case "$EDGE_PACKAGE_QT_BINARY" in -*) EDGE_PACKAGE_QT_BINARY="./$EDGE_PACKAGE_QT_BINARY" ;; esac
case "$EDGE_PACKAGE_MANIFEST" in -*) EDGE_PACKAGE_MANIFEST="./$EDGE_PACKAGE_MANIFEST" ;; esac
COMPONENT_BUILD_DIR=$(realpath -e -- "${EDGE_PACKAGE_BUILD_DIR:-$ROOT_DIR/build-aarch64}")
[ -d "$COMPONENT_BUILD_DIR" ] || { echo "component build directory not found" >&2; exit 2; }
QT_BINARY="${EDGE_PACKAGE_QT_BINARY:-$ROOT_DIR/ky-ems/KY-EMS}"

cleanup() {
  [ -z "$OUT_TMP" ] || rm -f -- "$OUT_TMP"
  [ -z "$TMP_DIR" ] || rm -rf -- "$TMP_DIR"
}

trap cleanup EXIT INT TERM

if ! command -v tar >/dev/null 2>&1; then
  echo "tar command not found" >&2
  exit 1
fi

validate_manifest() {
  # 只读取一次调用方的清单。选择结果、版本和原有元数据一起交给最终清单生成步骤。
  python3 - "$1" "$TMP_DIR/selection.json" "$EDGE_PACKAGE_QT_DATA_SOURCE" <<'PY'
import hashlib
import json
import re
import sys


def reject(reason):
    raise SystemExit("invalid factory manifest: " + reason)


def unique(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            reject("duplicate key " + key)
        result[key] = value
    return result


def valid(value):
    return isinstance(value, str) and re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.-]{0,254}', value)


with open(sys.argv[1], encoding="utf-8") as source:
    data = json.load(source, object_pairs_hook=unique, parse_constant=reject)
if not isinstance(data, dict) or data.get("packageProfile", "project") != "project":
    reject("expected project object")
declarations = {}
for key in ("requiredDrivers", "components", "runtimeComponents"):
    items = data.get(key, [])
    if not isinstance(items, list):
        reject(key + " must be an array")
    seen = set()
    for item in items:
        if isinstance(item, str):
            item = {"binary": item}
        if not isinstance(item, dict):
            reject("invalid entry in " + key)
        names = [item[field] for field in ("binary", "name", "id") if field in item]
        if not names or not all(valid(name) for name in names) or len(set(names)) != 1:
            reject("invalid or conflicting component name in " + key)
        name = names[0]
        if name.lower().replace("-", "").replace("_", "") == "directagent":
            reject("retired standalone maintenance agent is not allowed in factory package manifest: " + name)
        if name in seen:
            reject("duplicate component in " + key)
        seen.add(name)
        if "version" in item and not (isinstance(item["version"], str) and
                re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.+-]*', item["version"])):
            reject("invalid version for " + name)
        if item.get("required", True) is not True or item.get("enabled", True) is not True:
            reject("project selection requires enabled components")
        path = "ky-ems/KY-EMS" if name == "KY-EMS" else "build-aarch64/" + name
        if item.get("path", path) != path:
            reject("conflicting path for " + name)
        if "sizeBytes" in item and (type(item["sizeBytes"]) is not int or item["sizeBytes"] <= 0):
            reject("invalid size for " + name)
        if "sha256" in item and not (isinstance(item["sha256"], str) and
                re.fullmatch(r'[a-f0-9]{64}', item["sha256"])):
            reject("invalid digest for " + name)
        previous = declarations.setdefault(name, {})
        for field, value in item.items():
            if field in previous and previous[field] != value:
                reject("conflicting " + field + " for " + name)
            previous[field] = value
if "qtDataSource" in data and ("KY-EMS" not in declarations or data["qtDataSource"] != sys.argv[3]):
    reject("qtDataSource requires KY-EMS and a matching data source")
snapshot = json.dumps([data, declarations], allow_nan=False).encode("utf-8")
with open(sys.argv[2], "xb") as target:
    target.write(snapshot)
print(("true" if "KY-EMS" in declarations else "false") + ":" + hashlib.sha256(snapshot).hexdigest())
PY
}

finalize_package_manifest() {
  out="$1"
  profile="$2"
  payload_root="$3"
  required_bins="$4"
  packaged_bins="$5"
  source_commit="$6"
  source_dirty="$7"
  if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 command not found, cannot generate verifiable package manifest" >&2
    exit 2
  fi
  python3 - "$out" "$profile" "$payload_root" "$required_bins" "$packaged_bins" \
    "$source_commit" "$source_dirty" "$COMPONENT_VERSION" "$EDGE_TOOLCHAIN_ID" "$EDGE_PACKAGE_QT_DATA_SOURCE" \
    "$TMP_DIR/selection.json" <<'PY'
import datetime
import hashlib
import json
import os
import sys

(
    output,
    profile,
    payload_root,
    required_raw,
    packaged_raw,
    source_commit,
    source_dirty_raw,
    component_version,
    toolchain_id,
    qt_data_source,
    selection,
) = sys.argv[1:]

manifest, declarations = {}, {}
if profile == "project":
    with open(selection, encoding="utf-8") as source:
        manifest, declarations = json.load(source)


def component_version_for(binary):
    return declarations.get(binary, {}).get("version", component_version)


required = list(dict.fromkeys(required_raw.split()))
packaged = list(dict.fromkeys(packaged_raw.split()))
if qt_data_source == 'native-point-store' and 'KY-EMS' not in packaged:
    raise SystemExit('native-point-store requires KY-EMS in the package selection')
if 'KY-EMS' in packaged:
    manifest['qtDataSource'] = qt_data_source
else:
    manifest.pop('qtDataSource', None)
components = []
for binary in packaged:
    relative = os.path.join("ky-ems", "KY-EMS") if binary == "KY-EMS" else os.path.join("build-aarch64", binary)
    path = os.path.join(payload_root, relative)
    if not os.path.isfile(path):
        raise SystemExit(f"packaged component is missing while finalizing manifest: {relative}")
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(chunk)
    declared = declarations.get(binary, {})
    if ("sha256" in declared and declared["sha256"] != digest.hexdigest()) or (
            "sizeBytes" in declared and declared["sizeBytes"] != os.path.getsize(path)):
        raise SystemExit("component does not match factory manifest: " + binary)
    components.append({
        "binary": binary,
        "name": binary,
        "version": component_version_for(binary),
        "required": binary in required,
        "path": relative.replace(os.sep, "/"),
        "sizeBytes": os.path.getsize(path),
        "sha256": digest.hexdigest(),
    })

widget_path = os.path.join(payload_root, "config/generic-scada-widgets.json")
with open(widget_path, "rb") as fh:
    widget_bytes = fh.read()

manifest.update({
    "schemaVersion": "1.1",
    "packageVersion": component_version,
    "createdAt": datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z"),
    "createdBy": "build-factory-package.sh",
    "packageProfile": profile,
    "sourceCommit": source_commit,
    "sourceDirty": source_dirty_raw == "true",
    "toolchain": toolchain_id,
    "requiredDrivers": [
        {"binary": binary, "name": binary, "version": component_version_for(binary)}
        for binary in required
    ],
    "components": components,
    "resources": {
        "config/generic-scada-widgets.json": {
            "sha256": hashlib.sha256(widget_bytes).hexdigest(),
            "sizeBytes": len(widget_bytes),
        }
    },
})
tmp = output + ".tmp"
with open(tmp, "w", encoding="utf-8", newline="\n") as fh:
    json.dump(manifest, fh, ensure_ascii=False, indent=2)
    fh.write("\n")
os.replace(tmp, output)
PY
}

# 计算时读已脱敏的应用。发布时另从原始声明和工厂应用取并集，不能只比较两份派生名单。
package_components() {
  python3 - "$TMP_DIR/gateway-factory-defaults/config/factory" "$PACKAGE_PROFILE" \
    "$TMP_DIR/selection.json" "$COMPONENT_BUILD_DIR" "$QT_BINARY" "$ROOT_DIR/config/factory" \
    "$SOURCE_COMMIT" "$SOURCE_DIRTY" "$COMPONENT_VERSION" "$1" "$SELECTION_SHA" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
import tarfile

factory, profile, selection, build, qt, source, commit, dirty, version, archive, selection_sha = sys.argv[1:]
base = "SystemMonitor MqttDriver MqttForwarder pointctl".split()
full = ("ModbusRtu Dlt645Driver DioDriver CanDriver IecDriver MqttDriver MqttForwarder EventEngine "
        "ComputeEngine EmsParityCheck EmsClusterCoordinator SystemMonitor pointctl memory_point_store_migrate").split()
optional = "LocalDisplay QtDisplayBridge CameraService stress_runner".split()
ems = "ComputeEngine EmsParityCheck EmsClusterCoordinator".split()


def requires_ems(directory):
    apps = Path(directory) / "runtime/apps"
    needed = False
    for path in sorted(apps.iterdir()):
        if path.suffix != ".json" or path.name == "agc-avc-service.json":
            continue

        def check(condition):
            if not condition:
                raise SystemExit("invalid factory application: " + path.name)

        with path.open(encoding="utf-8") as stream:
            data = json.load(stream)
        check(isinstance(data, dict))
        compute = data.get("computeEngine", {})
        check(isinstance(compute, dict) and type(compute.get("enabled", False)) is bool)
        rules = compute.get("rules", [])
        check(isinstance(rules, list))
        for rule in rules:
            check(isinstance(rule, dict) and type(rule.get("enabled", True)) is bool)
            script = rule.get("script", {})
            check(isinstance(script, dict) and isinstance(script.get("type", ""), str))
            if compute.get("enabled") and rule.get("enabled", True) and script.get("type", "").lower() == "graphems":
                needed = True
    return needed


declarations = {}
extra = []
if profile == "full":
    extra = [name for name in optional if (Path(build) / name).is_file()]
    if Path(qt).is_file():
        extra.append("KY-EMS")
if profile == "project":
    snapshot = Path(selection).read_bytes()
    if hashlib.sha256(snapshot).hexdigest() != selection_sha:
        raise SystemExit("factory selection changed")
    raw, declarations = json.loads(snapshot)

if not archive:
    required = list(full if profile == "full" else base)
    if profile == "project":
        required.extend(declarations)
        if requires_ems(factory):
            required.extend(ems)
        if "KY-EMS" in declarations:
            required.append("QtDisplayBridge")
    required = list(dict.fromkeys(required))
    print(" ".join(required))
    print(" ".join(required + extra))
    sys.exit(0)

expected = set(base)
if profile == "full":
    expected.update(full)
if profile == "project":
    for field in ("requiredDrivers", "components", "runtimeComponents"):
        for item in raw.get(field, []):
            expected.add(item if isinstance(item, str) else next(item[k] for k in ("binary", "name", "id") if k in item))
    if "KY-EMS" in expected:
        expected.add("QtDisplayBridge")
    if requires_ems(source):
        expected.update(ems)


def verify(condition):
    if not condition:
        raise SystemExit("factory archive does not match required inputs")


with tarfile.open(archive, "r:gz") as package:
    prefix = "gateway-factory-defaults/"
    manifest_name = prefix + "edge-package-manifest.json"
    members = {m.name: m for m in package}
    verify(len(members) == len(package.getmembers()) and members[manifest_name].isfile())
    manifest = json.load(package.extractfile(manifest_name))
    verify(manifest["packageProfile"] == profile and manifest["sourceCommit"] == commit
           and manifest["sourceDirty"] is (dirty == "true"))
    for field, names in (("requiredDrivers", expected), ("components", expected.union(extra))):
        items = manifest[field]
        verify(len(items) == len(names) and {item["binary"] for item in items} == names)
        for item in items:
            name = item["binary"]
            verify(item["name"] == name and item["version"] == declarations.get(name, {}).get("version", version))
            if field == "components":
                path = "ky-ems/KY-EMS" if name == "KY-EMS" else "build-aarch64/" + name
                original = Path(qt) if name == "KY-EMS" else Path(build) / name
                member = members[prefix + path]
                verify(item["path"] == path and item["required"] is (name in expected) and member.isfile())
                verify(item["sizeBytes"] == member.size == original.stat().st_size)
                verify(item["sha256"] == hashlib.sha256(original.read_bytes()).hexdigest()
                       == hashlib.sha256(package.extractfile(member).read()).hexdigest())
print("verified")
PY
}

assert_no_retired_maintenance_agent() {
  root="$1"
  [ -e "$root" ] || return 0
  found=$(find "$root" -type f -print | grep -Ei '(^|/)direct[-_]?agent([^/]*)$' || true)
  if [ -n "$found" ]; then
    echo "retired standalone maintenance agent artifact is not allowed in factory packages:" >&2
    printf '%s\n' "$found" >&2
    exit 2
  fi
}

# 复制前查来源，写归档前固定全树，发布前再逐项核对暂存树和归档。
check_headless() {
  [ "$PACKAGE_PROFILE" = project ] && [ "$QT_SELECTED" = false ] || return 0
  python3 - "$1" "$ROOT_DIR" "$COMPONENT_BUILD_DIR" "$TMP_DIR" "$2" "$OTA_SIGNING_PUBKEY" <<'PY'
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tarfile

phase, source, build, temporary, argument, public_key = sys.argv[1:]
source, build, temporary = map(Path, (source, build, temporary))
root = temporary / "gateway-factory-defaults"
inventory = temporary / "inventory.json"
scripts = ("offline-runtime-upgrade.py", "runtime-upgrade-guard.py",
           "ota-health-result.py", "production_role_policy.py")


def reject(reason, path):
    raise SystemExit(reason + " in headless project: " + str(path))


def inspect(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode):
        reject("unexpected link", path)
    if not stat.S_ISDIR(info.st_mode):
        if not stat.S_ISREG(info.st_mode):
            reject("unexpected special file", path)
        if info.st_nlink != 1:
            reject("unexpected hard link", path)
    return info.st_mode


def walk(path):
    mode = inspect(path)
    yield path, mode
    if stat.S_ISDIR(mode):
        for entry in path.iterdir():
            yield from walk(entry)


def digest(stream):
    result = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b""):
        result.update(chunk)
    return result.hexdigest()


def original(path):
    if not stat.S_ISREG(inspect(path)):
        reject("expected regular file", path)
    with path.open("rb") as stream:
        return digest(stream)


if phase == "sources":
    # cp 会解引用单个软链，还可能拆散硬链接。配置脱敏前也必须检查。
    inspect(source / "config")
    inspect(source / "deploy")
    for directory in ("factory", "templates", "examples"):
        path = source / "config" / directory
        if path.exists() or path.is_symlink():
            for _ in walk(path):
                pass
    for path in (source / "deploy").iterdir():
        if not path.name.startswith("."):
            inspect(path)
    for path in (source / "config/README.md", source / "config/generic-scada-widgets.json"):
        if path.exists() or path.is_symlink():
            inspect(path)
    if public_key:
        inspect(Path(public_key))
    sys.exit(0)

if phase == "components":
    expected = {}
    for name in scripts:
        path = source / "deploy" / name
        original(path)
        raw = path.read_bytes()
        if name == "offline-runtime-upgrade.py":
            lines = raw.splitlines(keepends=True)
            if len(lines) < 46 or lines[45].rstrip(b"\r\n") != b"CORE_TEST_APPLY_ALLOWED = True":
                reject("unexpected lifecycle policy", path)
            lines[45] = lines[45].replace(b"True", b"False")
            raw = b"".join(lines)
        expected["deploy/" + name] = hashlib.sha256(raw).hexdigest()
    for name in argument.split():
        expected["build-aarch64/" + name] = original(build / name)
    with (temporary / "executables.json").open("x", encoding="utf-8") as stream:
        json.dump(expected, stream)
    sys.exit(0)

with (temporary / "executables.json").open(encoding="utf-8") as stream:
    expected = json.load(stream)
manifest_path = root / "edge-package-manifest.json"
original(manifest_path)
with manifest_path.open(encoding="utf-8") as stream:
    manifest = json.load(stream)
components = set()
for item in manifest["components"]:
    name = item["binary"]
    path = "build-aarch64/" + name
    if (path != item["path"] or path in components or path not in expected or
            item["sha256"] != expected[path] or expected[path] != original(build / name)):
        reject("component source mismatch", path)
    components.add(path)
if components != {path for path in expected if path.startswith("build-aarch64/")}:
    reject("component list mismatch", manifest_path)

entries = {}
for path, mode in walk(root):
    relative = path.relative_to(root).as_posix()
    member = path.relative_to(temporary).as_posix()
    if "ky-ems" in path.relative_to(root).parts:
        reject("unexpected ky-ems directory", path)
    if stat.S_ISDIR(mode):
        entries[member] = [stat.S_IMODE(mode), 0o755, None]
        continue
    if bool(mode & 0o111) != (relative in expected) or mode & 0o7000:
        reject("unexpected executable permissions", path)
    with path.open("rb") as stream:
        if stream.read(4) == b"\x7fELF" and relative not in components:
            reject("unlisted ELF", path)
        stream.seek(0)
        checksum = digest(stream)
    if relative in expected and checksum != expected[relative]:
        reject("executable content mismatch", path)
    entries[member] = [stat.S_IMODE(mode), 0o755 if relative in expected else 0o644, checksum]
if not all(root.name + "/" + path in entries and entries[root.name + "/" + path][2] for path in expected):
    reject("missing executable", root)
if phase == "stage":
    with inventory.open("x", encoding="utf-8") as stream:
        json.dump(entries, stream)
    sys.exit(0)

with inventory.open(encoding="utf-8") as stream:
    if entries != json.load(stream):
        reject("staging changed", root)
with tarfile.open(argument, "r:gz") as archive:
    for member in archive:
        if member.name not in entries or member.uid or member.gid:
            reject("unexpected archive member", member.name)
        _, archive_mode, checksum = entries.pop(member.name)
        if member.mode != archive_mode:
            reject("invalid archive mode", member.name)
        if checksum is None:
            if not member.isdir():
                reject("invalid archive directory", member.name)
        elif (not member.isfile() or member.islnk() or member.issym() or
              digest(archive.extractfile(member)) != checksum):
            reject("invalid archive file", member.name)
if entries:
    reject("missing archive member", next(iter(entries)))
PY
}

source_status() {
  set -- .
  case "$COMPONENT_BUILD_DIR" in
    "$ROOT_DIR") echo "build directory cannot be the source root" >&2; return 2 ;;
    "$ROOT_DIR"/*)
      relative=${COMPONENT_BUILD_DIR#"$ROOT_DIR"/}
      # 仅排除独立构建目录，路径按字面值匹配。跟踪过的目录和源码子树不能被隐藏。
      case "$relative" in
        */*|*[!a-zA-Z0-9_.-]*) echo "invalid in-tree build directory" >&2; return 2 ;;
        build|build-*|cmake-build-*) ;;
        *) echo "expected a dedicated build directory" >&2; return 2 ;;
      esac
      tracked=$(git -C "$ROOT_DIR" ls-files -- "$relative") || return 2
      committed=$(git -C "$ROOT_DIR" ls-tree --name-only HEAD -- "$relative") || return 2
      if [ -n "$tracked$committed" ]; then
        echo "build directory contains tracked source" >&2
        return 2
      fi
      set -- "$@" ":(exclude,literal)$relative"
      ;;
  esac
  git -C "$ROOT_DIR" status --porcelain --untracked-files=normal -- "$@"
}

# 来源不可查时不能推断为干净。带屏时跟踪的预编译件同样参与检查。
source_error() {
  echo "cannot verify factory Git source" >&2
  exit 2
}
command -v git >/dev/null 2>&1 || source_error
source_root=$(git -C "$ROOT_DIR" rev-parse --show-toplevel) || source_error
source_root=$(realpath -e -- "$source_root") || source_error
[ "$source_root" = "$ROOT_DIR" ] || source_error
SOURCE_COMMIT=$(git -C "$ROOT_DIR" rev-parse --verify 'HEAD^{commit}') || source_error
printf '%s\n' "$SOURCE_COMMIT" | grep -Eq '^([0-9a-f]{40}|[0-9a-f]{64})$' || source_error
SOURCE_CHANGES=$(source_status) || source_error
SOURCE_DIRTY=false
[ -z "$SOURCE_CHANGES" ] || SOURCE_DIRTY=true
if [ "$SOURCE_DIRTY" = true ] && [ "$ALLOW_DIRTY_SOURCE" != 1 ]; then
  echo "source tree contains uncommitted source/config changes; commit them or set ALLOW_DIRTY_SOURCE=1 for a non-production package" >&2
  exit 2
fi

TEMP_PARENT=$(realpath -e -- "${TMPDIR:-/tmp}")
TMP_DIR=$(mktemp -d -- "$TEMP_PARENT/gateway-factory-defaults.XXXXXXXX")
mkdir -p -- "$TMP_DIR/gateway-factory-defaults/config"

# 先按同一份暂存清单决定是否带屏，再处理任何 Qt 文件。只有 full 自动选择现有的可选件。
QT_SELECTED=false
SELECTION_SHA=""
if [ "$PACKAGE_PROFILE" = project ]; then
  if [ -z "$EDGE_PACKAGE_MANIFEST" ] || [ ! -f "$EDGE_PACKAGE_MANIFEST" ]; then
    echo "project profile requires --manifest edge-package-manifest.json" >&2
    exit 2
  fi
  selection_info=$(validate_manifest "$EDGE_PACKAGE_MANIFEST") || exit 2
  QT_SELECTED=${selection_info%%:*}
  SELECTION_SHA=${selection_info#*:}
  case "$QT_SELECTED" in true|false) ;; *) echo "invalid factory selection" >&2; exit 2 ;; esac
elif [ "$PACKAGE_PROFILE" = full ] && [ -f "$QT_BINARY" ]; then
  QT_SELECTED=true
fi
if [ "$QT_SELECTED" = false ] && [ "$QT_INPUT" = true ]; then
  echo "explicit Qt input requires KY-EMS in the package selection" >&2
  exit 2
fi
if [ "$QT_SELECTED" = true ] && [ ! -f "$QT_BINARY" ]; then
  echo "required KY-EMS payload missing: $QT_BINARY" >&2
  exit 2
fi

check_headless sources ""
assert_no_retired_maintenance_agent "$ROOT_DIR/config/factory"
assert_no_retired_maintenance_agent "$ROOT_DIR/deploy"

cp -a -- "$ROOT_DIR/config/factory" "$TMP_DIR/gateway-factory-defaults/config/factory"
rm -f -- "$TMP_DIR/gateway-factory-defaults/config/factory/runtime/apps/agc-avc-service.json"
rm -f -- "$TMP_DIR/gateway-factory-defaults/config/factory/runtime/devices/device_agc_avc_virtual.json"
if [ -d "$ROOT_DIR/config/templates" ]; then
  cp -a -- "$ROOT_DIR/config/templates" "$TMP_DIR/gateway-factory-defaults/config/templates"
fi
if [ -d "$ROOT_DIR/config/examples" ]; then
  cp -a -- "$ROOT_DIR/config/examples" "$TMP_DIR/gateway-factory-defaults/config/examples"
fi
if [ -f "$ROOT_DIR/config/README.md" ]; then
  cp -- "$ROOT_DIR/config/README.md" "$TMP_DIR/gateway-factory-defaults/config/README.md"
fi
cp -- "$ROOT_DIR/config/generic-scada-widgets.json" "$TMP_DIR/gateway-factory-defaults/config/generic-scada-widgets.json"
# Keep schema/security settings, but never distribute authentication values.
# Commissioned credentials remain device/site inputs, not package defaults.
python3 "$SCRIPT_DIR/package-credential-stage.py" "$TMP_DIR/gateway-factory-defaults/config"
if [ -d "$ROOT_DIR/deploy" ]; then
  mkdir -p -- "$TMP_DIR/gateway-factory-defaults/deploy"
  for file in "$ROOT_DIR/deploy"/*; do
    name=$(basename -- "$file")
    [ "$name" = "agc-avc@.service" ] && continue
    [ "$name" = "build-agc-avc-runtime-package.sh" ] && continue
    # Operator inventories (SSH/MQTT passwords, enrollment tokens) and key
    # material must never be shipped to devices.
    case "$name" in
      devices.example.csv) ;;
      *.csv|*.key|*.pem|*.p12|*.pfx|*.env|*.secret|*secret*|*.bak|*.orig) continue ;;
    esac
    [ -f "$file" ] && cp -- "$file" "$TMP_DIR/gateway-factory-defaults/deploy/$name"
  done
fi
# Stage only the selected unit; the source and legacy default stay unchanged.
if [ "$EDGE_PACKAGE_QT_DATA_SOURCE" = native-point-store ]; then
  cp -- "$SCRIPT_DIR/ky-ems-native.service.in" "$TMP_DIR/gateway-factory-defaults/deploy/ky-ems.service"
fi
# No factory profile may initiate CORE_NODES test transactions. Preserve the
# guard and saved-state paths; modify only the private staged entry, not source.
python3 "$SCRIPT_DIR/factory-lifecycle-stage.py" \
  "$TMP_DIR/gateway-factory-defaults/deploy" "$TMP_DIR/gateway-factory-defaults/deploy"
if [ -n "$OTA_SIGNING_PUBKEY" ]; then
  [ -f "$OTA_SIGNING_PUBKEY" ] || { echo "OTA public key not found: $OTA_SIGNING_PUBKEY" >&2; exit 2; }
  if grep -q -- 'PRIVATE KEY' "$OTA_SIGNING_PUBKEY" || ! grep -q -- '-----BEGIN PUBLIC KEY-----' "$OTA_SIGNING_PUBKEY"; then
    echo "--ota-pubkey must be a PEM public key (never the signing private key): $OTA_SIGNING_PUBKEY" >&2
    exit 2
  fi
  mkdir -p -- "$TMP_DIR/gateway-factory-defaults/ota"
  cp -- "$OTA_SIGNING_PUBKEY" "$TMP_DIR/gateway-factory-defaults/ota/ota.pub"
  chmod 0644 -- "$TMP_DIR/gateway-factory-defaults/ota/ota.pub"
else
  echo "WARNING: no --ota-pubkey/OTA_SIGNING_PUBKEY given; devices will reject all OTA jobs (ota.requireSignature=true) until /etc/modbus-gateway/ota.pub is provisioned" >&2
fi
# 先确认计算成功，再读两行名单。独立检查传给复制步骤的内容，不能把空输出当成空项目。
lists="$TMP_DIR/components.txt"
package_components "" > "$lists" || { echo "cannot calculate factory components" >&2; exit 2; }
{
  IFS= read -r REQUIRED_BINS && IFS= read -r PACKAGED_BINS
} < "$lists" || { echo "missing factory component lists" >&2; exit 2; }
awk '
  !NF || NR > 2 { exit 1 }
  {
    for (i = 1; i <= NF; i++) {
      if ($i !~ /^[A-Za-z0-9_][A-Za-z0-9_.-]*$/ || seen[NR, $i]++) exit 1
      if (NR == 1) required[i] = $i
      if (NR == 2 && (i in required) && ("@" required[i]) != ("@" $i)) exit 1
    }
    if (NR == 1) count = NF
  }
  END { if (NR != 2 || NF < count) exit 1 }
' "$lists" || { echo "invalid factory component lists" >&2; exit 2; }

mkdir -p -- "$TMP_DIR/gateway-factory-defaults/build-aarch64"
check_headless components "$REQUIRED_BINS"
for bin in $PACKAGED_BINS; do
  [ "$bin" = "KY-EMS" ] && continue
  if [ ! -f "$COMPONENT_BUILD_DIR/$bin" ]; then
    echo "required factory binary missing: $COMPONENT_BUILD_DIR/$bin" >&2
    exit 2
  fi
  cp -- "$COMPONENT_BUILD_DIR/$bin" "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
  chmod 0755 -- "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
done

if [ "$QT_SELECTED" = true ]; then
  QT_STAGE="$TMP_DIR/gateway-factory-defaults/ky-ems"
  mkdir -p -- "$QT_STAGE"
  if [ -d "$ROOT_DIR/ky-ems" ]; then
    cp -a -- "$ROOT_DIR/ky-ems"/. "$QT_STAGE"/
  fi
  if [ -n "$EDGE_PACKAGE_QT_BINARY" ]; then
    cp -- "$QT_BINARY" "$QT_STAGE/KY-EMS"
  fi
  chmod 0755 -- "$QT_STAGE/KY-EMS"
fi

finalize_package_manifest \
  "$TMP_DIR/gateway-factory-defaults/edge-package-manifest.json" \
  "$PACKAGE_PROFILE" \
  "$TMP_DIR/gateway-factory-defaults" \
  "$REQUIRED_BINS" \
  "$PACKAGED_BINS" \
  "$SOURCE_COMMIT" \
  "$SOURCE_DIRTY"

assert_no_retired_maintenance_agent "$TMP_DIR/gateway-factory-defaults"

check_headless stage ""
out_parent=$(dirname -- "$OUT")
mkdir -p -- "$out_parent"
PACKAGE_ARCHIVE="$TMP_DIR/gateway-factory-defaults.tar.gz"
# Root installation must not preserve the build account or writable source modes.
tar --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
  --force-local -C "$TMP_DIR" -czf "$PACKAGE_ARCHIVE" gateway-factory-defaults
tar --force-local -tzf "$PACKAGE_ARCHIVE" >/dev/null
if tar --force-local -tzf "$PACKAGE_ARCHIVE" | grep -Eiq '(^|/)direct[-_]?agent([^/]*)$'; then
  echo "retired standalone maintenance agent was found in generated factory package" >&2
  exit 2
fi
if tar --force-local -tzf "$PACKAGE_ARCHIVE" | grep -Ei '(^|/)(devices\.csv|[^/]*\.(key|p12|pfx)|[^/]*secret[^/]*)$' | grep -v '/devices\.example\.csv$' | grep -q .; then
  echo "operator secrets (devices.csv / private keys / secrets) were found in generated factory package:" >&2
  tar --force-local -tzf "$PACKAGE_ARCHIVE" | grep -Ei '(^|/)(devices\.csv|[^/]*\.(key|p12|pfx)|[^/]*secret[^/]*)$' >&2
  exit 2
fi

OUT_TMP=$(mktemp -- "$OUT.tmp.XXXXXXXX")
cp -- "$PACKAGE_ARCHIVE" "$OUT_TMP"
tar --force-local -tzf "$OUT_TMP" >/dev/null
check_headless archive "$OUT_TMP"
verified=$(package_components "$OUT_TMP") || { echo "factory component verification failed" >&2; exit 2; }
[ "$verified" = verified ] || { echo "missing factory component verification" >&2; exit 2; }
chmod 0644 -- "$OUT_TMP"
mv -f -- "$OUT_TMP" "$OUT"
OUT_TMP=""

echo "factory package created: $OUT"
echo "factory package profile: $PACKAGE_PROFILE"
