#!/bin/bash
# 仅在私有挂载和进程空间中替换系统路径，任何挂载失败都停止测试。
set -euo pipefail
# 由 CTest 的 unshare 创建独立 PID 和挂载空间，拒绝直接执行。
[[ $$ == 1 && $(readlink /proc/self/ns/pid) == "$(readlink /proc/1/ns/pid)" ]] || exit 2
deploy=$1
profile=$2
shift 2
for root in /run /opt /etc /var/lib /usr/local/lib; do
    mount -t tmpfs -o mode=755 tmpfs "$root"
done
mkdir -p /run/systemd/units /run/tools /run/gateway-station /var/lib/edge-gateway-hal /etc/{edge-gateway-hal,modbus-gateway}
mkdir -p /opt/modbus-gateway/{bin,config,ota/{downloads,staging,backup}}
mount --bind /usr/bin /run/tools
mount -t tmpfs tmpfs /usr/bin
/run/tools/ln -s /run/tools/* /usr/bin/
# 只替换本次挂载内的工具链接。
rm -f /usr/bin/systemctl /usr/bin/systemd-run /usr/bin/tar /usr/bin/nohup
cat > /usr/bin/tar <<'SH'
#!/bin/sh
set -eu
if [ "$1" = -xzf ] && [ -f /run/replace-binding ]; then
    record=$(cat /run/replace-binding)
    case "$record" in binding.conf|approval-exchange.conf) ;; *) exit 2 ;; esac
    cp "/etc/edge-gateway-hal/$record" /run/binding-copy
    cp /run/binding-copy /etc/edge-gateway-hal/replacement
    mv /etc/edge-gateway-hal/replacement "/etc/edge-gateway-hal/$record"
fi
/run/tools/tar "$@"
if [ "$1" = -xzf ]; then
    for arg in "$@"; do :; done
    if [ -e /run/tamper ]; then echo changed > "$arg/payload"; fi
    if [ -e /run/add-site ]; then mkdir /etc/gateway-station; fi
    if [ -e /run/parent ]; then
        kill -KILL "$(cat /run/parent)"
        file=/etc/edge-gateway-hal/binding.conf
        if flock -n "$file" true; then touch /run/lost-lock; fi
        if flock -n /run/gateway-station/physical-* true; then touch /run/lost-lock; fi
        cp "$file" "$file.new"
        mv "$file.new" "$file"
    fi
fi
SH
chmod +x /usr/bin/tar
cp "$deploy"/ota-{apply.sh,rollback.sh,health-result.py} /opt/modbus-gateway/bin/
cp "$deploy"/{ota-hal-install.py,gateway-services.sh,gateway-health-watchdog.sh,runtime-upgrade-guard.py,production_role_policy.py} /opt/modbus-gateway/bin/
# 子进程复用包内真实核验入口，仅替换硬件只读探测。
printf '#!/bin/bash\nexec ' > /opt/modbus-gateway/bin/HalOtaOwner
printf '%q ' "${@:1:$#-1}" >> /opt/modbus-gateway/bin/HalOtaOwner
echo '"$@"' >> /opt/modbus-gateway/bin/HalOtaOwner
cp "$profile" /etc/edge-gateway-hal/profile.json
cp "$deploy/../config/factory/runtime/apps/mqtt-service.json" /run/mqtt-service.json
export EDGE_GATEWAY_HAL=1 OTA_HEALTH_VERIFY_SEC=0 OPENSSL_CONF=/dev/null
export PATH=/usr/bin:/bin:/usr/local/bin
guard=/opt/modbus-gateway/bin/runtime-upgrade-guard.py
while read -r file; do
    mkdir -p "$(dirname "$file")"
    cp "$deploy/hal-business-unit.conf" "$file"
done < <(python3 -IB "$guard" hal-list-fences)
openssl genrsa -out /run/sign.key 2048 2>/dev/null
openssl rsa -in /run/sign.key -pubout -out /etc/modbus-gateway/ota.pub 2>/dev/null
cat > /usr/bin/systemctl <<'SH'
#!/bin/sh
set -eu
for unit in "$@"; do :; done
case "$1" in
    show)
        if [ "$2" = "-p" ]; then
            if [ "$3" = "ExecCondition" ]; then echo "/opt/modbus-gateway/bin/runtime-upgrade-guard.py hal-unit $unit"
            elif [ -f /run/stopped ]; then echo inactive
            elif [ -f /run/unhealthy ]; then echo failed
            elif [ "$3" = "ActiveState" ]; then echo active
            else echo running; fi
            exit 0
        fi
        [ ! -f "/run/stop-$unit" ] || exit 1
        if [ -f /run/slow ]; then touch /run/query; sleep 0.25; fi
        if [ -f /run/disappear ] && [ "$unit" = dio-driver@io.service ]; then
            echo show >> /run/round
            if [ "$(wc -l < /run/round)" = 3 ]; then
                kill -KILL "$(cat /run/pid-can-driver@bus.service)"
                touch /run/stop-can-driver@bus.service
            fi
        fi
        printf 'LoadState=loaded\nActiveState=active\nSubState=running\nUnitFileState=enabled\nInvocationID=%s\nMainPID=%s\n' \
          "$(cat "/run/id-$unit")" "$(cat "/run/pid-$unit" 2>/dev/null || echo 0)"
        ;;
    restart)
        guard=/opt/modbus-gateway/bin/runtime-upgrade-guard.py
        python3 -IB "$guard" hal-unit "$unit"
        if python3 -IB "$guard" hal-unit mqtt-driver@unapproved.service 2>/dev/null; then exit 41; fi
        if [ -f /run/hold ]; then
            touch /run/waiting
            while [ -f /run/hold ]; do sleep 0.05; done
        fi
        if [ "$(cat "/run/job-$unit" 2>/dev/null || true)" != "$(cat /opt/modbus-gateway/ota/staging/ota_active_job.txt)" ]; then
            cp /opt/modbus-gateway/ota/staging/ota_active_job.txt "/run/job-$unit"
            cp "/run/id-$unit" "/run/original-$unit"
        fi
        echo "$unit" >> /run/restarts
        previous=$(cat "/run/original-$unit")
        current=$(tr abcdef bcdef1 < "/run/id-$unit")
        printf %s "$current" > "/run/id-$unit"
        INVOCATION_ID="$current" sleep 180 </dev/null >/dev/null 2>&1 &
        echo $! > "/run/pid-$unit"
        file=/opt/modbus-gateway/ota/staging/ota_active_job.txt
        job=$(sed -n 's/^jobId=//p' "$file")
        token=$(sed -n 's/^token=//p' "$file")
        version=$(sed -n 's/^target=//p' "/etc/edge-gateway-hal/approval-$job.conf")
        printf 'job=%s\ntoken=%s\nunit=%s\nmachine=GW\nversion=%s\ngeneration=3\npreviousInvocation=%s\ninvocation=%s\nready=yes\n' \
          "$job" "$token" "$unit" "$version" "$previous" "$current" > "/run/issued-$unit"
        if [ -e /run/auto ]; then cp "/run/issued-$unit" "/run/gateway-station/ready-$unit"; fi
        ;;
    is-active) [ ! -e /run/unhealthy ] ;;
esac
SH
cat > /usr/bin/systemd-run <<'SH'
#!/bin/sh
set -eu
unset EDGE_GATEWAY_HAL
if [ -f /run/manager ]; then export EDGE_GATEWAY_HAL="$(cat /run/manager)"; fi
while [ "$#" -gt 0 ]; do
    case "$1" in
        --setenv=*) export "${1#--setenv=}" ;;
        --) shift; exec "$@" ;;
        --*) ;;
        /*) break ;;
        *) exit 3 ;;
    esac
    shift
done
if [ -e /run/fallback ]; then echo 'systemd-run refused 1' >> /run/launch; exit 1; fi
if [ -e /run/async-change ]; then
    file=/etc/edge-gateway-hal/binding.conf
    cp "$file" "$file.new"
    mv "$file.new" "$file"
fi
echo "systemd-run $EDGE_GATEWAY_HAL $7" >> /run/launch
( result=0; "$@" || result=$?; echo "$7 $result" >> /run/exit ) </dev/null >>/run/async-log 2>&1 &
exit 0
SH
cat > /usr/bin/nohup <<'SH'
#!/bin/sh
echo "nohup $EDGE_GATEWAY_HAL $7" >> /run/launch
result=0
"$@" >>/run/async-log 2>&1 || result=$?
echo "$7 $result" >> /run/exit
exit "$result"
SH
chmod +x /usr/bin/systemctl /usr/bin/systemd-run /usr/bin/nohup
exec "$@"
