"""选取连续 24 小时的晴天高压片段，以两套张庄配置做相同的十秒反馈试验。"""
import csv
import hashlib
import io
import json
import math
from pathlib import Path
import subprocess
import sys
import zipfile

from site_limits import loads
from site_teacher import State, evaluate, RULE_ONLY


def sunny_day(archive):
    with zipfile.ZipFile(archive) as source:
        raw = source.read("history_14d_60s.csv")
        profile = json.loads(source.read("site_profile.json"))
    if hashlib.sha256(raw).hexdigest() != profile["historySha256"] or profile["stepSeconds"] != 60:
        raise ValueError("历史摘要或采样周期不符")
    rows = []
    for row in csv.DictReader(io.StringIO(raw.decode("utf-8-sig"))):
        minute = round(float(row["minuteOfDayNorm"])*1440)
        load, u, q = [[float(row[key+i]) for i in "abc"] for key in ("loadP", "cnU", "tqQ")]
        available = [float(row["avail"+key+"Kw"])*70/125 for key in ("Charge", "Discharge")]
        if not all(map(math.isfinite, load+u+q+available)):
            raise ValueError("历史数据缺测")
        rows.append((minute, load, u, q, available))
    # 用原始次日越压分钟数选段，选段不依赖两套策略的输出。
    days = []
    for start, row in enumerate(rows):
        if row[0] != 1020 or start+1440 > len(rows):
            continue
        day = rows[start:start+1440]
        if all(r[0] == (1020+j) % 1440 for j, r in enumerate(day)):
            days.append((sum(max(r[2]) > 242 for r in day[930:]), start))
    count, start = max(days)
    print("historySha256", profile["historySha256"], "startIndex", start, "rawHighMinutes", count)
    return rows[start:start+1440]


def replay(rows, d, binary=None, fixture=None):
    trace, expected = io.StringIO(), []
    mask = sum(1 << i for i, on in enumerate(d["enabled"]) if on)
    if d["periodMs"] != 10000:
        raise ValueError("只支持十秒配置")
    state, prev, soc = State(), [0.]*3, 93.4
    full = exact = high = stopped = active = unavailable = 0
    reverse = incremental = discharge = other_export = 0.
    for tick in range(len(rows)*6):
        minute, load, volts, q, available = rows[tick//6]
        if tick == 930*6:
            morning_soc = soc
        grid = [p+y for p, y in zip(load, prev)]
        # 沿用 universal_data 的电压灵敏度、直流假设及理想跟随。两路 SOC 同值。
        u = [v-.24*p for v, p in zip(volts, prev)]
        x = grid+q+[math.hypot(p, y) for p, y in zip(grid, q)]+prev+[0.]*3+u
        x += prev+[0.]*3+u+list(map(abs, prev))+prev+[0.]*3
        x += [sum(x[6:9]), sum(x[27:30]), 0., soc, soc, 600., 590.]
        x += [140.]*4+available+[0., 0., 1., 0., 1.]
        utc = (minute-d["tariff"]["utcOffsetMin"]) % 1440
        sample = (tick+1)*10000
        rule = evaluate(d, x, state, sample, utc=utc)
        if binary:
            print(int(tick == 0), mask, int(d["s4"]["mode"] == "trueExport"), sample, sample, sample,
                  1, 1, 0, utc, 0, 0, *x, file=trace)
            expected.append((rule.status, *rule.steps, rule.reasons, state.headroomLatch, rule.request[4]))
        stopped += rule.status != RULE_ONLY
        prev = [i/10 for i in rule.steps]
        net = sum(rule.steps)/10
        soc += net*100/(360*d["capacity"]["energyKwh"])
        if tick >= 930*6:
            # 0.1 kW 为最小整数档。进入连续降额后，剩余允许量可能不足一档。
            exact += soc >= d["soc"]["socMax"]
            full += soc >= d["soc"]["socMax"]-.1
            unavailable += rule.charge < .1 and soc >= d["soc"]["socChargeRampStart"]
            high += max(u) > 242
        export = max(0., -sum(load)-net)
        reverse += export/360
        if rule.request[4] < 0 and net < 0:
            active += 1
            discharge -= net/360
            incremental += max(0., export-max(0., -sum(load)))/360
        elif net < 0:
            other_export += max(0., export-max(0., -sum(load)))/360
    if binary:
        lines = subprocess.check_output([binary, fixture, "parity"], input=trace.getvalue(), text=True).splitlines()
        if len(lines) != len(expected):
            raise AssertionError("C++ 输出拍数不符")
        for tick, (line, ref) in enumerate(zip(lines, expected)):
            fields = line.split()
            # 沿用 site_parity_test 输出顺序，逐拍复核状态、三相档位、原因、锁存和 S5 目标。
            actual = tuple(float(fields[i]) for i in (0, 10, 11, 12, 13, 41, 48))
            if actual != ref:
                raise AssertionError((tick, actual, ref))
        print("matchedTicks", len(lines))
    return dict(soc0830=morning_soc, nearFullMinutes=full/6, fullMinutes=exact/6, noChargeMinutes=unavailable/6,
                highMinutes=high/6, stoppedTicks=stopped, otherDischargeExportKwh=other_export,
                releaseMinutes=active/6, releaseKwh=discharge, releaseExportKwh=incremental, totalExportKwh=reverse)


if __name__ == "__main__":
    data = sunny_day(sys.argv[1])
    for name in ("policy_site_limits.json", "site_night_headroom.json"):
        fixture = Path(__file__).with_name(name)
        config = loads(fixture.read_bytes())
        binary = sys.argv[2] if len(sys.argv) > 2 else None
        print(name, json.dumps(replay(data, config, binary, fixture), indent=2))
