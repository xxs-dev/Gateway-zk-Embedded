#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
OUT="$ROOT_DIR/gateway-factory-defaults.tar.gz"
PACKAGE_PROFILE="${PACKAGE_PROFILE:-full}"
EDGE_PACKAGE_MANIFEST="${EDGE_PACKAGE_MANIFEST:-}"
COMPONENT_VERSION="${COMPONENT_VERSION:-1.0}"
EDGE_TOOLCHAIN_ID="${EDGE_TOOLCHAIN_ID:-unknown}"
EDGE_PACKAGE_BUILD_DIR="${EDGE_PACKAGE_BUILD_DIR:-}"
EDGE_PACKAGE_QT_BINARY="${EDGE_PACKAGE_QT_BINARY:-}"
EDGE_PACKAGE_QT_DATA_SOURCE="${EDGE_PACKAGE_QT_DATA_SOURCE:-legacy-bridge}"
ALLOW_DIRTY_SOURCE="${ALLOW_DIRTY_SOURCE:-0}"
# Public half of the OTA signing key (see doc/评审/OTA签名说明.md); shipped as
# ota/ota.pub and installed to /etc/modbus-gateway/ota.pub by install-factory-config.sh.
OTA_SIGNING_PUBKEY="${OTA_SIGNING_PUBKEY:-}"
TMP_DIR="${TMPDIR:-/tmp}/gateway-factory-defaults.$$"
OUT_TMP=""

usage() {
  cat >&2 <<'EOF'
Usage: build-factory-package.sh [OUT] [--profile base|project|full] [--manifest FILE] [--out OUT] [--ota-pubkey FILE] [--qt-binary FILE] [--qt-data-source legacy-bridge|native-point-store]

  --station-root DIR --station-trust PIN   Offline station package; requires --profile project.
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
    --station-root) STATION_ROOT=$2; shift 2 ;;
    --station-trust) STATION_TRUST=$2; shift 2 ;;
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
      [ "$#" -ge 2 ] || { echo "--qt-binary requires a value" >&2; exit 2; }
      EDGE_PACKAGE_QT_BINARY="$2"
      shift 2
      ;;
    --qt-data-source)
      [ "$#" -ge 2 ] || { echo "--qt-data-source requires a value" >&2; exit 2; }
      EDGE_PACKAGE_QT_DATA_SOURCE="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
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

# A station image is independently curated; never add the all-in-one installer or bins.
if [ -n "${STATION_ROOT:-}" ] || [ -n "${STATION_TRUST:-}" ]; then
  [ "$PACKAGE_PROFILE" = project ] && [ -n "${STATION_ROOT:-}" ] && [ -n "${STATION_TRUST:-}" ] || { echo 'station requires --profile project --station-root DIR --station-trust PIN' >&2; exit 2; }
  if [ -n "$EDGE_PACKAGE_MANIFEST$EDGE_PACKAGE_QT_BINARY$OTA_SIGNING_PUBKEY" ] || [ "$EDGE_PACKAGE_QT_DATA_SOURCE" != legacy-bridge ]; then
    echo 'station project cannot include legacy components, OTA or display options' >&2; exit 2
  fi
  python3 -B "$SCRIPT_DIR/factory-lifecycle-stage.py" --station "$STATION_ROOT" "$STATION_TRUST" "$OUT"
  exit $?
fi
# A station app cannot silently enter a legacy package (including a missing manifest).
python3 -B "$SCRIPT_DIR/factory-lifecycle-stage.py" --legacy-check "$ROOT_DIR/config/factory/runtime"
COMPONENT_BUILD_DIR="${EDGE_PACKAGE_BUILD_DIR:-$ROOT_DIR/build-aarch64}"
QT_BINARY="${EDGE_PACKAGE_QT_BINARY:-$ROOT_DIR/ky-ems/KY-EMS}"
if [ -n "$EDGE_PACKAGE_QT_BINARY" ]; then
  [ "$PACKAGE_PROFILE" != base ] || { echo "--qt-binary requires project or full profile" >&2; exit 2; }
  [ -f "$QT_BINARY" ] || { echo "selected Qt executable missing: $QT_BINARY" >&2; exit 2; }
fi

cleanup() {
  [ -z "$OUT_TMP" ] || rm -f "$OUT_TMP"
  rm -rf "$TMP_DIR"
}

trap cleanup EXIT INT TERM

if ! command -v tar >/dev/null 2>&1; then
  echo "tar command not found" >&2
  exit 1
fi

manifest_binaries() {
  manifest="$1"
  [ -n "$manifest" ] && [ -f "$manifest" ] || return 0
  if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 command not found, cannot read manifest: $manifest" >&2
    exit 2
  fi
  python3 - "$manifest" <<'PY'
import json
import sys

with open(sys.argv[1], "r", encoding="utf-8") as fh:
    data = json.load(fh)

items = []
for key in ("requiredDrivers", "components", "runtimeComponents"):
    value = data.get(key) or []
    if isinstance(value, list):
        items.extend(value)
seen = set()
for item in items:
    if isinstance(item, str):
        name = item
    elif isinstance(item, dict):
        name = item.get("binary") or item.get("name") or item.get("id")
    else:
        continue
    name = str(name or "").strip()
    if not name or name in seen:
        continue
    if name.lower().replace("-", "").replace("_", "") == "directagent":
        raise SystemExit(
            "retired standalone maintenance agent is not allowed in factory package manifest: " + name
        )
    seen.add(name)
    print(name)
PY
}

json_escape() {
  printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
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
    "$source_commit" "$source_dirty" "$COMPONENT_VERSION" "$EDGE_TOOLCHAIN_ID" "$EDGE_PACKAGE_QT_DATA_SOURCE" <<'PY'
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
) = sys.argv[1:]

try:
    with open(output, "r", encoding="utf-8") as fh:
        manifest = json.load(fh)
except FileNotFoundError:
    manifest = {}

declared_versions = {}
for key in ("requiredDrivers", "components", "runtimeComponents"):
    for item in manifest.get(key) or []:
        if not isinstance(item, dict):
            continue
        binary = str(item.get("binary") or item.get("name") or item.get("id") or "").strip()
        version = str(item.get("version") or "").strip()
        if binary and version and binary not in declared_versions:
            declared_versions[binary] = version

def component_version_for(binary):
    return declared_versions.get(binary, component_version)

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

factory_requires_ems_runtime() {
  factory_root="$1"
  python3 - "$factory_root" <<'PY'
import json
import os
import sys

apps = os.path.join(sys.argv[1], "runtime", "apps")
required = False
if os.path.isdir(apps):
    for name in os.listdir(apps):
        if not name.endswith(".json"):
            continue
        try:
            with open(os.path.join(apps, name), "r", encoding="utf-8") as fh:
                root = json.load(fh)
        except Exception:
            continue
        compute = root.get("computeEngine")
        if not isinstance(compute, dict) or not compute.get("enabled"):
            continue
        for rule in compute.get("rules") or []:
            script = rule.get("script") if isinstance(rule, dict) else None
            if (isinstance(script, dict) and
                    str(script.get("type", "")).lower() == "graphems" and
                    rule.get("enabled", True)):
                required = True
                break
        if required:
            break
print("true" if required else "false")
PY
}

unique_words() {
  awk 'NF && !seen[$0]++ { print }'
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

SOURCE_COMMIT="unknown"
SOURCE_DIRTY="false"
SOURCE_BUILD_DIR_REL=""
case "$EDGE_PACKAGE_BUILD_DIR" in
  "$ROOT_DIR"/*) SOURCE_BUILD_DIR_REL=${EDGE_PACKAGE_BUILD_DIR#"$ROOT_DIR"/} ;;
esac

source_status() {
  set -- \
    . \
    ':(exclude)build-aarch64/**' \
    ':(exclude)gateway-factory-defaults.tar.gz' \
    ':(exclude)ky-ems/KY-EMS'
  if [ -n "$SOURCE_BUILD_DIR_REL" ]; then
    set -- "$@" \
      ":(exclude)$SOURCE_BUILD_DIR_REL" \
      ":(exclude)$SOURCE_BUILD_DIR_REL/**"
  fi
  git -C "$ROOT_DIR" status --porcelain --untracked-files=normal -- "$@"
}

if command -v git >/dev/null 2>&1 && git -C "$ROOT_DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  SOURCE_COMMIT=$(git -C "$ROOT_DIR" rev-parse HEAD)
  SOURCE_CHANGES=$(source_status || true)
  [ -z "$SOURCE_CHANGES" ] || SOURCE_DIRTY="true"
fi
if [ "$SOURCE_DIRTY" = "true" ] && [ "$ALLOW_DIRTY_SOURCE" != "1" ]; then
  echo "source tree contains uncommitted source/config changes; commit them or set ALLOW_DIRTY_SOURCE=1 for a non-production package" >&2
  exit 2
fi

rm -rf "$TMP_DIR"
mkdir -p "$TMP_DIR/gateway-factory-defaults/config"

assert_no_retired_maintenance_agent "$ROOT_DIR/config/factory"
assert_no_retired_maintenance_agent "$ROOT_DIR/deploy"

cp -a "$ROOT_DIR/config/factory" "$TMP_DIR/gateway-factory-defaults/config/factory"
rm -f "$TMP_DIR/gateway-factory-defaults/config/factory/runtime/apps/agc-avc-service.json"
rm -f "$TMP_DIR/gateway-factory-defaults/config/factory/runtime/devices/device_agc_avc_virtual.json"
if [ -d "$ROOT_DIR/config/templates" ]; then
  cp -a "$ROOT_DIR/config/templates" "$TMP_DIR/gateway-factory-defaults/config/templates"
fi
if [ -d "$ROOT_DIR/config/examples" ]; then
  cp -a "$ROOT_DIR/config/examples" "$TMP_DIR/gateway-factory-defaults/config/examples"
fi
if [ -f "$ROOT_DIR/config/README.md" ]; then
  cp "$ROOT_DIR/config/README.md" "$TMP_DIR/gateway-factory-defaults/config/README.md"
fi
cp "$ROOT_DIR/config/generic-scada-widgets.json" "$TMP_DIR/gateway-factory-defaults/config/generic-scada-widgets.json"
# Keep schema/security settings, but never distribute authentication values.
# Commissioned credentials remain device/site inputs, not package defaults.
python3 "$SCRIPT_DIR/package-credential-stage.py" "$TMP_DIR/gateway-factory-defaults/config"
if [ -d "$ROOT_DIR/deploy" ]; then
  mkdir -p "$TMP_DIR/gateway-factory-defaults/deploy"
  for file in "$ROOT_DIR/deploy"/*; do
    name=$(basename "$file")
    [ "$name" = "agc-avc@.service" ] && continue
    [ "$name" = "build-agc-avc-runtime-package.sh" ] && continue
    # Operator inventories (SSH/MQTT passwords, enrollment tokens) and key
    # material must never be shipped to devices.
    case "$name" in
      devices.example.csv) ;;
      *.csv|*.key|*.pem|*.p12|*.pfx|*.env|*.secret|*secret*|*.bak|*.orig) continue ;;
    esac
    [ -f "$file" ] && cp "$file" "$TMP_DIR/gateway-factory-defaults/deploy/$name"
  done
fi
# Stage only the selected unit; the source and legacy default stay unchanged.
if [ "$EDGE_PACKAGE_QT_DATA_SOURCE" = native-point-store ]; then
  cp "$SCRIPT_DIR/ky-ems-native.service.in" "$TMP_DIR/gateway-factory-defaults/deploy/ky-ems.service"
fi
# No factory profile may initiate CORE_NODES test transactions. Preserve the
# guard and saved-state paths; modify only the private staged entry, not source.
python3 "$SCRIPT_DIR/factory-lifecycle-stage.py" \
  "$TMP_DIR/gateway-factory-defaults/deploy" "$TMP_DIR/gateway-factory-defaults/deploy"
if [ -n "$OTA_SIGNING_PUBKEY" ]; then
  [ -f "$OTA_SIGNING_PUBKEY" ] || { echo "OTA public key not found: $OTA_SIGNING_PUBKEY" >&2; exit 2; }
  if grep -q 'PRIVATE KEY' "$OTA_SIGNING_PUBKEY" || ! grep -q -- '-----BEGIN PUBLIC KEY-----' "$OTA_SIGNING_PUBKEY"; then
    echo "--ota-pubkey must be a PEM public key (never the signing private key): $OTA_SIGNING_PUBKEY" >&2
    exit 2
  fi
  mkdir -p "$TMP_DIR/gateway-factory-defaults/ota"
  cp "$OTA_SIGNING_PUBKEY" "$TMP_DIR/gateway-factory-defaults/ota/ota.pub"
  chmod 0644 "$TMP_DIR/gateway-factory-defaults/ota/ota.pub"
else
  echo "WARNING: no --ota-pubkey/OTA_SIGNING_PUBKEY given; devices will reject all OTA jobs (ota.requireSignature=true) until /etc/modbus-gateway/ota.pub is provisioned" >&2
fi
if [ -d "$COMPONENT_BUILD_DIR" ]; then
  mkdir -p "$TMP_DIR/gateway-factory-defaults/build-aarch64"
  BASE_BINS="SystemMonitor MqttDriver MqttForwarder pointctl"
  ALL_BINS="ModbusRtu Dlt645Driver DioDriver CanDriver IecDriver MqttDriver MqttForwarder EventEngine ComputeEngine EmsParityCheck EmsClusterCoordinator SystemMonitor pointctl memory_point_store_migrate"
  OPTIONAL_BINS="LocalDisplay QtDisplayBridge KY-EMS CameraService stress_runner"
  REQUIRED_BINS="$ALL_BINS"
  if [ "$PACKAGE_PROFILE" = "base" ]; then
    REQUIRED_BINS="$BASE_BINS"
    OPTIONAL_BINS=""
  elif [ "$PACKAGE_PROFILE" = "project" ]; then
    if [ -z "$EDGE_PACKAGE_MANIFEST" ] || [ ! -f "$EDGE_PACKAGE_MANIFEST" ]; then
      echo "project profile requires --manifest edge-package-manifest.json" >&2
      exit 2
    fi
    cp "$EDGE_PACKAGE_MANIFEST" "$TMP_DIR/gateway-factory-defaults/edge-package-manifest.json"
    MANIFEST_BINS=$(manifest_binaries "$EDGE_PACKAGE_MANIFEST")
    REQUIRED_BINS=$(printf '%s\n' $BASE_BINS $MANIFEST_BINS | unique_words | tr '\n' ' ')
    if [ "$(factory_requires_ems_runtime "$TMP_DIR/gateway-factory-defaults/config/factory")" = "true" ]; then
      REQUIRED_BINS=$(printf '%s\n' $REQUIRED_BINS ComputeEngine EmsParityCheck EmsClusterCoordinator | unique_words | tr '\n' ' ')
    fi
    OPTIONAL_BINS=""
  fi
  case " $REQUIRED_BINS " in
    *" KY-EMS "*)
      REQUIRED_BINS=$(printf '%s\n' $REQUIRED_BINS QtDisplayBridge | unique_words | tr '\n' ' ')
      ;;
  esac
  PACKAGED_BINS="$REQUIRED_BINS"
  for bin in $REQUIRED_BINS; do
    if [ "$bin" = "KY-EMS" ]; then
      [ -f "$QT_BINARY" ] || {
        echo "required KY-EMS payload missing: $QT_BINARY" >&2
        exit 2
      }
      continue
    fi
    if [ ! -f "$COMPONENT_BUILD_DIR/$bin" ]; then
      echo "required factory binary missing: $COMPONENT_BUILD_DIR/$bin" >&2
      exit 2
    fi
    cp "$COMPONENT_BUILD_DIR/$bin" "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
    chmod 0755 "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
  done
  for bin in $OPTIONAL_BINS; do
    [ "$bin" = "KY-EMS" ] && continue
    if [ -f "$COMPONENT_BUILD_DIR/$bin" ]; then
      cp "$COMPONENT_BUILD_DIR/$bin" "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
      chmod 0755 "$TMP_DIR/gateway-factory-defaults/build-aarch64/$bin"
      PACKAGED_BINS=$(printf '%s\n' $PACKAGED_BINS "$bin" | unique_words | tr '\n' ' ')
    fi
  done
else
  echo "component build directory not found: $COMPONENT_BUILD_DIR" >&2
  exit 2
fi

if [ -d "$ROOT_DIR/ky-ems" ]; then
  mkdir -p "$TMP_DIR/gateway-factory-defaults/ky-ems"
  cp -a "$ROOT_DIR/ky-ems"/. "$TMP_DIR/gateway-factory-defaults/ky-ems"/
fi
if [ -n "$EDGE_PACKAGE_QT_BINARY" ]; then
  mkdir -p "$TMP_DIR/gateway-factory-defaults/ky-ems"
  cp "$QT_BINARY" "$TMP_DIR/gateway-factory-defaults/ky-ems/KY-EMS"
fi
if [ -d "$TMP_DIR/gateway-factory-defaults/ky-ems" ]; then
  if [ -f "$TMP_DIR/gateway-factory-defaults/ky-ems/KY-EMS" ]; then
    chmod 0755 "$TMP_DIR/gateway-factory-defaults/ky-ems/KY-EMS"
  fi
  case " $REQUIRED_BINS $OPTIONAL_BINS " in
    *" KY-EMS "*) PACKAGED_BINS=$(printf '%s\n' $PACKAGED_BINS KY-EMS | unique_words | tr '\n' ' ') ;;
  esac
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

mkdir -p "$(dirname "$OUT")"
PACKAGE_ARCHIVE="$TMP_DIR/gateway-factory-defaults.tar.gz"
# Root installation must not preserve the build account or writable source modes.
tar --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
  -C "$TMP_DIR" -czf "$PACKAGE_ARCHIVE" gateway-factory-defaults
tar -tzf "$PACKAGE_ARCHIVE" >/dev/null
if tar -tzf "$PACKAGE_ARCHIVE" | grep -Eiq '(^|/)direct[-_]?agent([^/]*)$'; then
  echo "retired standalone maintenance agent was found in generated factory package" >&2
  exit 2
fi
if tar -tzf "$PACKAGE_ARCHIVE" | grep -Ei '(^|/)(devices\.csv|[^/]*\.(key|p12|pfx)|[^/]*secret[^/]*)$' | grep -v '/devices\.example\.csv$' | grep -q .; then
  echo "operator secrets (devices.csv / private keys / secrets) were found in generated factory package:" >&2
  tar -tzf "$PACKAGE_ARCHIVE" | grep -Ei '(^|/)(devices\.csv|[^/]*\.(key|p12|pfx)|[^/]*secret[^/]*)$' >&2
  exit 2
fi

OUT_TMP="$OUT.tmp.$$"
cp "$PACKAGE_ARCHIVE" "$OUT_TMP"
tar -tzf "$OUT_TMP" >/dev/null
mv -f "$OUT_TMP" "$OUT"
OUT_TMP=""
tar -tzf "$OUT" >/dev/null

echo "factory package created: $OUT"
echo "factory package profile: $PACKAGE_PROFILE"
