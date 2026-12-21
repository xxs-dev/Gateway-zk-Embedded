"""在隔离根中用真实入口、装机记录和物理锁验证并行启动，全程不访问业务外设。"""
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


source = Path(sys.argv[1])
drivers = sys.argv[2:7]
modbus, dlt = sys.argv[7:9]
emulator = sys.argv[9:-1]
check(os.getpid() == 1 and os.environ.get("EDGE_GATEWAY_HAL") == "1" and
      sys.argv[-1] == "driver_entries", "必须使用独立的驱动测试环境")
fixtures = {
    "ModbusRtu": "test-lab/templates/device_modbus_rtu.json",
    "Dlt645Driver": "test-lab/templates/device_dlt645.json",
    "DioDriver": "test-lab/templates/device_dio.json",
    "CanDriver": "config/factory/runtime/devices/device_can0.json",
    "IecDriver": "config/examples/device_iec101_example.json",
}
check({Path(driver).name for driver in drivers} == set(fixtures), "驱动清单不全")
site = Path("/etc/edge-gateway-hal")
binding = site / "binding.conf"
check(not binding.exists() and not binding.is_symlink(), "测试目录不为空")
check((source / "deploy/hal-driver-restart.conf").read_text() ==
      "[Service]\nRestartPreventExitStatus=78\n", "HAL 实例的配置错误重启限制不符")
profile = json.loads((source / "tests/hal/fixtures/commissioned.json").read_bytes())
profile["serial"][0]["terminal"] = "PRIVATE_PORT_A"
profile["serial"].append(dict(profile["serial"][0], terminal="PRIVATE_PORT_B", candidate="/dev/ttyAS15", aliases=[]))
board = "device=chip01\nvendor=Tronlong\nproduct=MockBoard\ncarrierRevision=A\nwiringRevision=W1\ngeneration=3\n"
inventory = ("device=chip01\ngeneration=3\ninstalledMode=all-in-one\nrole=legacy\ncontrolledNodes=none\n"
             "standaloneInstalled=no\nprojectInstalled=no\nupsOwner=none\nclassifiedLegacy=yes\n")
approved = board + "profileId=offline-fixture\napproved=yes\nevidenceSource=manufacturer\n"
for key, name, data in [("profile", "profile.json", json.dumps(profile)),
                        ("manufacturer", "manufacturer.conf", board), ("inventory", "inventory.conf", inventory)]:
    (site / name).write_bytes(data.encode())
    approved += f"{key}Sha256={hashlib.sha256(data.encode()).hexdigest()}\n"
for suffix, minor in [("A", 16), ("B", 15)]:
    approved += f"keys.PRIVATE_PORT_{suffix}=dev:240:{minor}\nallow.PRIVATE_PORT_{suffix}=open,configure,transmit\n"
messages = {78: "HAL 拒绝启动，请检查运行开关、binding.conf、装机授权和端子配置。",
            1: "HAL 暂时无法启动，请检查资源占用和设备状态后重试。"}


database_marker = "db-only-837154"
warning = "设备配置存在告警，请在受控环境中核对设备参数。"
write_error = "无法写入校时状态，请检查运行目录。"


def clean(out, err):
    for token in (database_marker.encode(), b"/run/modbus-gateway/", b"PRIVATE_", b"fixture-private-marker", b"/etc/edge-gateway-hal", b"/dev/tty", b"dev:240:",
                  b"offline-fixture", b"chip01", b"MockBoard", b"Sanitizer", b"runtime error:"):
        check(token not in out and token not in err, "输出中发现私有标记或运行错误")


# 此标记故意不含其他禁用前缀，验证仅打印数据库字段也会失败。
for leaked in [(database_marker.encode(), b""), (b"", database_marker.encode())]:
    try:
        clean(*leaked)
    except RuntimeError:
        continue
    raise RuntimeError("未拦截数据库路径")


def command(driver, port="/dev/ttyAS16", option="--once"):
    name = {modbus: "ModbusRtu", dlt: "Dlt645Driver"}.get(driver, Path(driver).name)
    raw = (source / fixtures[name]).read_text(encoding="utf-8")
    config = json.loads(raw.replace("__SERIAL_DEVICE__", port).replace("__GPIO_ROOT__", "/sys/class/gpio"))
    if name == "CanDriver":
        config["protocol"]["can"]["manageInterface"] = False
        config["memoryStore"].update(backend="memory", sqlitePath=":memory:", maxPersistentSamples=0)
    tag = name + Path(port).name
    if name in ("ModbusRtu", "Dlt645Driver"):
        config["memoryStore"]["sharedMemoryName"] = "PRIVATE_MEMORY_" + tag
        config["memoryStore"]["sqlitePath"] = f"/tmp/{database_marker}-{tag}.sqlite"
    device = Path(folder) / ("PRIVATE_DEVICE_" + tag + ".json")
    device.write_text(json.dumps(config))
    return emulator + [driver, "--app-config", str(app), "--config", str(device), option]


def reject(driver, mode, expected, *args):
    run = subprocess.run(command(driver, *args), cwd=folder, capture_output=True, timeout=25)
    clean(run.stdout, run.stderr)
    lines = run.stderr.decode("utf-8").splitlines()
    check(run.returncode == expected and not run.stdout and lines and lines[-1] == messages[expected] and
          all(line == warning for line in lines[:-1]),
          f"{Path(driver).name} {mode} 拒绝启动不符，返回码 {run.returncode}")
    print(Path(driver).name, mode, run.returncode, flush=True)


@contextmanager
def running(driver, port, fail_write=False):
    # 只替换采集线程的启动。等待真实入口已取得端子租约并进入信号循环。
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        process = subprocess.Popen(command(driver, port), cwd=folder, stdout=out, stderr=err)
        try:
            deadline = time.monotonic() + 25
            while b" started" not in os.pread(out.fileno(), 4096, 0):
                check(process.poll() is None and time.monotonic() < deadline,
                      f"有效装机记录未就绪，退出码 {process.returncode}")
                time.sleep(0.05)
            yield process
            check(process.poll() is None, "实例提前退出")
            process.terminate()
            check(process.wait(timeout=15) == 0, "驱动未正常停机")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            out.seek(0)
            err.seek(0)
            stdout, stderr = out.read(), err.read()
            clean(stdout, stderr)
            name, fields = (("gateway daemon", "meters=3 mqtt=disabled mode=modbus_rtu") if driver == modbus
                            else ("dlt645 driver", "meters=2 mqtt=disabled mode=dlt645_2007 timeSync=disabled"))
            check(stdout.decode().splitlines() == [f"{name} started {fields}", f"{name} stopped"],
                  f"{name} 启停输出字段不符")
            errors = stderr.decode().splitlines()
            if fail_write:
                check(errors and errors.pop() == write_error, "没有收到脱敏的状态写失败提示")
            check(all(line == warning for line in errors), f"{name} 出现未知告警")


def sync_status():
    driver = next(item for item in drivers if Path(item).name == "Dlt645Driver")
    args = command(driver, option="--time-sync-status")
    status = Path("/run/modbus-gateway") / ("dlt645-time-sync-" + Path(args[-2]).name)
    status.parent.mkdir(exist_ok=True)

    def inspect(expected):
        run = subprocess.run(args, cwd=folder, capture_output=True, timeout=25)
        clean(run.stdout, run.stderr)
        lines = run.stdout.decode().splitlines()
        check(run.returncode == 0 and len(lines) == 3 and
              re.fullmatch(r"timeSync.enabled=false intervalMs=[0-9]+", lines[0]) and
              re.fullmatch(r"clock.trusted=(true|false) kernelRead=(true|false)", lines[1]) and
              lines[2] == "lastAttempt=" + expected and
              all(line == warning for line in run.stderr.decode().splitlines()), "校时诊断输出不符")

    inspect("none")
    status.write_text(json.dumps({"result": "failed", "message": "PRIVATE_ERROR", "reason": str(status)}))
    inspect("failed")
    status.write_text(json.dumps({"result": "PRIVATE_RESULT"}))
    inspect("unknown")
    status.write_text("PRIVATE_BROKEN")
    broken = subprocess.run(args, cwd=folder, capture_output=True, timeout=25)
    clean(broken.stdout, broken.stderr)
    check(broken.returncode == 1 and broken.stderr.decode().splitlines()[-1] ==
          "驱动运行失败，请检查应用配置和系统资源。", "损坏状态未按脱敏错误退出")
    status.unlink()
    # 让状态文件的临时路径是目录，确保普通用户和隔离根内的用户都会写失败。
    temporary = Path(str(status) + ".tmp")
    temporary.mkdir()
    with running(dlt, "/dev/ttyAS16", fail_write=True):
        pass
    temporary.rmdir()
    inspect("none")
    print("time-sync-status PASS", flush=True)


with tempfile.TemporaryDirectory(prefix="PRIVATE_FOLDER_") as folder:
    app = Path(folder) / "PRIVATE_APP.json"
    app.write_text('{"mqtt":{"enabled":false},"deviceConfigFiles":[]}')
    for mode in ("missing", "invalid"):
        if mode == "invalid":
            binding.write_text(approved + "fixture-private-marker")
        for driver in drivers + [modbus, dlt]:
            reject(driver, mode, 78)
    # 解锁后必须重新判断原来的损坏记录，再改为有效的授权。
    with binding.open() as record:
        fcntl.flock(record, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for driver in drivers:
            reject(driver, "invalid-busy", 1)
    for driver in drivers:
        reject(driver, "invalid-released", 78)
    binding.write_text(approved)
    with binding.open() as record:
        fcntl.flock(record, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for driver in drivers:
            reject(driver, "record-busy", 1)
    sync_status()
    reject(modbus, "unknown-port", 78, "PRIVATE_INVALID")
    reject(dlt, "diagnostic-invalid", 78, "PRIVATE_INVALID", "--read-address")
    # 空设备目录使首次打开端口失败，错误包含私有端子名，必须由入口脱敏。
    reject(dlt, "diagnostic-open", 1, "PRIVATE_PORT_A", "--read-address")
    with running(dlt, "/dev/ttyAS15") as second:
        with running(modbus, "/dev/ttyAS16") as first:
            reject(dlt, "alias-busy", 1, "/dev/ttySP1")
            reject(modbus, "same-port-busy", 1)
            check(first.pid != second.pid and first.poll() is None and second.poll() is None, "两个实例未同时持锁")
        with running(modbus, "/dev/ttyAS16"):
            reject(modbus, "second-still-busy", 1, "/dev/ttyAS15")
    with running(dlt, "/dev/ttySP1"):
        print("driver_entries concurrent/release/retry PASS", flush=True)
