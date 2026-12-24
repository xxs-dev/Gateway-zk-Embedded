"""只读分钟源。先隔离每站的连续时间块，再在块内建立十秒闭环仿真。"""
from collections import deque
import csv
from functools import lru_cache
import math
from pathlib import Path
import random

from site_limits import loads, validate
from site_teacher import State, evaluate, clip, device_protection

SITES = ("zhangzhuang_01", "demo_site_01")
FILES = ("zhangzhuang_01_14d", "demo_site_01_14d_tuned")
SEED = 250217


def configure(site, index, family):
    d = loads(Path(__file__).with_name("site_trueExport.json").read_bytes())
    rng = random.Random(f"{SEED}/{site}/{family}/{index}")
    fixed = family == "blind" and index < 6
    d.update(siteId=SITES[site], periodMs=10000, maxAgeMs=15000, revision=index+1)
    if index % 3:
        d.update(readbackToleranceKw=.5, heldQToleranceKvar=1., maxSkewMs=5000)
    c, s, v = d["capacity"], d["soc"], d["voltage"]
    r = (125 if site else 70) if fixed else rng.uniform(20, 250)
    scale = r/70
    grid = (125 if site else 70) if fixed else r*rng.uniform(.75, 1.3)
    transformer = (160 if site else 100) if fixed else grid/rng.uniform(.4, 1.)
    duration = (261/125 if site else 2) if fixed else rng.uniform(.5, 4)
    c.update(ratedKw=r, energyKwh=r*duration, transformerKva=transformer, gridKva=grid,
             gridPhaseKva=grid*.333, gridUseKva=grid*.328, pcsKva=r, pcsPhaseKva=r*.333,
             pcsUseKva=r*.33, importKw=grid*.99, exportKw=grid*.99,
             chargeKw=30*scale, dischargeKw=30*scale, rampPhaseKw=2*scale)
    if fixed and not site:
        c.update(gridPhaseKva=23.3, gridUseKva=23, pcsPhaseKva=23.3, importKw=69, exportKw=69)
        if index in (1, 4):
            c.update(gridKva=60, gridPhaseKva=20, gridUseKva=19.8, importKw=59.4, exportKw=59.4)
    lo, hi = ((15, 95) if index in (2, 4) else (10, 98)) if fixed else (
        rng.uniform(5, 25), rng.uniform(85, 99))
    s.update(socMin=lo, socLowRelease=lo+.5, socDischargeRampEnd=lo+2,
             socChargeRampStart=hi-1, socHighRelease=hi-.5, socMax=hi)
    d["s5"].update(reserveSoc=lo+5, reserveKw=3*scale)
    if site:
        d["s5"].update(mode="tou", planKw=[y*r/125 for y in (18, 0, -12, -24)])
    if fixed and index in (3, 4):
        v.update(uLowTrigger=208, uHighEnter=245)
    if not fixed:
        low, high = rng.uniform(205, 216), rng.uniform(238, 248)
        v.update(uDerateLow=low-5, uDeepLow=low-3, uLowTrigger=low, uLowExit=low+2,
                 uChargeMin=low+4, uChargeAux=low+1.6, uChargeSpread=low+6.3,
                 uHighExit=high-5, uHighEnter=high, uBoost=high+1)
        d["tariff"]["price"] = sorted(rng.uniform(.1, 1.5) for _ in range(4))
        d["enabled"] = [rng.random() > .12, rng.random() > .12, True, True, True, False]
        d["s4"]["mode"] = rng.choice(["trueExport", "highOnly"])
    for key in ("startKw", "stepKw", "boostStepKw", "limitKw"):
        d["s1"][key] *= scale
    for key in ("stepKw", "limitKw"):
        d["s4"][key] *= scale
        d["s2"][key] = [y*scale for y in d["s2"][key]]
    for key in ("gain", "gainDeep", "gainAlert"):
        value = d["s2"][key]
        d["s2"][key] = [min(.5, y*scale) for y in value] if key == "gain" else value*scale
    d["s3"]["demandKw"] = min(transformer, r*(.4 if site else 1))
    return validate(d)


@lru_cache(maxsize=2)
def history(root, site):
    path = Path(root)/FILES[site]/"history_14d_60s.csv"
    with path.open(encoding="utf-8-sig") as source:
        reader = csv.reader(source)
        header = next(reader)
        fields = "minuteOfDayNorm loadPa loadPb loadPc cnUa cnUb cnUc tqQa tqQb tqQc bmsSoc availChargeKw availDischargeKw"
        indexes = [header.index(name) for name in fields.split()]
        rows = [[float(row[i]) for i in indexes] for row in reader]
    if any(not all(map(math.isfinite, row)) for row in rows):
        raise ValueError("历史缺测不能当作健康样本")
    return rows


def partition(root, site, family):
    rows = history(root, site)
    a, b = int(len(rows)*.70), int(len(rows)*.85)
    # 两个切点各隔开 15 分钟。历史需量、旧动作和安全盒均不进入教师。
    return {"train": rows[:a], "valid": rows[a+15:b], "blind": rows[b+15:]}[family]


def stream(root, site, family, index, d, ticks):
    rows = partition(root, site, family)
    rng = random.Random(f"events/{SEED}/{site}/{family}/{index}")
    offset = rng.randrange(len(rows)-(ticks+5)//6+1)
    r = d["capacity"]["ratedKw"]
    ratio = r/(125 if site else 70)
    demand, state = deque(maxlen=90), State()
    previous, last, soc, old_minute = [0.]*3, None, None, None
    for k in range(ticks):
        row = rows[offset+k//6]
        minute = round(row[0]*1440) % 1440
        gap = k % 6 == 0 and (old_minute is None or minute != (old_minute+1) % 1440)
        old_minute = minute
        if gap:
            demand.clear()
            previous, last, soc = [0.]*3, None, row[10]
        if k % 120 == 0:
            event = rng.randrange(9)
            perturb = rng.uniform(.75, 1.20)
            if event == 5:
                soc = rng.choice([d["soc"]["socMin"], d["soc"]["socMax"]])
        load = [p*ratio*perturb - (r*.08 if event == 0 else 0) for p in row[1:4]]
        if event == 1:
            load = load[1:]+load[:1]
        grid = [p+y for p, y in zip(load, previous)]
        q = [p*ratio for p in row[7:10]]
        u = [y-.24*p+(15 if event == 2 else -12 if event == 3 else 0)
             for y, p in zip(row[4:7], previous)]
        if k % 733 == 500:
            u[0] = 256 if index % 2 else 197
        demand.append(sum(grid))
        # 缺独立直流、回读、双 SOC 和 PCS 电压，按明确的仿真假设补齐。
        x = grid+q+[math.hypot(p, y) for p, y in zip(grid, q)]+previous+[0.]*3+u
        x += previous+[0.]*3+u+list(map(abs, previous))+previous+[0.]*3
        x += [sum(x[6:9]), sum(x[27:30]), 0., soc, min(100., soc+.2), 600., 590.]
        # 永久保护放到片段末尾，保留五拍清除信号后的锁存观测。中间不模拟人工解锁。
        x += [r*2.]*4+[row[11]*r/125, row[12]*r/125, sum(demand)/len(demand),
                       sum(grid)-demand[-7] if len(demand)>6 else 0., 1., float(device_protection(False, 3 if k == ticks-6 else 0, False)), 1.]
        if index % 3:
            # 模拟实测漂移。保留确认设定和无功余量，不能用容差扩大容量圆。
            x[18] += .14
            x[21] += .4
        utc = (minute-d["tariff"]["utcOffsetMin"]) % 1440
        valid = k % 991 != 700
        rule = evaluate(d, x, state, (k+1)*d["periodMs"], utc=utc, gap=gap, valid=valid)
        selected = yield x, state, rule, utc, gap, valid
        last = rule.steps if selected is None else selected
        previous = [i/10 for i in last]
        soc = clip(soc+sum(previous)*100/(360*d["capacity"]["energyKwh"]), 0, 100)
