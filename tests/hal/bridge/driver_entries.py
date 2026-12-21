"""在隔离根内用真实驱动检查缺失和损坏的绑定，不接触外设。"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


source = Path(sys.argv[1])
drivers = sys.argv[2:7]
emulator = sys.argv[7:-1]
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
for name in ("profile.json", "inventory.conf"):
    (site / name).write_text("fixture=yes\n")
with tempfile.TemporaryDirectory() as folder:
    app = Path(folder) / "app.json"
    app.write_text('{"mqtt":{"enabled":false},"deviceConfigFiles":[]}')
    for mode in ("missing", "invalid"):
        if mode == "invalid":
            binding.write_text("fixture-private-marker")
        for driver in drivers:
            name = Path(driver).name
            raw = (source / fixtures[name]).read_text(encoding="utf-8")
            config = json.loads(raw.replace("__SERIAL_DEVICE__", "/dev/ttyAS16")
                                .replace("__GPIO_ROOT__", "/sys/class/gpio"))
            if name == "CanDriver":
                config["protocol"]["can"]["manageInterface"] = False
                config["memoryStore"].update(backend="memory", sqlitePath=":memory:", maxPersistentSamples=0)
            device = Path(folder) / "device.json"
            device.write_text(json.dumps(config))
            result = subprocess.run(emulator + [driver, "--app-config", str(app), "--config", str(device), "--once"],
                                    cwd=folder, capture_output=True, timeout=15)
            lines = result.stderr.decode("utf-8", "replace").splitlines()
            check(result.returncode == 78 and lines and
                  lines[-1] == "HAL 拒绝启动，请检查运行开关、binding.conf、装机授权和端子配置。" and
                  b"fixture-private-marker" not in result.stderr + result.stdout,
                  f"{name} {mode} 未按约定拒绝启动，返回码 {result.returncode}")
            print(name, mode, result.returncode, lines[-1])
