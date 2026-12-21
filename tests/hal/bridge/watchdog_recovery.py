"""在私有根中运行完整的看门狗，用替身记录每一次服务管理操作。"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


check(os.getpid() == 1 and sys.argv[-1] == "watchdog_recovery", "必须在隔离环境中运行")
home = Path("/opt/modbus-gateway/bin")
watchdog = home / "gateway-health-watchdog.sh"
shutil.copyfile(Path(sys.argv[1]) / "deploy" / watchdog.name, watchdog)
(home / "runtime-upgrade-guard.py").write_text("import sys\nsys.exit(sys.argv[1:] != ['hal-start'])\n")
services = home / "gateway-services.sh"
services.write_text('#!/bin/sh\n[ "$1" = list ] && cat /run/desired\n')
services.chmod(0o755)
manager = home / "manager"
manager.write_text("""#!/bin/sh
echo "$@" >>/run/calls
case "$1" in
  show)
    if [ "$3" = --property=ActiveState ]; then echo active; exit 0; fi
    [ "$3 $4 $5 $6" = "-p ExecMainCode -p ExecMainStatus" ] || exit 2
    [ ! -f /run/show-failed ] || exit 1
    cat "/run/$2" ;;
  is-active) [ ! -f "/run/$3" ] ;;
  reset-failed) : >"/run/$2" ;;
  restart|start) rm -f "/run/$2" ;;
  *) exit 2 ;;
esac
""")
manager.chmod(0o755)
state = Path("/run/state")
calls = Path("/run/calls")
launcher = "gateway-services.service"
units = [f"{name}@first.service" for name in
         ("modbus-rtu", "dlt645-driver", "dio-driver", "can-driver", "iec-driver")]
other, unrelated = "modbus-rtu@second.service", "custom@third.service"
Path("/run/desired").write_text("\n".join(units + [other, unrelated]) + "\n")


def fail(unit, status=78, code="1"):
    Path("/run", unit).write_text(f"ExecMainStatus={status}\nExecMainCode={code}\n")


def cycle(now, expected, action, hal=True):
    calls.write_text("")
    env = dict(os.environ, WATCHDOG_SYSTEMCTL_BIN=str(manager), WATCHDOG_STATE_DIR=str(state),
               WATCHDOG_STARTUP_GRACE_SEC="0", WATCHDOG_FAILURE_THRESHOLD="1", WATCHDOG_RECOVERY_VERIFY_SEC="0",
               WATCHDOG_NOW_EPOCH=str(now), WATCHDOG_NOW_MONOTONIC=str(now), EDGE_GATEWAY_HAL=str(int(hal)))
    run = subprocess.run(["/bin/sh", str(watchdog), "check"], env=env, timeout=25)
    lines = calls.read_text().splitlines()
    events = [s for s in lines if s.startswith(("start ", "restart ", "reset-failed ", "reboot"))]
    if events and hal:
        for index, line in enumerate(lines):
            if "ExecMainCode" in line:
                check(index < lines.index(events[0]), "清除失败状态前必须先查询所有实例")
    check(events == [s for u in expected for s in
                     ("reset-failed " + u, ("start " if u == launcher else "restart ") + u)], str(events))
    result = json.loads((state / "status.json").read_text())
    check(run.returncode in (0, 1) and result["lastAction"] == action and result["recoveryFailures"] == 0,
          str(result))
    if action == "driver-recovery-deferred":
        check(result["status"] == "degraded" and units[0] in result["missingUnits"], "丢失配置错误告警")
    return lines


for unit in units:
    fail(unit)
fail(units[0], code="exited")
for now in (1000, 1121, 1242):
    calls_this_round = cycle(now, [], "driver-recovery-deferred")
    for unit in units:
        check(f"show {unit} -p ExecMainCode -p ExecMainStatus" in calls_this_round, "未查询驱动退出原因")

# 即使启动器也已退出，仍只恢复可重试实例。信号终止与正常退出 78 必须分开。
fail(launcher, 1)
fail(other, 1)
fail(unrelated)
fail(units[1], code="2")
lines = cycle(1363, [units[1], other, unrelated], "driver-recovery-deferred")
for unit in units + [other]:
    check(lines.index(f"show {unit} -p ExecMainCode -p ExecMainStatus") <
          lines.index("reset-failed " + units[1]), "清除失败记录前未核实退出原因")
cycle(1370, [], "recovery-cooldown")
cycle(1484, [], "driver-recovery-deferred")
Path("/run", units[0]).write_text("ExecMainStatus=78\n")
cycle(1605, [], "driver-recovery-deferred")

# 修复后运维可显式启动，下一轮允许启动器恢复，再次出现普通故障也会恢复。
for unit in units:
    subprocess.run([str(manager), "start", unit], check=True)
cycle(1726, [launcher], "gateway-started")
fail(other, 1)
cycle(1847, [other], "units-restarted")
cycle(1968, [], "none")
# 只有启动器也退出时才有整批拉起和累计整机失败的风险。两种情况分别验证。
fail(units[0], 0, "0")
cycle(2100, [], "driver-recovery-deferred")
fail(launcher, 1)
for now in (2221, 2342, 2463):
    lines = cycle(now, [], "driver-recovery-deferred")
    check(f"show {units[0]} -p ExecMainCode -p ExecMainStatus" in lines, "未核实零态")
for index, (code, status) in enumerate([("4", 1), ("5", 1), ("6", 1), ("", 0), ("invalid", 0),
                                        ("1", ""), ("exited", "bad"), ("1", "078"), ("1", 256), ("2", 0)]):
    fail(units[0], status, code)
    cycle(2600 + index * 121, [], "driver-recovery-deferred")
fail(units[0], 1)
Path("/run/show-failed").touch()
cycle(3900, [], "driver-recovery-deferred")
Path("/run/show-failed").unlink()
fail(units[0], 0, "0")
for unit, code in zip(units[1:], ["killed", "dumped", "3", "exited"]):
    fail(unit, 0 if code == "exited" else 9, code)
fail(other, 1)
cycle(4021, units[1:] + [other], "driver-recovery-deferred")
subprocess.run([str(manager), "start", units[0]], check=True)
cycle(4142, [launcher], "gateway-started")
Path("/var/lib/edge-gateway-hal").rmdir()
fail(other, 1)
fail(units[0])
fail(units[1], 0, "0")
legacy = cycle(4263, [units[0], units[1], other], "units-restarted", False)
check(not any("ExecMainCode" in line for line in legacy), "默认路径不应依赖退出码探测")
print("watchdog_recovery PASS")
