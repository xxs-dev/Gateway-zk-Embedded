#!/bin/bash
# 仅在私有挂载和进程空间中替换系统路径，任何挂载失败都停止测试。
set -euo pipefail
# 由 CTest 的 unshare 创建独立 PID 和挂载空间，拒绝直接执行。
[[ $$ == 1 && $(readlink /proc/self/ns/pid) == "$(readlink /proc/1/ns/pid)" ]] || exit 2
deploy=$1
profile=$2
shift 2
for root in /run /opt /etc /var/lib; do
    mount -t tmpfs -o mode=755 tmpfs "$root"
done
mkdir -p /run/tools /run/gateway-station /var/lib/edge-gateway-hal /etc/{edge-gateway-hal,modbus-gateway}
mkdir -p /opt/modbus-gateway/{bin,config,ota/{downloads,staging,backup}}
mount --bind /usr/bin /run/tools
mount -t tmpfs tmpfs /usr/bin
/run/tools/ln -s /run/tools/* /usr/bin/
# 只替换本次挂载内的工具链接。
rm -f /usr/bin/systemctl /usr/bin/systemd-run /usr/bin/tar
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
exec /run/tools/tar "$@"
SH
chmod +x /usr/bin/tar
cp "$deploy"/ota-{apply.sh,rollback.sh,health-result.py} /opt/modbus-gateway/bin/
cp "$deploy"/{runtime-upgrade-guard.py,production_role_policy.py} /opt/modbus-gateway/bin/
cp "$profile" /etc/edge-gateway-hal/profile.json
cp "$deploy/../config/factory/runtime/apps/mqtt-service.json" /run/mqtt-service.json
export EDGE_GATEWAY_HAL=1 OTA_HEALTH_VERIFY_SEC=0 OPENSSL_CONF=/dev/null
export PATH=/usr/bin:/bin:/usr/local/bin
openssl genrsa -out /run/sign.key 2048 2>/dev/null
openssl rsa -in /run/sign.key -pubout -out /etc/modbus-gateway/ota.pub 2>/dev/null
cat > /usr/bin/systemctl <<'SH'
#!/bin/sh
set -eu
for unit in "$@"; do :; done
case "$1" in
    show)
        if [ "$2" = "-p" ]; then
            if [ -f /run/unhealthy ]; then echo failed
            elif [ "$3" = "ActiveState" ]; then echo active
            else echo running; fi
            exit 0
        fi
        [ ! -f "/run/stop-$unit" ] || exit 1
        if [ -f /run/disappear ] && [ "$unit" = dio-driver@io.service ]; then
            touch /run/stop-can-driver@bus.service
        fi
        printf 'LoadState=loaded\nActiveState=active\nSubState=running\nUnitFileState=enabled\nInvocationID=%s\n' "$(cat "/run/id-$unit")"
        ;;
    restart) echo "$unit" >> /run/restarts ;;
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
        *) ;;
    esac
    shift
done
exit 1
SH
chmod +x /usr/bin/systemctl /usr/bin/systemd-run
exec "$@"
