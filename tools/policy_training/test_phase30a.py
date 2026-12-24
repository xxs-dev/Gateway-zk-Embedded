"""模拟数据只验证离线流程，不产生可用于现场的签名。"""
from copy import deepcopy
import json
import os
from pathlib import Path
import tempfile
import unittest

import train_incremental as job
from score_shadow import score, eligible, RED, RARE, frozen, replay, voltage_quality, voltage_gate


def evidence(binary="b"*64):
    points = dict(a=[0., 1., 0.], b=[1., 0., 0.], external=[244., 230., 230.], q=[0.]*3,
                  price=1., load=3., pv=0.)
    scene = dict(chargeEfficiency=.95, dischargeEfficiency=.96, delay=1, energyKwh=140, seconds=2,
                 J=[[-.4, 0., 0.], [0., -.4, 0.], [0., 0., -.4]], calibrated=True, soc=50.,
                 socMin=10., socMax=98., high=243., low=210., phaseKva=23., exportKw=69.,
                 terminalPrice=.5, demandFee=1., ticks=[points]*20)
    template = dict(boot=1, station=123, paired=True, healthy=True, events=list(RARE),
                    a=[0., 1., 0.], b=[1., 0., 0.], teacher=[1., 0., 0.], fallbackA=False, fallbackB=False,
                    inferUs=100., chainUs=1000., queueUs=40., clipRatio=.05)
    rows = [dict(template, ms=i*2000, aSeq=i, bSeq=i, tier=i%4) for i in range(43200)]
    return dict(station=123, aSha="a"*64, bSha=binary, configSha="c"*64, gain=1, boot=1, start=0, end=86400000,
                program=1, mapping=1, aKind="model", teacherSha=job.TEACHER, independentTeacher=True,
                periodMs=2000, clockReset=False, violations=dict.fromkeys(RED, 0), ticks=rows,
                enabled=list(RARE), tiers=[0, 1, 2, 3], boundary=dict(dualSoc=100, hardStop=100), ratedKw=70.,
                scenarios=[scene], primary="voltage")


def dataset():
    d = json.loads(Path(__file__).with_name("site_trueExport.json").read_bytes())
    other = deepcopy(d)
    other["voltage"]["uHighEnter"] = 245
    def make(day, index, n):
        rows = []
        for i in range(n):
            x = [0.]*54
            x[24:27] = x[15:18] = [230.]*3
            x[39:41] = [50.]*2
            x[41:43] = [500.]*2
            x[43:49] = [200.]*6
            x[51] = x[53] = 1.
            rows.append(dict(station=1, ms=day*86400000+2000*(i+1), config=index, quality=True, points=x))
        return rows
    return dict(window=[1, 4*86400000], teacher=job.TEACHER, configs=dict(train=d, blind=other),
                new=make(2, "train", 120), history=make(1, "train", 120), blind=make(3, "blind", 64),
                allowed=["EXAMPLE_01"])


class Shadow(unittest.TestCase):
    def test_all_red_lines_unpaired(self):
        e = evidence()
        for key in RED:
            row = dict(e["ticks"][0], paired=False, red={key: 1})
            self.assertEqual(score(dict(e, ticks=[row]))["status"], "REJECT", key)
        self.assertEqual(score(dict(e, ticks=[dict(row, red={}, b=[float("nan")]*3)]))["status"], "REJECT")

    def test_rule_and_model(self):
        e = evidence()
        for kind in ("rule", "model"):
            r = score(dict(e, aKind=kind), 100)
            self.assertEqual(r["status"], "PASS", r)
            self.assertEqual(r["blocks"], 96)
            self.assertTrue(eligible(r, e, 100))
            self.assertFalse(eligible(r, e, 86500))
            self.assertFalse(eligible(r, dict(e, gain=2), 100))
            r["healthy"] = 1
            self.assertFalse(eligible(r, e, 100))

    def test_incomplete(self):
        e = evidence()
        self.assertEqual(score(dict(e, tiers=[9]))["status"], "HOLD")
        self.assertEqual(score(dict(e, boundary=dict(dualSoc=99, hardStop=100)))["status"], "HOLD")
        self.assertEqual(score(dict(e, clockReset=True))["status"], "HOLD")
        self.assertEqual(score(dict(e, ticks=e["ticks"][151:]))["status"], "HOLD")
        for i in range(0, 43200, 80):
            e["ticks"][i]["bSeq"] = -1
        self.assertEqual(score(e)["status"], "HOLD")
        for i, row in enumerate(e["ticks"]):
            row.update(bSeq=i, healthy=i%10 != 0)
        self.assertEqual(score(e)["status"], "HOLD")

    def test_reliability(self):
        e = evidence()
        for row in e["ticks"][:100]:
            row["fallbackB"] = True
        self.assertEqual(score(e)["status"], "REJECT")
        e["aKind"] = "rule"
        self.assertEqual(score(e)["status"], "PASS")
        for row in e["ticks"][:500]:
            row["inferUs"] = 101.
        self.assertEqual(score(e)["status"], "REJECT")
        for row in e["ticks"][:500]:
            row["inferUs"] = 99.
        for row in e["ticks"][:10]:
            row["clipRatio"] = .16
        self.assertEqual(score(e)["status"], "REJECT")

    def test_voltage_quality(self):
        data = voltage_quality([[198, 204.6, 235.4], [197.9, 235.5, 220], [220, 223, 222]])
        self.assertEqual(data["spread3Count"], 1)
        self.assertEqual(data["singlePhase"]["qualifiedRate"], 7/9)
        self.assertEqual(data["symmetric"]["qualifiedRate"], 6/9)
        self.assertEqual(data["singlePhase"]["outsideTicks"], 1)
        self.assertEqual(data["symmetric"]["underTicks"], 2)
        self.assertEqual(data["singlePhase"]["overTicks"], 1)
        self.assertFalse(all(voltage_gate(voltage_quality([[220]*3]*3), data).values()))
        for bad in ([], [[1, 2]], [[220, 220, float("nan")]]):
            with self.assertRaises(ValueError):
                voltage_quality(bad)
        e = evidence()
        e["scenarios"][0]["ticks"] = [dict(t, external=[235.6, 230., 230.],
                                            a=[1., 0., 0.], b=[0., 0., 0.]) for t in e["scenarios"][0]["ticks"]]
        result = score(e)
        self.assertFalse(result["replay"][0]["voltageGates"]["singlePhase.overTicks"])
        self.assertEqual(result["status"], "REJECT")

    def test_feedback(self):
        e = evidence()
        scene = e["scenarios"][0]
        self.assertLess(replay(scene, "b")["voltage"], replay(scene, "a")["voltage"])
        scene["delay"] = 20
        self.assertEqual(score(e)["status"], "REJECT")
        scene["delay"] = 1
        scene["soc"] = 98.
        self.assertEqual(score(e)["status"], "REJECT")
        scene["chargeEfficiency"] = 0
        self.assertEqual(score(e)["status"], "HOLD")

    def test_clipping_and_evidence_integrity(self):
        e = evidence()
        for r in e["ticks"][:500]:
            r["chainUs"] = 1001
        self.assertEqual(score(e)["status"], "REJECT")
        for r in e["ticks"][:500]:
            r["chainUs"] = 1000
        e["ticks"][42]["trip"] = True
        self.assertEqual(score(e)["status"], "REJECT")
        e["ticks"][42]["trip"] = False
        del e["violations"][RED[0]]
        self.assertEqual(score(e)["status"], "HOLD")

    def test_tariff(self):
        e = evidence()
        scene = e["scenarios"][0]
        scene["costFloor"] = 1.
        scene["ticks"] = [dict(t, price=2., a=[0., 1., 0.], b=[0., 0., 0.]) for t in scene["ticks"]]
        self.assertEqual(score(dict(e, primary="cost"))["status"], "PASS")
        scene["ticks"][1]["b"] = [100., 0., 0.]
        self.assertEqual(score(dict(e, primary="cost"))["status"], "REJECT")

    def test_refuse_training(self):
        data = dataset()
        with tempfile.TemporaryDirectory() as path:
            with self.assertRaises(ValueError):
                job.train(data, path, device="cpu")
            self.assertTrue((Path(path)/job.key(data, 30)/"failure.json").exists())
        self.assertNotEqual(job.key(data, 30), job.key(data, 31))
        for bad in (dict(data, teacher="old"), dict(data, blind=data["new"])):
            with self.assertRaises(ValueError):
                job.mixture(bad, job.Minimum(100, 1, 1, 32), 30)
        data["new"][0]["prediction"] = [0]*3
        with self.assertRaises(ValueError):
            job.mixture(data, job.Minimum(100, 1, 1, 32), 30)

    def test_training(self):
        with tempfile.TemporaryDirectory() as path:
            run(path, "cpu")


def run(path, device, data=None):
    minimum = job.Minimum() if data else job.Minimum(100, 1, 1, 32)
    data = data or dataset()
    dest = job.train(data, path, device=device, minimum=minimum)
    assert job.train(data, path, device=device, minimum=minimum) == dest
    info = json.loads((dest/"complete.json").read_bytes())
    report = json.loads((dest/"eval_report.json").read_bytes())
    print(report, flush=True)
    unit = len(data["new"])//3
    assert info["blindPassed"] and report["mix"] == [3*unit, 4*unit, 3*unit]
    assert sum(report["trees"]) == 172 and info["testOnly"]
    e = evidence(info["bSha"])
    # 两侧按各自模型逐拍重算。固定基线把更多充电量分到低压相。
    baseline = job.ebdt.encode_ebdt([[{"leaf": k}] for k in [-1, 1, 0, 0, 0, 0, 1]], 1, schema=job.SCHEMA)
    scene = e["scenarios"][0]
    scene["site"] = data["configs"]["train"]
    scene["ticks"][0].update(points=data["new"][0]["points"], phaseLoad=[1., 1., 1.], utc=0)
    e.update(aSha=job.ebdt.digest(baseline), configSha=job.digest(scene["site"]))
    # 越限相由 S1 定向，两边动作相同时必须拒绝“改善”结论。
    locked = job.gate(dest, e, now=100, baseline=baseline)
    assert locked["status"] == "REJECT" and "主指标未改善2%" in locked["reasons"]
    # 在 S1 未触发的区间检验模型对 S2 的分相贡献。
    scene["high"] = 235.4
    scene["ticks"][0]["external"] = [236., 234., 222.]
    for result in ("PASS", "HOLD", "REJECT"):
        if result == "HOLD":
            e["boundary"]["dualSoc"] = 99
        if result == "REJECT":
            e["violations"]["wrongSign"] = 1
        r = job.gate(dest, e, now=100, baseline=baseline)
        assert r["status"] == result and "credential" not in r, r
        print(device, result, info, r.get("upper95"), r.get("replay"))
    try:
        frozen(dest/"complete.json", {"invalid": True})
    except FileExistsError:
        return
    raise AssertionError("不可覆盖归档")


def large_fixture():
    """用平稳合成观测跑默认规模，覆盖作业预算与文件回读。不可替代多站现场盲测。"""
    data = dataset()
    data.update(window=[1, 40*86400000], simulation=True)

    def ticks(day, index, count):
        for i in range(count):
            yield dict(data["history"][0], ms=day*86400000+2000*(i+1), config=index)

    data["new"] = [row for day in range(2, 9) for row in ticks(day, "train", 14286)]
    data["blind"] = []
    for i in range(30):
        index = "blind"+str(i)
        site = deepcopy(data["configs"]["train"])
        site["voltage"]["uHighEnter"] = 243+(i+1)/10
        data["configs"][index] = site
        data["blind"].extend(ticks(9+i, index, 10000))
    return data


if __name__ == "__main__":
    if os.environ.get("SHADOW_EXERCISE"):
        run(os.environ["SHADOW_EXERCISE"], "cuda:0",
            large_fixture() if os.environ.get("SHADOW_FULL_EXERCISE") == "1" else None)
    else:
        unittest.main()
