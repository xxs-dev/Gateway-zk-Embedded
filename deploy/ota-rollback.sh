#!/bin/sh
set -eu

# Read-only preflight, before all runtime mutations. Exit 10 means proven legacy.
station_home=${GATEWAY_HOME:-/opt/modbus-gateway}
# 只在系统目录查找 readlink，兼容 /bin 与 /usr/bin 分开的根文件系统。
readlink_cmd=$(PATH=/usr/bin:/bin command -v readlink) || exit 2
station_script=$("$readlink_cmd" -f -- "$0") || exit 2
station_bin=${station_script%/*}
station_guard=$station_bin/runtime-upgrade-guard.py
station_probe() {
  # An installed lifecycle/OTA entry must positively identify a legacy app before mutating state.
  /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C /usr/bin/python3 -I -B "$station_guard" station-claim "$station_home" --require-app
}
station_claim_rc=0
station_probe || station_claim_rc=$?
case "$station_claim_rc" in 0|10) ;; *) echo 'station claim unavailable or invalid; refusing' >&2; exit 2 ;; esac
[ "$station_claim_rc" -eq 10 ] || { echo '[ota-rollback] legacy recovery forbidden on station' >&2; exit 2; }

# Boot-time recovery (gateway-ota-recover.service): if ota-apply.sh left a
# durable in-progress marker behind (power loss / crash while changing the live
# runtime), roll that job back before gateway-services.service starts.
if [ "${1:-}" = "--recover-interrupted" ]; then
  RECOVER_STAGING="${2:-/opt/modbus-gateway/ota/staging}"
  # --no-restart: boot-time use (before gateway-services.service starts the
  # runtime). Without it (ota-apply.sh at runtime) the job's services restart.
  RECOVER_SKIP_RESTART=0
  [ "${3:-}" = "--no-restart" ] && RECOVER_SKIP_RESTART=1
  RECOVER_MARKER="$RECOVER_STAGING/ota-in-progress"
  [ -f "$RECOVER_MARKER" ] || exit 0
  recover_field() {
    sed -n "s/^$1=//p" "$RECOVER_MARKER" | sed -n '1p'
  }
  recover_boot=""
  [ -r /proc/sys/kernel/random/boot_id ] && recover_boot="$(sed -n '1p' /proc/sys/kernel/random/boot_id)"
  marker_pid="$(recover_field pid)"
  if [ "$(recover_field boot_id)" = "$recover_boot" ] && [ -n "$marker_pid" ] && kill -0 "$marker_pid" 2>/dev/null; then
    echo "[ota-rollback] OTA apply pid $marker_pid is still running; nothing to recover" >&2
    exit 0
  fi
  applying_file="${WATCHDOG_RUN_DIR:-/run/gateway-health-watchdog}/applying"
  applying_pid="$(sed -n 's/^pid=//p' "$applying_file" 2>/dev/null | sed -n '1p')"
  applying_kind="$(sed -n 's/^kind=//p' "$applying_file" 2>/dev/null | sed -n '1p')"
  case "$applying_kind" in
    ota-apply|ota-rollback)
      # ota-apply.sh itself asks for recovery; its own marker is not a conflict.
      if [ -n "$applying_pid" ] && [ "$applying_pid" != "${OTA_RECOVER_CALLER_PID:-}" ] &&
         kill -0 "$applying_pid" 2>/dev/null; then
        echo "[ota-rollback] $applying_kind pid $applying_pid is active; nothing to recover" >&2
        exit 0
      fi
      ;;
  esac
  if [ "$(recover_field stagingDir)" != "$RECOVER_STAGING" ]; then
    echo "[ota-rollback] in-progress marker staging dir mismatch: $RECOVER_MARKER" >&2
    exit 1
  fi
  echo "[ota-rollback] recovering interrupted OTA jobId=$(recover_field jobId)" >&2
  OTA_ROLLBACK_SKIP_RESTART="$RECOVER_SKIP_RESTART"
  export OTA_ROLLBACK_SKIP_RESTART
  recover_job="$(recover_field jobId)"
  recover_version="$(recover_field version)"
  if [ -f "$(recover_field backupRoot)/$recover_job/modelCandidate" ]; then
    # 候选软链单独原子发布，中断只结清该任务，不能进入正式包的回滚路径。
    if [ -f "$RECOVER_STAGING/$recover_job/health_pending.txt" ]; then
      python3 "$station_bin/ota-health-result.py" "$RECOVER_STAGING" "$recover_job" "$recover_version" failed skipped
    fi
    rm -f "$RECOVER_MARKER"
    exit 0
  fi
  if [ -f "$(recover_field backupRoot)/$recover_job/policyLimits" ]; then
    python3 "$station_guard" policy-recover
    if [ -f "$RECOVER_STAGING/$recover_job/health_pending.txt" ]; then
      python3 "$station_bin/ota-health-result.py" "$RECOVER_STAGING" "$recover_job" "$recover_version" failed skipped
    fi
    rm -f "$RECOVER_MARKER"
    exit 0
  fi
  /bin/sh "$0" "$(recover_field artifact)" "$recover_version" "$recover_job" \
    "$(recover_field backupRoot)" "$RECOVER_STAGING"
  if [ -f "$RECOVER_STAGING/$recover_job/health_pending.txt" ]; then
    python3 "$(dirname -- "$0")/ota-health-result.py" "$RECOVER_STAGING" "$recover_job" "$recover_version" failed succeeded
  fi
  exit 0
fi
SKIP_RESTART="${OTA_ROLLBACK_SKIP_RESTART:-0}"

ARTIFACT_PATH="${1:-}"
VERSION="${2:-}"
JOB_ID="${3:-}"
BACKUP_DIR="${4:-}"
STAGING_DIR="${5:-}"
OTA_JOB_TOKEN="${6:-}"
if [ -f "$BACKUP_DIR/$JOB_ID/modelCandidate" ]; then
  echo 'modelCandidate cannot roll back current' >&2
  exit 4
fi
if [ -f "$BACKUP_DIR/$JOB_ID/policyLimits" ]; then
  echo 'policyLimits requires a newly signed higher revision' >&2
  exit 2
fi
WATCHDOG_RUN_DIR="${WATCHDOG_RUN_DIR:-/run/gateway-health-watchdog}"
WATCHDOG_APPLYING_FILE="$WATCHDOG_RUN_DIR/applying"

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

write_applying_marker() {
  mkdir -p "$WATCHDOG_RUN_DIR"
  tmp="$WATCHDOG_APPLYING_FILE.tmp.$$"
  {
    printf 'kind=ota-rollback\n'
    printf 'pid=%s\n' "$$"
    printf 'boot_id=%s\n' "$(watchdog_boot_id)"
    printf 'created_uptime_sec=%s\n' "$(watchdog_uptime_sec)"
  } > "$tmp"
  mv -f "$tmp" "$WATCHDOG_APPLYING_FILE"
}

cleanup_applying_marker() {
  rm -f "$WATCHDOG_APPLYING_FILE" 2>/dev/null || true
}

trap cleanup_applying_marker EXIT HUP INT TERM

if [ -z "$ARTIFACT_PATH" ] || [ -z "$VERSION" ] || [ -z "$JOB_ID" ] || [ -z "$BACKUP_DIR" ] || [ -z "$STAGING_DIR" ]; then
  echo "[ota-rollback] usage: ota-rollback.sh <artifactPath> <version> <jobId> <backupDir> <stagingDir>" >&2
  exit 2
fi

require_safe_id() {
  label="$1"
  value="$2"
  case "$value" in
    ""|.|..|*..*|*[!A-Za-z0-9._-]*)
      echo "[ota-rollback] invalid $label: $value" >&2
      exit 2
      ;;
  esac
  if [ "${#value}" -gt 128 ]; then
    echo "[ota-rollback] $label is too long" >&2
    exit 2
  fi
}

require_safe_dir() {
  label="$1"
  value="$2"
  case "$value" in
    /*) ;;
    *)
      echo "[ota-rollback] $label must be an absolute path: $value" >&2
      exit 2
      ;;
  esac
  case "$value" in
    /|/opt|/opt/|/etc|/etc/|*"/../"*|*/..)
      echo "[ota-rollback] unsafe $label: $value" >&2
      exit 2
      ;;
  esac
}

safe_service_name() {
  service="$1"
  case "$service" in
    *[!A-Za-z0-9_.@:-]*|""|*.service.service)
      return 1
      ;;
  esac
  case "$service" in
    gateway-services.service|gateway-health-watchdog.service|modbus-rtu@*.service|dlt645-driver@*.service|dio-driver@*.service|can-driver@*.service|compute-engine@*.service|ems-cluster@*.service|agc-avc@*.service|event-engine@*.service|local-display@*.service|local-kiosk@*.service|ky-ems.service|camera-service@*.service|mqtt-driver@*.service|mqtt-forwarder@*.service|system-monitor@*.service|mqtt-tls-tunnel@*.service)
      return 0
      ;;
  esac
  return 1
}

require_safe_id "jobId" "$JOB_ID"
require_safe_id "version" "$VERSION"
[ -z "$OTA_JOB_TOKEN" ] || require_safe_id "health token" "$OTA_JOB_TOKEN"
require_safe_dir "backupDir" "$BACKUP_DIR"
require_safe_dir "stagingDir" "$STAGING_DIR"
write_applying_marker

TIMESTAMP="$(date '+%Y-%m-%d %H:%M:%S')"
LOG_FILE="$STAGING_DIR/upgrade_history.log"
STATE_FILE="$STAGING_DIR/current_version.txt"
ROLLBACK_MARK="$STAGING_DIR/rollback_${JOB_ID}.txt"
RESTORE_LIST="$STAGING_DIR/rollback_${JOB_ID}_restored.txt"
RESTART_FILE="$STAGING_DIR/rollback_${JOB_ID}_restart_services.txt"
RESTORE_BACKUP_DIR="$BACKUP_DIR"
WORK_DIR="$STAGING_DIR/$JOB_ID"
REQUEST_WORK_DIR="$WORK_DIR"

mkdir -p "$BACKUP_DIR" "$STAGING_DIR"

IN_PROGRESS_FILE="$STAGING_DIR/ota-in-progress"
clear_in_progress_marker() {
  [ -f "$IN_PROGRESS_FILE" ] || return 0
  marker_job="$(sed -n 's/^jobId=//p' "$IN_PROGRESS_FILE" | sed -n '1p')"
  [ "$marker_job" = "$JOB_ID" ] || return 0
  rm -f "$IN_PROGRESS_FILE"
  python3 -c 'import os,sys; fd=os.open(sys.argv[1], os.O_RDONLY); os.fsync(fd); os.close(fd)' "$STAGING_DIR" 2>/dev/null || sync
}

write_rollback_proof() {
  [ -n "$OTA_JOB_TOKEN" ] || return 0
  python3 - "$STAGING_DIR" "$JOB_ID" "$VERSION" "$OTA_JOB_TOKEN" <<'PY'
import os
import sys

staging, job, version, token = sys.argv[1:]
target = os.path.join(staging, f"rollback_{job}_proof.txt")
temporary = target + ".tmp." + str(os.getpid())
try:
    with open(temporary, "x", encoding="ascii") as output:
        output.write(f"jobId={job}\nversion={version}\ntoken={token}\nstatus=succeeded\n")
        output.flush()
        os.fsync(output.fileno())
    os.link(temporary, target)
    directory = os.open(staging, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(directory)
    finally:
        os.close(directory)
finally:
    if os.path.exists(temporary):
        os.unlink(temporary)
PY
}

# Structured record in the same upgrade_history.log the edge service writes.
history_record() {
  printf '%s000,result=%s,jobId=%s,fromVersion=%s,reason=%s\n' "$(date +%s)" "$1" "$JOB_ID" "$VERSION" \
    "${OTA_ROLLBACK_REASON:-apply-failed}" >> "$LOG_FILE" 2>/dev/null || true
}

finish_rollback() {
  result=$?
  trap - EXIT HUP INT TERM
  set +e
  if [ "$result" -ne 0 ]; then
    history_record rollback-failed
    printf 'reason=ota-rollback-failed\njobId=%s\n' "$JOB_ID" > "$WATCHDOG_RUN_DIR/manual-stop"
    printf 'status=failed\njobId=%s\n' "$JOB_ID" >> "$ROLLBACK_MARK"
    echo "[$TIMESTAMP] [ota-rollback] failed; keep runtime stopped jobId=$JOB_ID" | tee -a "$LOG_FILE" >&2
    if command -v systemctl >/dev/null 2>&1 && [ -f "$RECOVERY_UNITS" ]; then
      while IFS= read -r service; do
        [ -n "$service" ] || continue
        safe_service_name "$service" || continue
        systemctl stop "$service" || echo "[ota-rollback] stop failed $service; operator recovery required" >&2
      done < "$RECOVERY_UNITS"
    fi
  fi
  cleanup_applying_marker
  exit "$result"
}

echo "[$TIMESTAMP] [ota-rollback] start jobId=$JOB_ID version=$VERSION artifact=$ARTIFACT_PATH" | tee -a "$LOG_FILE"

state_value() {
  key="$1"
  path="$2"
  awk -F= -v wanted="$key" '$1 == wanted { sub(/^[^=]*=/, ""); print; exit }' "$path"
}

rollback_scada() {
  state_path="$1"
  scada_root="$(state_value scadaRoot "$state_path")"
  previous_target="$(state_value scadaPreviousTarget "$state_path")"
  current_target="$(state_value scadaCurrentTarget "$state_path")"
  config_backup="$(state_value scadaConfigBackup "$state_path")"
  app_config="$(state_value scadaAppConfig "$state_path")"
  scada_service="$(state_value scadaService "$state_path")"

  require_safe_dir "scadaRoot" "$scada_root"
  require_safe_dir "scadaPreviousTarget" "$previous_target"
  require_safe_dir "scadaCurrentTarget" "$current_target"
  require_safe_dir "scadaConfigBackup" "$config_backup"
  require_safe_dir "scadaAppConfig" "$app_config"
  case "$previous_target" in "$scada_root"/releases/*) ;; *) echo "[ota-rollback] unsafe previous SCADA target" >&2; return 1 ;; esac
  case "$current_target" in "$scada_root"/releases/*) ;; *) echo "[ota-rollback] unsafe current SCADA target" >&2; return 1 ;; esac
  case "$config_backup" in "$scada_root"/backup/*) ;; *) echo "[ota-rollback] unsafe SCADA config backup" >&2; return 1 ;; esac
  [ -d "$previous_target" ] || { echo "[ota-rollback] previous SCADA release is missing: $previous_target" >&2; return 1; }
  [ -d "$current_target" ] || { echo "[ota-rollback] current SCADA release is missing: $current_target" >&2; return 1; }
  [ -f "$config_backup" ] || { echo "[ota-rollback] SCADA config backup is missing: $config_backup" >&2; return 1; }
  [ -f "$app_config" ] || { echo "[ota-rollback] SCADA app config is missing: $app_config" >&2; return 1; }
  active_target="$("$readlink_cmd" -f "$scada_root/current" 2>/dev/null || true)"
  [ "$active_target" = "$current_target" ] || {
    echo "[ota-rollback] active SCADA release changed; expected $current_target, got $active_target" >&2
    return 1
  }
  if [ -n "$scada_service" ] && ! safe_service_name "$scada_service"; then
    echo "[ota-rollback] unsafe SCADA service: $scada_service" >&2
    return 1
  fi

  config_before="$REQUEST_WORK_DIR/scada-config-before-rollback.json"
  cp -p "$app_config" "$config_before"
  ln -sfn "releases/$(basename "$previous_target")" "$scada_root/current.rollback"
  mv -Tf "$scada_root/current.rollback" "$scada_root/current"
  if ! cp -p "$config_backup" "$app_config"; then
    ln -sfn "releases/$(basename "$current_target")" "$scada_root/current.restore"
    mv -Tf "$scada_root/current.restore" "$scada_root/current"
    cp -p "$config_before" "$app_config" || true
    return 1
  fi

  # Boot recovery runs before gateway-services.service; never wait on units here.
  if [ -n "$scada_service" ] && [ "$SKIP_RESTART" != "1" ] && command -v systemctl >/dev/null 2>&1; then
    if ! systemctl restart "$scada_service" || ! systemctl is-active --quiet "$scada_service"; then
      ln -sfn "releases/$(basename "$current_target")" "$scada_root/current.restore"
      mv -Tf "$scada_root/current.restore" "$scada_root/current"
      cp -p "$config_before" "$app_config" || true
      systemctl restart "$scada_service" >/dev/null 2>&1 || true
      echo "[ota-rollback] SCADA service failed after rollback; restored current release" >&2
      return 1
    fi
  fi

  previous_version="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1], encoding="utf-8")).get("packageVersion", ""))' "$previous_target/manifest.json")"
  require_safe_id "previous SCADA version" "$previous_version"
  printf '%s\n' "$previous_version" > "$STAGING_DIR/applied_version.txt"
  {
    echo "jobId=$JOB_ID"
    echo "version=$previous_version"
    echo "packageType=scada"
    echo "rolledBackFromVersion=$VERSION"
    echo "scadaRoot=$scada_root"
    echo "scadaCurrentTarget=$previous_target"
    echo "scadaPreviousTarget=$current_target"
    echo "scadaAppConfig=$app_config"
    echo "scadaConfigBackup=$config_before"
    echo "scadaService=$scada_service"
  } > "${STATE_FILE}.tmp"
  mv "${STATE_FILE}.tmp" "$STATE_FILE"
  {
    echo "jobId=$JOB_ID"
    echo "rollbackFromVersion=$VERSION"
    echo "activeVersion=$previous_version"
    echo "packageType=scada"
    echo "rollbackAt=$TIMESTAMP"
    echo "scadaPreviousTarget=$previous_target"
  } > "$ROLLBACK_MARK"
  echo "[$TIMESTAMP] [ota-rollback] SCADA success jobId=$JOB_ID activeVersion=$previous_version" | tee -a "$LOG_FILE"
  history_record rollback
}

if [ -f "$REQUEST_WORK_DIR/package-type.txt" ] && grep -qx 'packageType=scada' "$REQUEST_WORK_DIR/package-type.txt"; then
  SCADA_INSTALL_STATE="$REQUEST_WORK_DIR/scada-install-state.txt"
  if [ ! -f "$SCADA_INSTALL_STATE" ]; then
    {
      echo "jobId=$JOB_ID"
      echo "rollbackFromVersion=$VERSION"
      echo "packageType=scada"
      echo "rollbackAt=$TIMESTAMP"
      echo "message=installer failed before activation state was written; installer rollback already handled"
    } > "$ROLLBACK_MARK"
    echo "[$TIMESTAMP] [ota-rollback] SCADA installer already restored the previous release" | tee -a "$LOG_FILE"
    clear_in_progress_marker
    exit 0
  fi
  rollback_scada "$SCADA_INSTALL_STATE"
  clear_in_progress_marker
  write_rollback_proof
  exit 0
fi

RECOVERY_UNITS="$STAGING_DIR/rollback_${JOB_ID}_attempted_services.txt"
: > "$RECOVERY_UNITS"
trap finish_rollback EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

if [ -f "$STATE_FILE" ]; then
  STATE_JOB_ID="$(awk -F= '/^jobId=/{print $2}' "$STATE_FILE" | tail -n 1)"
  if [ "${STATE_JOB_ID:-}" = "$JOB_ID" ]; then
    cp "$STATE_FILE" "$ROLLBACK_MARK"
    STATE_BACKUP_DIR="$(awk -F= '/^backupDir=/{print $2}' "$STATE_FILE" | tail -n 1)"
    case "${STATE_BACKUP_DIR:-}" in
      "$BACKUP_DIR"/*) RESTORE_BACKUP_DIR="$STATE_BACKUP_DIR" ;;
    esac
    STATE_WORK_DIR="$(awk -F= '/^workDir=/{print $2}' "$STATE_FILE" | tail -n 1)"
    case "${STATE_WORK_DIR:-}" in
      "$STAGING_DIR"/*) WORK_DIR="$STATE_WORK_DIR" ;;
    esac
  fi
fi

case "$WORK_DIR" in
  "$STAGING_DIR"/*) ;;
  *) WORK_DIR="" ;;
esac
if [ -n "${WORK_DIR:-}" ] && [ -f "$WORK_DIR/restart_services.txt" ]; then
  cp "$WORK_DIR/restart_services.txt" "$RESTART_FILE"
fi

if [ "$RESTORE_BACKUP_DIR" = "$BACKUP_DIR" ] && [ -d "$BACKUP_DIR/$JOB_ID" ]; then
  RESTORE_BACKUP_DIR="$BACKUP_DIR/$JOB_ID"
fi

python3 "$(dirname -- "$0")/runtime-upgrade-guard.py" rollback "$RESTORE_BACKUP_DIR"

if [ -f "$RESTORE_BACKUP_DIR/model-links.json" ]; then
  # 仅允许撤回当前任务，防止延迟回滚覆盖后续已上线的模型。
  python3 - "$RESTORE_BACKUP_DIR/model-links.json" <<'PY'
import json
import os
from pathlib import Path
import re
import sys

root = Path('/opt/modbus-gateway/config/runtime/models')
record = json.loads(Path(sys.argv[1]).read_text())
for value in (record['new'], record['old'], record['previous']):
    if value is not None and not re.fullmatch(r'releases/[A-Za-z0-9_-][A-Za-z0-9_.-]{0,127}', value):
        raise ValueError('invalid model rollback link')
current = root / 'current'
live = os.readlink(str(current)) if os.path.lexists(str(current)) else None
import hashlib
if live == record['new'] and record.get('expected') and hashlib.sha256(
        (root / live / 'model.ebdt').read_bytes()).hexdigest() != record['expected']:
    raise ValueError('current model digest changed')
if live not in (record['old'], record['new']):
    raise ValueError('model rollback superseded')
for name, target in [('current', record['old']), ('previous', record['previous'])]:
    path = root / name
    if target is None:
        if path.is_symlink():
            path.unlink()
        continue
    source = root / target
    if source.is_symlink() or not (source / '.verified').is_file():
        raise ValueError('missing verified model rollback target')
    temporary = root / ('.restore-' + name + '-' + str(os.getpid()))
    temporary.symlink_to(target)
    os.replace(str(temporary), str(path))
fd = os.open(str(root), os.O_RDONLY | os.O_DIRECTORY)
os.fsync(fd)
os.close(fd)
PY
  RESTART_FILE=""
fi

if [ -d "$RESTORE_BACKUP_DIR/opt" ] || [ -d "$RESTORE_BACKUP_DIR/etc" ]; then
  python3 - "$RESTORE_BACKUP_DIR" "$RESTORE_LIST" <<'PY'
import os
import shutil
import sys
import tempfile

backup_dir, restore_list = sys.argv[1:3]
restored = []

def atomic_copy2(src, dst):
    destination_dir = os.path.dirname(dst)
    fd, temporary_path = tempfile.mkstemp(
        prefix=f".{os.path.basename(dst)}.ota-rollback-",
        dir=destination_dir,
    )
    os.close(fd)
    try:
        shutil.copy2(src, temporary_path)
        with open(temporary_path, "rb") as fh:
            os.fsync(fh.fileno())
        os.replace(temporary_path, dst)
    finally:
        if os.path.exists(temporary_path):
            os.unlink(temporary_path)

for top in ("opt", "etc"):
    root = os.path.join(backup_dir, top)
    if not os.path.isdir(root):
        continue
    for current_root, _, files in os.walk(root):
        for name in files:
            src = os.path.join(current_root, name)
            rel = os.path.relpath(src, backup_dir)
            dst = os.path.join("/", rel)
            if dst.startswith("/opt/modbus-gateway/data/") or dst == "/opt/modbus-gateway/config/runtime/device_identity.json":
                print("[ota-rollback] preserve current identity or durable state: " + dst)
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            atomic_copy2(src, dst)
            restored.append(f"{src} -> {dst}")
with open(restore_list, "w", encoding="utf-8") as fh:
    for item in restored:
        fh.write(item + "\n")
PY
fi

if [ "$SKIP_RESTART" = "1" ] && [ -s "$RESTART_FILE" ]; then
  echo "[$TIMESTAMP] [ota-rollback] boot recovery: services start later via gateway-services.service" | tee -a "$LOG_FILE"
elif [ -s "$RESTART_FILE" ]; then
  command -v systemctl >/dev/null 2>&1 || { echo "[ota-rollback] systemctl required for requested service recovery" >&2; exit 1; }
  need_gateway_services_restart=0
  if [ -f "$RESTORE_LIST" ] && grep -qE -e '-> /opt/modbus-gateway/config/runtime/tls/|-> /etc/systemd/system/mqtt-tls-tunnel@\.service$' "$RESTORE_LIST"; then
    need_gateway_services_restart=1
  fi
  systemctl daemon-reload
  while IFS= read -r service; do
    [ -z "$service" ] && continue
    if ! safe_service_name "$service"; then
      echo "[$TIMESTAMP] [ota-rollback] unsafe restart service $service" | tee -a "$LOG_FILE" >&2
      exit 1
    fi
    printf '%s\n' "$service" >> "$RECOVERY_UNITS"
    if [ "$service" = "gateway-services.service" ]; then
      systemctl enable "$service"
      echo "[$TIMESTAMP] [ota-rollback] reloading or starting $service" | tee -a "$LOG_FILE"
      systemctl reload-or-restart "$service"
      systemctl is-active --quiet "$service"
      continue
    fi
    echo "[$TIMESTAMP] [ota-rollback] restarting $service" | tee -a "$LOG_FILE"
    systemctl restart "$service"
    systemctl is-active --quiet "$service"
  done < "$RESTART_FILE"
  if [ "$need_gateway_services_restart" -eq 1 ]; then
    if ! grep -qx 'gateway-services.service' "$RESTART_FILE"; then
      echo "[$TIMESTAMP] [ota-rollback] restarting gateway-services.service for tls restoration" | tee -a "$LOG_FILE"
      printf '%s\n' gateway-services.service >> "$RECOVERY_UNITS"
      systemctl enable gateway-services.service
      systemctl reload-or-restart gateway-services.service
      systemctl is-active --quiet gateway-services.service
    fi
  fi
fi

if [ -f "$RESTORE_BACKUP_DIR/previous_version.txt" ]; then
  cp "$RESTORE_BACKUP_DIR/previous_version.txt" "$STAGING_DIR/applied_version.txt"
fi
# Restore the pre-OTA version marker so the edge service (previousVersion,
# jobId checks) and operators see the version that is actually running.
if [ -f "$RESTORE_BACKUP_DIR/previous_state/current_version.txt" ]; then
  cp -p "$RESTORE_BACKUP_DIR/previous_state/current_version.txt" "$STATE_FILE.tmp.$$"
  printf 'rolledBackJobId=%s\nrolledBackAt=%s\n' "$JOB_ID" "$TIMESTAMP" >> "$STATE_FILE.tmp.$$"
  mv -f "$STATE_FILE.tmp.$$" "$STATE_FILE"
fi

{
  echo "status=succeeded"
  echo "jobId=$JOB_ID"
  echo "rollbackFromVersion=$VERSION"
  echo "artifact=$ARTIFACT_PATH"
  echo "restoreBackupDir=$RESTORE_BACKUP_DIR"
  echo "rollbackAt=$TIMESTAMP"
  echo "restoreList=$RESTORE_LIST"
} >> "$ROLLBACK_MARK"

clear_in_progress_marker
write_rollback_proof
history_record rollback
echo "[$TIMESTAMP] [ota-rollback] success jobId=$JOB_ID" | tee -a "$LOG_FILE"
exit 0
