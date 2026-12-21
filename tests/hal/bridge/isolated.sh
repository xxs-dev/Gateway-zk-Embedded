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
if [[ "${!#}" = driver_entries || "${!#}" = watchdog_recovery ]]; then
    # 驱动和看门狗只在私有网络和空设备目录中运行，保留空设备与随机源。
    for node in null zero random urandom; do
        touch "/run/$node"
        mount --bind "/dev/$node" "/run/$node"
    done
    # 明确使用 0755，避免带粘滞位的可写目录阻止单用户隔离环境重定向到 /dev/null。
    mount -t tmpfs -o mode=755 tmpfs /dev
    mkdir /dev/shm
    for node in null zero random urandom; do
        touch "/dev/$node"
        mount --bind "/run/$node" "/dev/$node"
    done
    export EDGE_GATEWAY_HAL=1
    ulimit -c 0
    exec "$@"
fi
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
chmod +x /opt/modbus-gateway/bin/HalOtaOwner
if [ "${!#}" = legacy_rollback ]; then
    # 仅剥离新增入口，按 1.0 提交的三个原始文件摘要逐件核对后执行。
    mkdir /opt/legacy
    cp "$deploy"/{runtime-upgrade-guard.py,production_role_policy.py} /opt/legacy/
    sed '4,32d' "$deploy/ota-apply.sh" > /opt/legacy/ota-apply.sh
    sed '4,8d' "$deploy/ota-rollback.sh" > /opt/legacy/ota-rollback.sh
    sed -e '/^    candidate = len(sys.argv)/d' -e 's/if not candidate and len(sys.argv)/if len(sys.argv)/' \
        -e 's/status, rollback = sys.argv\[-5:\]/status, rollback = sys.argv[1:]/' \
        -e '/^    # HAL 候选/d' -e 's/if state is not None and not candidate:/if state is not None:/' \
        "$deploy/ota-health-result.py" > /opt/legacy/ota-health-result.py
    (cd /opt/legacy && sha256sum -c - <<'HASH'
eefd3137e25ff5a55d986f6cc9ec5601cd27f2b0e6d1dee090ab111b5c6520f3  ota-apply.sh
5c1c9cf20e3da05667846349d83a150aaafa2d824ea83d583505527a041c2c57  ota-rollback.sh
c24a9845209c411d659e583f13968b57fd6377059f8d2c191a21a8751b283ba0  ota-health-result.py
HASH
    )
    chmod +x /opt/legacy/*
fi
cp "$deploy/gateway-ota-recover.service" /opt/recover.service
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
if [[ "${!#}" = legacy_v2 || "${!#}" = scada_* ]]; then
    # 隔离环境临时签发一次性测试票据，走实际签名校验、忙检查和受理流程。
    python3 -IB - <<'PY'
import base64, ctypes as c, json, os, time
from pathlib import Path
lib = c.CDLL('libcrypto.so.1.1')
lib.EVP_PKEY_new_raw_private_key.restype = lib.EVP_MD_CTX_new.restype = c.c_void_p
key = c.c_void_p(lib.EVP_PKEY_new_raw_private_key(1087, None, os.urandom(32), c.c_size_t(32)))
public, size = c.create_string_buffer(32), c.c_size_t(32)
assert lib.EVP_PKEY_get_raw_public_key(key, public, c.byref(size)) == 1
folder = Path('/opt/modbus-gateway/config/maintenance-v2')
folder.mkdir()
(folder/'trusted-ticket-keys.json').write_text(json.dumps(dict(keys=[
    dict(keyId='lab',publicKey=base64.b64encode(public.raw).decode())])))
now = time.time_ns() // 1000000
for filename, ticket in [('ticket','field'), ('ticket-old','source'), ('ticket-shared','shared')]:
    fields = dict(ticketVersion=1,ticketId=ticket,keyId='lab',machineCode='GW',level=3,
        issuedAt=now,notBefore=now,expiresAt=now+300000,oneTime=ticket!='shared',actions=['ota.job'])
    if ticket == 'shared':
        fields['operator'] = dict(name='same-user')
    data = json.dumps(fields,
        sort_keys=True,separators=(',',':')).encode()
    message = b'GZ-FIELD-TICKET-V1\n' + data
    context = c.c_void_p(lib.EVP_MD_CTX_new())
    signature, size = c.create_string_buffer(64), c.c_size_t(64)
    assert lib.EVP_DigestSignInit(context, None, None, None, key) == 1
    assert lib.EVP_DigestSign(context,signature,c.byref(size),message,c.c_size_t(len(message))) == 1
    Path('/run/' + filename).write_bytes(b'.'.join(base64.urlsafe_b64encode(x).rstrip(b'=') for x in (data, signature.raw)))
PY
fi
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
        if [ -e /run/old ]; then echo "$unit" >> /run/old-restarts; exit 0; fi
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
        machine=$(sed -n 's/^machine=//p' "/etc/edge-gateway-hal/approval-$job.conf")
        printf 'job=%s\ntoken=%s\nunit=%s\nmachine=%s\nversion=%s\ngeneration=3\npreviousInvocation=%s\ninvocation=%s\nready=yes\n' \
          "$job" "$token" "$unit" "$machine" "$version" "$previous" "$current" > "/run/issued-$unit"
        if [ -e /run/auto ]; then cp "/run/issued-$unit" "/run/gateway-station/ready-$unit"; fi
        ;;
    is-active) [ -e /run/old ] || [ ! -e /run/unhealthy ] ;;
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
if [ -e /run/old ]; then
    "$@" </dev/null >>/run/old-log 2>&1 &
    exit 0
fi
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
if [[ "${!#}" = scada_key_* ]]; then
    openssl genrsa -out /run/other.key 2048 2>/dev/null
    openssl rsa -in /run/other.key -pubout -out /run/other.pub 2>/dev/null
fi
if [[ "${!#}" = scada_key_root_* ]]; then
    # 根目录公钥也只写到本例的临时文件系统。保留模拟器、真实加载器和已隔离的脚本。
    jail=/run/key-root
    mkdir -p "$jail"/{tmp,run,var/lib}
    mount --bind /run "$jail/run"
    mount --bind /run/tools "$jail/run/tools"
    for dir in /etc /opt /usr /bin /lib /lib64 /dev /proc /var/lib; do
        [[ -d "$dir" ]] || continue
        mkdir -p "$jail$dir"
        mount --rbind "$dir" "$jail$dir"
    done
    args=("$@")
    executable=$(($# - 2))
    touch "$jail/workflow"
    mount --bind "${args[executable]}" "$jail/workflow"
    args[executable]=/workflow
    cp /etc/modbus-gateway/ota.pub "$jail/ota.pub"
    exec /usr/sbin/chroot "$jail" "${args[@]}"
fi
exec "$@"
