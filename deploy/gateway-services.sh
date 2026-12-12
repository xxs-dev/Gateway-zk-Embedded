#!/bin/sh
set -eu

# Read-only preflight, before all runtime mutations. Exit 10 means proven legacy.
station_home=${GATEWAY_HOME:-/opt/modbus-gateway}
station_script=$(/usr/bin/readlink -f -- "$0") || exit 2
station_bin=${station_script%/*}
station_guard=$station_bin/runtime-upgrade-guard.py
station_probe() {
  # An installed lifecycle/OTA entry must positively identify a legacy app before mutating state.
  if [ "$station_bin" = /opt/modbus-gateway/bin ]; then set -- --require-app; else set --; fi
  /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C /usr/bin/python3 -I -B "$station_guard" station-claim "$station_home" "$@"
}
station_claim_rc=0
station_probe || station_claim_rc=$?
case "$station_claim_rc" in 0|10) ;; *) echo 'station claim unavailable or invalid; refusing' >&2; exit 2 ;; esac

BASE_DIR="${GATEWAY_HOME:-/opt/modbus-gateway}"
DEVICE_DIR="$BASE_DIR/config/runtime/devices"
APP_DIR="$BASE_DIR/config/runtime/apps"
MQTT_APP_NAME="${MQTT_APP_NAME:-mqtt-service}"
MONITOR_APP_NAME="${MONITOR_APP_NAME:-monitor-service}"
CAMERA_APP_NAME="${CAMERA_APP_NAME:-camera-service}"
AGC_AVC_APP_NAME="${AGC_AVC_APP_NAME:-agc-avc-service}"
WATCHDOG_RUN_DIR="${WATCHDOG_RUN_DIR:-/run/gateway-health-watchdog}"
WATCHDOG_MANUAL_STOP_FILE="$WATCHDOG_RUN_DIR/manual-stop"
WATCHDOG_APPLYING_FILE="$WATCHDOG_RUN_DIR/applying"

ensure_watchdog_run_dir() {
  mkdir -p "$WATCHDOG_RUN_DIR"
}

watchdog_boot_id() {
  if [ -r /proc/sys/kernel/random/boot_id ]; then
    sed -n '1p' /proc/sys/kernel/random/boot_id
  else
    printf '%s\n' unknown
  fi
}

watchdog_uptime_sec() {
  if [ -r /proc/uptime ]; then
    sed -n '1{s/\..*//;p;}' /proc/uptime
  else
    date +%s
  fi
}

write_watchdog_marker() {
  file="$1"
  kind="$2"
  ensure_watchdog_run_dir
  tmp="$file.tmp.$$"
  {
    printf 'kind=%s\n' "$kind"
    printf 'pid=%s\n' "$$"
    printf 'boot_id=%s\n' "$(watchdog_boot_id)"
    printf 'created_uptime_sec=%s\n' "$(watchdog_uptime_sec)"
  } > "$tmp"
  mv -f "$tmp" "$file"
}

mark_manual_stop() {
  write_watchdog_marker "$WATCHDOG_MANUAL_STOP_FILE" manual-stop
}

clear_manual_stop() {
  rm -f "$WATCHDOG_MANUAL_STOP_FILE"
}

begin_configuration_apply() {
  write_watchdog_marker "$WATCHDOG_APPLYING_FILE" configuration-apply
}

finish_configuration_apply() {
  rm -f "$WATCHDOG_APPLYING_FILE"
}

stop_units() {
  if ! command -v systemctl >/dev/null 2>&1; then
    return 0
  fi
  # Cellular and route-failover services do not map the point store. Keep them
  # running so an OTA/runtime restart cannot tear down the maintenance path.
  set -- \
        'modbus-rtu@*.service' \
        'dlt645-driver@*.service' \
        'dio-driver@*.service' \
        'can-driver@*.service' \
        'iec-driver@*.service' \
        'compute-engine@*.service' \
        'agc-avc@*.service' \
        'ems-cluster@*.service' \
        'event-engine@*.service' \
        'local-display@*.service' \
        'local-display-qt@*.service' \
        'qt-display-bridge.service' \
        'local-kiosk@*.service' \
        'ky-ems.service' \
        'system-monitor@*.service' \
        'camera-service@*.service' \
        'mqtt-tls-tunnel@*.service' \
        'mqtt-driver@*.service' \
        'mqtt-forwarder@*.service'
  active_units=$(systemctl list-units --all --plain --no-legend "$@") || return $?
  installed_units=$(systemctl list-unit-files --plain --no-legend "$@") || return $?
  units=$(printf '%s\n' "$active_units" "$installed_units" |
    awk '(($1 == "ky-ems.service" || $1 == "qt-display-bridge.service") || ($1 !~ /@\.service$/ && $1 ~ /@.*\.service$/)) && !seen[$1]++ {print $1}')
  [ -z "$units" ] && return 0
  # Stop all instances together so OTA/config switching is bounded by the slowest
  # driver, not by the sum of every serial port timeout.
  systemctl stop $units || return $?
  if [ -e "$BASE_DIR/data/runtime-upgrade-stop" ] || [ -L "$BASE_DIR/data/runtime-upgrade-stop" ]; then
    return 0
  fi
  for unit in $units; do
    [ -z "$unit" ] && continue
    systemctl disable "$unit" >/dev/null 2>&1 || true
    systemctl reset-failed "$unit" >/dev/null 2>&1 || true
  done
}

# Shared pending-write queue: the units that put commands into it (platform via MQTT, direct
# maintenance, local screens, EMS strategies) and the drivers that execute them. A queue upgrade or
# rollback stops and starts only these; network, 4G, EasyTier, the MQTT TLS tunnel, event engine,
# read-only displays and cameras keep running. Writers are stopped before drivers.
QUEUE_WRITER_UNITS='mqtt-driver@*.service mqtt-forwarder@*.service system-monitor@*.service compute-engine@*.service ems-cluster@*.service agc-avc@*.service ky-ems.service qt-display-bridge.service local-display-qt@*.service'
QUEUE_DRIVER_UNITS='modbus-rtu@*.service dlt645-driver@*.service dio-driver@*.service can-driver@*.service iec-driver@*.service'

MQTT_TLS_PENDING_FILE="$BASE_DIR/config/runtime/tls/.mqtt-tls-pending"
MQTT_GATED_UNITS='mqtt-driver@*.service mqtt-forwarder@*.service mqtt-tls-tunnel@*.service'

mqtt_tls_pending() {
  [ -e "$MQTT_TLS_PENDING_FILE" ] || [ -L "$MQTT_TLS_PENDING_FILE" ]
}

unit_matches() {
  candidate="$1"
  shift
  for pattern in "$@"; do
    case "$candidate" in
      $pattern) return 0 ;;
    esac
  done
  return 1
}

loaded_queue_units() {
  command -v systemctl >/dev/null 2>&1 || return 0
  set -f
  if [ "$1" = writers ]; then
    set -- $QUEUE_WRITER_UNITS
  else
    set -- $QUEUE_DRIVER_UNITS
  fi
  set +f
  systemctl list-units --all --plain --no-legend "$@" | awk '$1 !~ /@\.service$/ && !seen[$1]++ {print $1}'
}

stop_queue_units() {
  # POSIX sh has no locals: helpers such as write_watchdog_marker set "kind".
  queue_kind="$1"
  # The watchdog must not restart what the operator stopped for the maintenance window.
  mark_manual_stop
  queue_units=$(loaded_queue_units "$queue_kind") || return $?
  if [ -z "$queue_units" ]; then
    echo "[gateway-services] no loaded queue $queue_kind"
    return 0
  fi
  echo "[gateway-services] stopping queue $queue_kind:" $queue_units
  systemctl stop $queue_units
}

start_queue_units() {
  mark_manual_stop
  begin_configuration_apply
  trap 'finish_configuration_apply' EXIT HUP INT TERM
  queue_result=0
  reset_point_store_segments
  queue_file=$(mktemp "${TMPDIR:-/tmp}/gateway-services-queue.XXXXXX") || return 1
  if ! listed_units > "$queue_file"; then
    queue_result=1
  fi
  # Drivers first, so every command a writer queues finds its executor.
  for queue_pass in drivers writers; do
    [ "$queue_result" -eq 0 ] || break
    while IFS= read -r unit; do
      case "$unit" in
        ""|\#*) continue ;;
      esac
      set -f
      if [ "$queue_pass" = drivers ]; then
        unit_matches "$unit" $QUEUE_DRIVER_UNITS || { set +f; continue; }
      else
        unit_matches "$unit" $QUEUE_WRITER_UNITS || { set +f; continue; }
      fi
      set +f
      if ! start_one_unit "$unit"; then
        echo "[gateway-services] failed to start $unit" >&2
        queue_result=1
      fi
    done < "$queue_file"
  done
  rm -f "$queue_file"
  [ "$queue_result" -ne 0 ] || clear_manual_stop
  finish_configuration_apply
  trap - EXIT HUP INT TERM
  return "$queue_result"
}

reset_point_store_segments() {
  # Never turn a service restart into an implicit ABI migration or data reset.
  python3 "$(dirname -- "$0")/runtime-upgrade-guard.py" startup "$BASE_DIR"
}

desired_units() {
  python3 - "$DEVICE_DIR" "$APP_DIR" "$MQTT_APP_NAME" "$MONITOR_APP_NAME" "$CAMERA_APP_NAME" "$AGC_AVC_APP_NAME" <<'PY'
import json
import glob
import os
import subprocess
import sys
from urllib.parse import urlparse

device_dir, app_dir, mqtt_app_name, monitor_app_name, camera_app_name, agc_avc_app_name = sys.argv[1:7]
base_dir = os.path.dirname(os.path.dirname(os.path.dirname(device_dir)))
emitted_units = set()
stunnel_units_by_endpoint = {}

def emit_unit(unit):
    if not unit or unit in emitted_units:
        return
    emitted_units.add(unit)
    print(unit)

def read_json(path):
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return json.load(fh)
    except Exception as exc:
        print(f"# skip invalid config {path}: {exc}", file=sys.stderr)
        return None

def resolve_path(raw, app_path):
    if not raw:
        return ""
    if os.path.isabs(raw):
        return raw
    candidates = [
        os.path.normpath(os.path.join(os.path.dirname(app_path), raw)),
        os.path.normpath(os.path.join(base_dir, raw)),
        os.path.normpath(os.path.join(base_dir, "config", raw)),
    ]
    for candidate in candidates:
        if os.path.isfile(candidate):
            return candidate
    return candidates[1]

def app_path(name):
    return os.path.join(app_dir, name + ".json")

def emit_device_unit(path):
    root = read_json(path)
    if root is None:
        return
    if bool_value(root.get("enabled"), True) is False:
        return
    protocol = str(root.get("protocol", {}).get("type", "")).lower()
    stem = os.path.splitext(os.path.basename(path))[0]
    if protocol in ("modbus_rtu", "modbus_tcp"):
        emit_unit(f"modbus-rtu@{stem}.service")
    elif protocol in ("dlt645_2007", "dlt645_1997", "dlt645"):
        emit_unit(f"dlt645-driver@{stem}.service")
    elif protocol in ("local_dio", "dio", "dido"):
        emit_unit(f"dio-driver@{stem}.service")
    elif protocol in ("can_socketcan", "can"):
        emit_unit(f"can-driver@{stem}.service")
    elif protocol in ("iec104", "iec101", "iec103", "iec103_tcp", "iec103_serial"):
        emit_unit(f"iec-driver@{stem}.service")

def app_device_files(path):
    root = read_json(path)
    if root is None:
        return []
    files = root.get("deviceConfigFiles", [])
    if not isinstance(files, list):
        return []
    return [resolve_path(str(item), path) for item in files if str(item)]

def bool_value(value, default=False):
    if isinstance(value, bool):
        return value
    if value is None:
        return default
    return str(value).strip().lower() in ("1", "true", "yes", "on")

def normalize_host(host):
    text = str(host or "").strip().strip("[]").lower()
    if text in ("localhost", "::1", "0:0:0:0:0:0:0:1"):
        return "127.0.0.1"
    return text

def is_loopback_host(host):
    host = normalize_host(host)
    return host == "127.0.0.1" or host.startswith("127.")

def parse_host_port(raw, default_host=""):
    text = str(raw or "").strip()
    if not text:
        return "", None
    if text.startswith("[") and "]" in text:
        host, _, rest = text[1:].partition("]")
        port_text = rest[1:] if rest.startswith(":") else rest
    elif ":" in text:
        host, port_text = text.rsplit(":", 1)
    else:
        host, port_text = default_host, text
    try:
        port = int(str(port_text).strip())
    except Exception:
        return normalize_host(host), None
    return normalize_host(host), port

def parse_broker_endpoint(broker):
    text = str(broker or "").strip()
    if not text:
        return "", None
    if "://" in text:
        try:
            parsed = urlparse(text)
            return normalize_host(parsed.hostname or ""), parsed.port
        except Exception:
            return "", None
    return parse_host_port(text)

def parse_stunnel_accept(path):
    try:
        with open(path, "r", encoding="utf-8") as fh:
            for raw_line in fh:
                line = raw_line.split("#", 1)[0].split(";", 1)[0].strip()
                if "=" not in line:
                    continue
                key, value = line.split("=", 1)
                if key.strip().lower() == "accept":
                    return parse_host_port(value, "0.0.0.0")
    except Exception as exc:
        print(f"# skip invalid stunnel config {path}: {exc}", file=sys.stderr)
    return "", None

def stunnel_accept_matches(accept_host, broker_host):
    accept_host = normalize_host(accept_host)
    broker_host = normalize_host(broker_host)
    if accept_host in ("", "0.0.0.0", "::", "*"):
        return is_loopback_host(broker_host)
    return accept_host == broker_host

def stunnel_unit_for_app(path):
    root = read_json(path)
    if root is None:
        return ""
    mqtt = root.get("mqtt", {}) or {}
    if not isinstance(mqtt, dict):
        return ""
    if bool_value(mqtt.get("enabled"), True) is False:
        return ""
    broker_host, broker_port = parse_broker_endpoint(mqtt.get("broker"))
    if broker_port is None or not is_loopback_host(broker_host):
        return ""
    broker_endpoint = (normalize_host(broker_host), broker_port)
    if broker_endpoint in stunnel_units_by_endpoint:
        return stunnel_units_by_endpoint[broker_endpoint]

    tls_dir = os.path.join(base_dir, "config", "runtime", "tls")
    preferred = os.path.join(tls_dir, os.path.splitext(os.path.basename(path))[0] + "-stunnel.conf")
    candidates = []
    for candidate in [preferred] + sorted(glob.glob(os.path.join(tls_dir, "*-stunnel.conf"))):
        if candidate not in candidates:
            candidates.append(candidate)
    for candidate in candidates:
        if not os.path.isfile(candidate):
            continue
        accept_host, accept_port = parse_stunnel_accept(candidate)
        if accept_port == broker_port and stunnel_accept_matches(accept_host, broker_host):
            stem = os.path.splitext(os.path.basename(candidate))[0]
            unit = f"mqtt-tls-tunnel@{stem}.service"
            stunnel_units_by_endpoint[broker_endpoint] = unit
            return unit
    return ""

def camera_service_enabled(path):
    root = read_json(path)
    if root is None:
        return False
    service = root.get("cameraService", {}) or {}
    if not bool_value(service.get("enabled"), False):
        return False
    cameras = service.get("cameras", [])
    if not isinstance(cameras, list):
        return False
    return any(bool_value((item or {}).get("enabled"), True) for item in cameras if isinstance(item, dict))

def mqtt_driver_process_needed(app):
    if not isinstance(app, dict):
        return False
    mqtt = app.get("mqtt", {}) or {}
    mqtt_enabled = bool_value(mqtt.get("enabled"), False)
    if not mqtt_enabled:
        return False
    mqtt_driver = app.get("mqttDriver", {}) or {}
    event_engine = app.get("eventEngine", {}) or {}
    ota = app.get("ota", {}) or {}
    realtime = app.get("realtime", {}) or {}
    if bool_value(mqtt_driver.get("enabled"), False):
        return True
    if bool_value(ota.get("enabled"), False):
        return True
    if bool_value(realtime.get("enabled"), False):
        return True
    if bool_value(event_engine.get("enabled"), False) and str(event_engine.get("publishMode", "")).strip() == "mqtt_driver_outbox":
        return True
    for key in (
        "commandRequestTopic",
        "otaRequestTopic",
        "realtimeRequestTopic",
    ):
        if str(mqtt.get(key, "")).strip():
            return True
    return False

def connector_has_edid(path):
    edid = os.path.join(os.path.dirname(path), "edid")
    try:
        return os.path.isfile(edid) and os.path.getsize(edid) > 0
    except Exception:
        return False

def display_connected_by_sysfs(expected_output="", require_edid=True):
    patterns = [
        "/sys/class/drm/card*-HDMI*/status",
        "/sys/class/drm/card*-DP*/status",
        "/sys/class/drm/card*-DPI*/status",
        "/sys/class/drm/card*-DSI*/status",
        "/sys/class/drm/card*-LVDS*/status",
        "/sys/class/drm/card*-VGA*/status",
    ]
    for pattern in patterns:
        for path in glob.glob(pattern):
            name = os.path.basename(os.path.dirname(path))
            if expected_output and not name.endswith("-" + expected_output):
                continue
            try:
                with open(path, "r", encoding="utf-8") as fh:
                    if fh.read().strip().lower() == "connected" and (not require_edid or connector_has_edid(path)):
                        return True
            except Exception:
                pass
    return False

def display_connected_by_xrandr(expected_output="", require_edid=True):
    if require_edid:
        return False
    xrandr = "/usr/bin/xrandr"
    if not os.path.exists(xrandr):
        return False
    env = os.environ.copy()
    env.setdefault("DISPLAY", ":0")
    env.setdefault("XAUTHORITY", "/run/user/1000/gdm/Xauthority")
    env.setdefault("XDG_RUNTIME_DIR", "/run/user/1000")
    try:
        result = subprocess.run(
            [xrandr, "--query"],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            universal_newlines=True,
            timeout=2,
            env=env,
        )
    except Exception:
        return False
    if result.returncode != 0:
        return False
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "connected":
            if expected_output:
                return parts[0] == expected_output
            name = parts[0].lower()
            if name.startswith(("hdmi", "dp", "displayport", "dpi", "dsi", "lvds", "vga")):
                return True
    return False

def display_connected(local_display=None):
    kiosk = (local_display or {}).get("kiosk", {}) or {}
    expected_output = str(kiosk.get("displayOutput") or "").strip()
    require_edid = bool_value(kiosk.get("requireEdid"), False if expected_output else True)
    if expected_output:
        return display_connected_by_sysfs(expected_output, require_edid) or display_connected_by_xrandr(expected_output, require_edid)
    return display_connected_by_sysfs("", require_edid) or display_connected_by_xrandr("", require_edid)

seen_devices = set()
for path in (app_path(mqtt_app_name), app_path(monitor_app_name)):
    if not os.path.isfile(path):
        continue
    for device_path in app_device_files(path):
        if device_path in seen_devices:
            continue
        seen_devices.add(device_path)
        emit_device_unit(device_path)

mqtt_path = app_path(mqtt_app_name)
if os.path.isfile(mqtt_path):
    try:
        with open(mqtt_path, "r", encoding="utf-8") as fh:
            app = json.load(fh)
        compute_enabled = bool_value((app.get("computeEngine", {}) or {}).get("enabled"), False)
        event_enabled = bool_value((app.get("eventEngine", {}) or {}).get("enabled"), False)
        mqtt_driver_needed = mqtt_driver_process_needed(app)
        mqtt_forward_enabled = bool_value((app.get("mqttForward", {}) or {}).get("enabled"), False)
        full_worker_mode = str(
            ((app.get("mqttDriver", {}) or {}).get("fullUploadWorker", {}) or {}).get("mode") or "inline"
        ).strip().lower()
        mqtt_forward_needed = mqtt_forward_enabled or (
            mqtt_driver_needed and full_worker_mode == "isolated"
        )
        ems_cluster_enabled = (
            str(app.get("runtimeMode") or "").strip().lower() == "ems"
            and bool_value((app.get("emsCluster", {}) or {}).get("enabled"), False)
        )
    except Exception:
        compute_enabled = False
        event_enabled = False
        mqtt_driver_needed = False
        mqtt_forward_enabled = False
        mqtt_forward_needed = False
        ems_cluster_enabled = False
    if mqtt_driver_needed or event_enabled:
        emit_unit(stunnel_unit_for_app(mqtt_path))
    if compute_enabled:
        emit_unit(f"compute-engine@{mqtt_app_name}.service")
    if ems_cluster_enabled:
        emit_unit(f"ems-cluster@{mqtt_app_name}.service")
    if event_enabled:
        emit_unit(f"event-engine@{mqtt_app_name}.service")
    if mqtt_driver_needed:
        emit_unit(f"mqtt-driver@{mqtt_app_name}.service")
    if mqtt_forward_needed:
        emit_unit(f"mqtt-forwarder@{mqtt_app_name}.service")

monitor_path = app_path(monitor_app_name)
if os.path.isfile(monitor_path):
    try:
        with open(monitor_path, "r", encoding="utf-8") as fh:
            app = json.load(fh)
        system_monitor_enabled = bool(app.get("systemMonitor", {}).get("enabled", False))
        route_failover_enabled = bool_value(
            (((app.get("systemMonitor", {}) or {}).get("cellular", {}) or {}).get("routeFailover", {}) or {}).get("enabled"),
            False,
        )
        local_display = app.get("localDisplay", {}) or {}
        local_display_enabled = bool_value(local_display.get("enabled"), False)
        local_display_renderer = str(local_display.get("renderer") or local_display.get("mode") or "webkit").strip().lower()
        local_display_native_qt = local_display_renderer in ("nativeqt", "qt", "ky-ems", "kyems")
        kiosk = local_display.get("kiosk", {}) or {}
        kiosk_enabled = bool_value(kiosk.get("enabled"), True)
        kiosk_require_display = bool_value(kiosk.get("requireDisplayConnected"), True)
    except Exception:
        system_monitor_enabled = False
        route_failover_enabled = False
        local_display_enabled = False
        local_display_native_qt = False
        kiosk_enabled = False
        kiosk_require_display = True
    if system_monitor_enabled:
        emit_unit(stunnel_unit_for_app(monitor_path))
        emit_unit(f"system-monitor@{monitor_app_name}.service")
    if route_failover_enabled:
        emit_unit("gateway-cellular.service")
        emit_unit("gateway-network-failover.service")
    if local_display_enabled and local_display_native_qt:
        emit_unit("ky-ems.service")
    elif local_display_enabled:
        emit_unit(f"local-display@{monitor_app_name}.service")
        if kiosk_enabled and (not kiosk_require_display or display_connected(local_display)):
            emit_unit(f"local-kiosk@{monitor_app_name}.service")
        elif kiosk_enabled:
            print("# skip local-kiosk: no connected HDMI/display output", file=sys.stderr)

camera_path = app_path(camera_app_name)
if os.path.isfile(camera_path) and camera_service_enabled(camera_path):
    emit_unit(stunnel_unit_for_app(camera_path))
    emit_unit(f"camera-service@{camera_app_name}.service")

agc_avc_path = app_path(agc_avc_app_name)
if os.path.isfile(agc_avc_path):
    try:
        with open(agc_avc_path, "r", encoding="utf-8") as fh:
            app = json.load(fh)
        agc_avc_enabled = (
            str(app.get("runtimeMode") or "").strip().lower() == "agc_avc"
            and bool_value((app.get("agcAvc", {}) or {}).get("enabled"), False)
        )
    except Exception:
        agc_avc_enabled = False
    if agc_avc_enabled:
        emit_unit(f"agc-avc@{os.path.splitext(os.path.basename(agc_avc_path))[0]}.service")

PY
}

start_one_unit() {
  unit="$1"
  case "$unit" in
    local-kiosk@*.service)
      kiosk_instance="${unit#local-kiosk@}"
      kiosk_instance="${kiosk_instance%.service}"
      # Enumeration is read-only. Refresh even for activated-list admissions,
      # and never start with the previous projection after any refresh failure.
      if ! timeout --signal=TERM --kill-after=2s 10s python3 \
          "$BASE_DIR/bin/prepare-generic-runtime.py" project-kiosk \
          --home "$BASE_DIR" --instance "$kiosk_instance"; then
        echo "[gateway-services] kiosk projection failed; start withheld" >&2
        return 1
      fi
      ;;
  esac
  echo "[gateway-services] starting $unit"
  case "$unit" in
    ky-ems.service|local-kiosk@*.service)
      # Display sessions can depend on boot completion; never wait here for them.
      systemctl start --no-block "$unit"
      ;;
    *)
      systemctl start "$unit"
      ;;
  esac
}

start_units() {
  units_file=$(mktemp "${TMPDIR:-/tmp}/gateway-services-desired.XXXXXX") || return 1
  if ! listed_units > "$units_file"; then
    rm -f "$units_file"
    return 1
  fi

  result=0
  while IFS= read -r unit; do
    [ -z "$unit" ] && continue
    case "$unit" in
      \#*) continue ;;
    esac
    if ! start_one_unit "$unit"; then
      echo "[gateway-services] failed to start $unit" >&2
      result=1
    fi
  done < "$units_file"
  rm -f "$units_file"
  return "$result"
}

unfiltered_units() {
  if [ -e "$BASE_DIR/data/runtime-upgrade-stop" ] || [ -L "$BASE_DIR/data/runtime-upgrade-stop" ]; then
    python3 "$(dirname -- "$0")/runtime-upgrade-guard.py" activated-list "$BASE_DIR"
  else
    desired_units
  fi
}

listed_units() (
  # Collect first: a pipeline would hide a failed activated-list admission.
  units=$(unfiltered_units) || exit $?
  [ -n "$units" ] || exit 0
  if ! mqtt_tls_pending; then
    printf '%s\n' "$units"
    exit 0
  fi
  set -f
  while IFS= read -r unit; do
    if unit_matches "$unit" $MQTT_GATED_UNITS; then
      printf '# withheld (MQTT TLS enrollment pending): %s\n' "$unit"
    else
      printf '%s\n' "$unit"
    fi
  done <<EOF
$units
EOF
)

run_with_apply_marker() {
  action="$1"
  mark_manual_stop
  begin_configuration_apply
  trap 'finish_configuration_apply' EXIT HUP INT TERM
  # start_units uses the global "result"; keep ours separate (POSIX sh has no
  # locals). Under set -e a bare failing call would exit here and make the result
  # handling below dead code; collect it explicitly instead. A point-store guard
  # failure (reset_point_store_segments) still aborts before any start.
  apply_result=0
  case "$action" in
    apply)
      if [ -e "$BASE_DIR/data/runtime-upgrade-stop" ] || [ -L "$BASE_DIR/data/runtime-upgrade-stop" ]; then
        reset_point_store_segments
        start_units || apply_result=$?
      else
        if stop_units; then
          reset_point_store_segments
          start_units || apply_result=$?
        else
          echo "[gateway-services] stopping previous units failed" >&2
          apply_result=1
        fi
      fi
      ;;
    start)
      reset_point_store_segments
      start_units || apply_result=$?
      ;;
  esac
  # Any failure keeps the manual-stop marker so the watchdog does not fight a
  # half-applied configuration; an operator must re-run apply.
  [ "$apply_result" -ne 0 ] || clear_manual_stop
  finish_configuration_apply
  trap - EXIT HUP INT TERM
  return "$apply_result"
}

station_gate() {
  op=$1; shift
  /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C /usr/bin/python3 -I -B "$station_guard" "station-$op" "$BASE_DIR" "$@"
}
if [ "$station_claim_rc" -eq 0 ]; then
  if [ "$BASE_DIR" != /opt/modbus-gateway ] || [ "$station_bin" != /opt/modbus-gateway/bin ]; then
    # Read-only harness operations only. A fixture can never reach systemctl from here.
    case "${STATION_ISOLATED_FIXTURE:-}:$BASE_DIR:${1:-apply}" in
      1:/tmp/*:list|1:/tmp/*:station-check) ;; *) echo 'station production paths locked' >&2; exit 2 ;;
    esac
  fi
  case "${1:-apply}" in
    list) station_gate list ;;
    station-check) station_gate check "$2" ;;
    station-degrade) station_gate inhibit ;;
    restart) echo '[gateway-services] station online restart refused; use controlled stop-write and offline lifecycle' >&2; exit 2 ;;
    station-diagnose)
      tag=$(station_gate start-ticket "$2") && station_gate diagnose "$2" "$tag" || exit 1 ;;
    start|apply)
      units=$(station_gate list) || exit 1
      for unit in $units; do
         tag=$(station_gate start-ticket "$unit") && station_gate dispatch "$unit" start "$tag" || exit 1
       done ;;
    *) echo '[gateway-services] unapproved station lifecycle operation' >&2; exit 2 ;;
  esac
  exit 0
fi
case "${1:-apply}" in station-check|station-degrade) exit 0 ;; esac

case "${1:-apply}" in
  apply|restart|start|start-queue)
    if mqtt_tls_pending; then
      echo "[gateway-services] MQTT TLS enrollment pending; MQTT units withheld until gateway-tls-enroll.sh install --purpose mqtt succeeds" >&2
    fi
    ;;
esac

case "${1:-apply}" in
  apply|restart)
    run_with_apply_marker apply
    ;;
  start)
    run_with_apply_marker start
    ;;
  stop)
    mark_manual_stop
    stop_units
    ;;
  list)
    listed_units
    ;;
  list-queue)
    echo "# writers"
    loaded_queue_units writers
    echo "# drivers"
    loaded_queue_units drivers
    ;;
  stop-writers)
    stop_queue_units writers
    ;;
  stop-drivers)
    stop_queue_units drivers
    ;;
  start-queue)
    start_queue_units
    ;;
  *)
    echo "Usage: gateway-services.sh [apply|restart|start|stop|list|list-queue|stop-writers|stop-drivers|start-queue]" >&2
    exit 2
    ;;
esac
