"""按批次跨进程比较两端实际状态和整数档，不复用被测端的输出。"""
from itertools import chain
import random
import subprocess
import sys
import tempfile
from pathlib import Path

from policy_training.site_limits import loads, model_contract_sha
from policy_training.site_teacher import (evaluate, resetHardwareLockout, State, RULE_ONLY,
                                          UNKNOWN_WRITE, WRITE_UNCERTAIN, WRITE_RECOVERED)


def normal():
    x = [0]*54
    x[15:18] = x[24:27] = [230]*3
    x[39:49] = [80, 80, 500, 500]+[200]*6
    x[51] = x[53] = 1
    return x


def vectors(count):
    for group in [[(10, 11), (10.4, 11), (10.5, 11), (12, 12)],
                  [(97, 98), (97, 97.6), (97, 97.5), (97, 97), (9, 99)]]:
        for i, pair in enumerate(group):
            x = normal()
            x[39:41] = pair
            yield (i == 0, 31, 1, x)
    for q in [13.7, 22.9, 23]:
        x = normal()
        x[0], x[3] = (10 if q == 13.7 else 0), q
        yield (True, 31, 1, x)
    x = normal()
    x[41:45] = [600, 500, 20, 30]
    yield (True, 31, 1, x)
    for u in ([255, 220, 220], [198, 235, 235], [209, 246, 230]):
        x = normal()
        x[24:27] = u
        yield (True, 31, 1, x)
        for _ in range(5):
            yield (False, 31, 1, normal())
    for mode in (0, 1):
        for battery in (0, -7):
            x = normal()
            x[0:3] = [-7.02]*3
            x[9:12] = x[18:21] = x[30:33] = [battery]*3
            x[24] = 236.2
            yield (True, 31, mode, x)
    x = normal()
    x[15] = 236
    yield (True, 2, 0, x)
    yield (False, 2, 0, x)
    for phase in range(3):
        for voltage in (198, 204.9, 250.1, 254.9, 255):
            for j in range(9):
                x = normal()
                x[51] = int(j == 8)
                x[24+phase] = voltage if j == 0 else (205 if voltage < 205 else 250)
                yield (j == 0, 31, 1, x)
    # 第五列是相对当前拍的时间偏移，2 表示调用人工复位接口。
    for delta in (0, -1):
        for j in range(7):
            x = normal()
            x[24] = 255 if j == 0 else 230
            yield (j == 0, 31, 1, x, delta-1 if j == 1 else 0)
    for j in range(17):
        x = normal()
        x[51], x[52] = int(j == 16), int(j < 2)
        yield (2 if j in (1, 10) else j == 0, 31, 1, x)
    for u, previous in (([239.6, 241.4, 246.7], [4.1, 3.4, 2.4]),
                        ([212, 208.8, 211.6], [-.3, .7, -.4]),
                        ([206.4, 221.7, 219.1], [0, .4, -.4]),
                        ([240, 240, 239], [3.5, -.4, 2.6]),
                        ([244, 236, 238], [6.2, .8, 3.9]),
                        ([197, 230, 230], [0]*3), ([260, 230, 230], [0]*3)):
        x = normal()
        x[:3] = [-10 if max(u) > 238 else 1]*3
        x[24:27] = u
        x[9:12] = x[18:21] = x[30:33] = previous
        for mask in (1, 2, 3, 8, 31):
            yield (True, mask, 1, x)
    # 停机后直接使能，或经历三拍启动缺测。分别核对正常接管和各类拒绝。
    for previous in ([-.1, .1, 0], [3.5, -.4, 2.6]):
        for fault in (None, (18, 1), (36, 200), (52, 1), (53, 0)):
            x = normal()
            x[51] = 0
            yield (True, 31, 1, x)
            if previous[0] < 0:
                for _ in range(3):
                    yield (False, 31, 1, x, 0, False)
            x = normal()
            x[9:12] = x[18:21] = x[30:33] = previous
            x[26] = 246
            if fault is not None:
                x[fault[0]] = fault[1]
            yield (False, 31, 1, x)
            yield (False, 31, 1, normal())
    # 第七列给出独立预期，防止两端同时卡在冻结态仍对拍通过。3 模拟重启只恢复冻结位。
    for restored in (False, True):
        if not restored:
            x = normal()
            x[53] = 0
            yield (True, 31, 1, x, 0, True, UNKNOWN_WRITE)
        yield (3 if restored else False, 31, 1, normal(), 0, True, UNKNOWN_WRITE)
        yield (False, 31, 1, normal(), 0, True, RULE_ONLY)
    for index, value in ((39, 5), (41, 0), (27, 40), (36, 101), (52, 1), (52, 2), (52, 3)):
        x = normal()
        x[index] = value
        yield (3, 31, 1, x, 0, True, UNKNOWN_WRITE)
    for code in (-1, .25, 3, 4):
        x = normal()
        x[52] = code
        yield (True, 31, 1, x)
        yield (False, 31, 1, normal())
    for point, trace in [(52, [2, 0, 0]), (51, [0, 2, 2, 1]),
                         (18, [.2, .2, .2, .2, 0]), (9, [.5, .5, .5, 0]), (21, [.2, 0, .2])]:
        for j, value in enumerate(trace):
            x = normal()
            x[point] = value
            yield (j == 0, 31, 1, x)
    for sign in (-1, 1):
        x = normal()
        x[9:12] = x[18:21] = x[30:33] = [9*sign, 3*sign, 3*sign]
        yield (True, 2, 1, x)
    rand = random.Random(2517)
    for i in range(count):
        x = normal()
        x[39] = rand.choice([10, 10.4, 10.5, 12, 80, 97, 97.5, 97.6, 98, rand.uniform(0, 100)])
        x[40] = min(100, max(0, x[39]+rand.uniform(-2, 2)))
        x[41:49] = [rand.uniform(300, 850) for _ in range(2)]+[rand.uniform(0, 220) for _ in range(6)]
        x[49], x[50] = rand.uniform(5, 80), rand.uniform(-5, 5)
        x[38] = rand.uniform(0, 2)
        for j in range(3):
            p = rand.randint(-14, 14)/10 if i % 2 else 0
            x[j], x[3+j] = rand.uniform(-18, 18), rand.uniform(-12, 12)
            x[6+j] = (x[j]**2+x[3+j]**2)**.5
            x[9+j] = p+(x[38] if j == 0 else 0)
            x[12+j] = rand.uniform(-3, 3)
            x[15+j] = rand.uniform(210, 250)
            x[18+j] = x[30+j] = p
            x[21+j] = x[33+j] = rand.uniform(-4, 4)
            x[24+j] = rand.uniform(197, 256) if i % 4 == 0 else rand.uniform(209, 246)
            x[27+j] = (p*p+x[21+j]**2)**.5
        x[36], x[37] = sum(x[6:9]), sum(x[27:30])
        if i % 37 == 0:
            x[51] = 0
        if i % 101 == 0:
            x[52] = 1
        if i % 191 == 0:
            x[53] = 0
        yield (i % 16 == 0, rand.choice((31, 2, 1, 8, 0, rand.randrange(64))), i % 2, x)


def headroom_vectors():
    """这些拍不参加随机缺测注入，避免覆盖故障本身。"""
    def row(phase=0., load=6., voltage=230., reset=True, **options):
        x = normal()
        x[24:27] = [voltage]*3
        for i in (9, 18, 30):
            x[i:i+3] = [phase]*3
        for i, value in options.pop("points", {}).items():
            x[i] = value
        x[:3] = [p+load/3 for p in x[9:12]] if not isinstance(load, tuple) else list(load)
        return reset, 63, 1, x, options

    for load in (.1, 4.5):
        yield row(-4, load)
        yield row(-2, load, reset=False)
    for held in (False, True):
        yield row(-4, 14)
        yield row(-4, .1, reset=False, points={9: -4.05}, held=held)
        mismatch = {} if held else {18: -3}
        yield row(-4, 14)
        yield row(-4, .1, 208, False, held=held, points=mismatch)
        yield row(held=held, points={} if held else {18: 1})
        yield row(reset=False, repeat=True)
    yield row(-8, 6.5, 198)
    for phase in (-8, -6, -4):
        yield row(phase, 6.5, reset=False)
    yield row(load=(24, 0, 0), voltage=237)
    for phase in (0, -2, -4, -6):
        yield row(phase, 20, reset=not phase, points={49: 90})
    yield row(maintenance=-12)
    yield row(-3, -5)
    yield row(-1, -5, reset=False)
    for index, value in ((51, 0), (51, 2), (53, 0), (18, 1), (36, 200), (52, 1)):
        yield row(points={index: value})
    yield row()
    yield row(reset=False, points={52: 1})
    yield row(reset=2, points={51: 0, 39: 70, 40: 70})
    for _ in range(5):
        yield row(reset=False, points={51: 0, 39: 70, 40: 70})
    yield row(reset=False, points={39: 70, 40: 70})
    yield row(power_held=True)
    yield row(utc=539)
    yield row(reset=False, utc=540)
    yield row(reset=False, utc=960, points={39: 70, 40: 70})
    yield row(reset=False, utc=30, points={39: 70, 40: 70})


def operator_state(state, mask):
    return (state.operatorPausing, state.operatorPaused, state.operatorRecovering) if mask & 256 else ()


def operator_vectors():
    # 在原有样本之后追加，确保随机序列、时间戳和旧输出均不变。
    def row(phase=(0, 0, 0), reset=False, pause=False, resume=False, **options):
        x = normal()
        for i in (0, 9, 18, 30):
            x[i:i+3] = phase
        for index, value in options.pop("points", {}).items():
            x[index] = value
        return reset, 31 | 256 | (64 if pause else 0) | (128 if resume else 0), 1, x, options

    for phase in ((5, 5, 5), (-4, -4, -4), (5, -3, -2), (4.1, -3.9, .2)):
        yield row(phase, reset=True, pause=True)
        while any(phase):
            phase = tuple(round(p-min(2, max(-2, p)), 1) for p in phase)
            yield row(phase)
        for _ in range(35):
            yield row()
        yield row(resume=True, authorized=False)
        yield row(resume=True, points={53: 0})
        for _ in range(3):
            yield row(resume=True)
        yield row(held=True)
        yield row(points={24: 254})
        for _ in range(6):
            yield row()
    yield row(reset=True, pause=True)
    yield row(points={52: 1}, resume=True)
    yield row(resume=True)
    yield row(reset=2, points={51: 0})
    yield row(points={51: 0})
    for i in range(7):
        yield row(points={51: 0}, resume=i == 0)
    yield row()
    yield row(pause=True, resume=True)
    yield row(resume=True)
    yield row(points={52: 1, 53: 0}, authorized=False)
    yield row(resume=True)
    yield row(reset=True, pause=True)
    yield row(resume=True)
    yield row(authorized=False)
    for i in range(8):
        yield row(resume=i == 2, points={39: 97.7, 40: 97.7})

    # 人工接管时分别模拟慢表滞后、面板直控和无功变化，第四拍尝试恢复。
    for changes in ({9: 0}, {30: 0}, {21: 4}):
        yield row(reset=True, pause=True)
        phase = (0, 0, 0) if 21 in changes else (3, 0, 0)
        yield row(phase)
        for i in range(4):
            yield row(phase, points=changes, resume=i == 3)
        yield row()
    # 守候中连续超差、物理保护、启动和外部加载都必须重新申请恢复。
    for changes in ({21: 4}, {36: 401}, {37: 401}, {6: 401}, {27: 401}, {15: 0}, {24: 401},
                    {51: 2}, {30: 1}, {18: .2, 9: .2}, {53: 0}, {52: 2}):
        yield row(reset=True, pause=True)
        yield row(resume=True)
        for _ in range(4):
            yield row(points=changes, held=30 in changes)
        for i in range(13):
            yield row(resume=i == 7)
    for held in (True, False):
        yield row(reset=True, points={51: 0})
        yield row((5, 0, 0), pause=True)
        yield row((3, 0, 0), held=held, points={} if held else {21: 4})
        yield row((1, 0, 0))
        yield row()


def compare(binary, fixture, count):
    config = loads(Path(fixture).read_bytes())
    digest = subprocess.check_output([binary, fixture, "contract"], text=True).strip()
    if digest != model_contract_sha(config):
        raise AssertionError("模型契约不一致")
    state = State()
    allowed = 0
    night = config.get("headroomRelease", {}).get("enabled", False)
    fixed = sum(1 for _ in vectors(0))
    cases = chain(vectors(count), headroom_vectors() if night else (), operator_vectors())
    with tempfile.TemporaryFile(mode="w+t") as data:
        expected = []
        for i, (reset, mask, mode, x, *offset) in enumerate(cases, 1):
            if reset in (1, 3):
                state = State(frozen=reset == 3)
            config["enabled"] = [bool(mask & (1 << j)) for j in range(6)]
            config["s4"]["mode"] = "trueExport" if mode else "highOnly"
            if offset and isinstance(offset[0], dict):
                case = offset.pop()
                sample, slow = i, i-int(case.get("repeat", False))
                flags = [True, case.get("authorized", True), False]
                utc = case.get("utc", 540)
                held, power_held = case.get("held", False), case.get("power_held", False)
                config["s6"]["maintenanceKw"] = case.get("maintenance", 0.)
            else:
                slow = i-1 if i % 7 == 0 or i == 36 else i
                flags = [i % 223 != 0, i % 337 != 0, i % 233 == 0]
                if len(offset) > 1:
                    flags[0] = offset[1]
                sample = i + (offset[0] if offset else 0)
                utc, held, power_held = ((i//6) % 1440, i % 19 == 0, i % 13 == 0) if night and i > fixed else (0, False, False)
            maintenance = config["s6"]["maintenanceKw"]
            print(int(reset), mask, mode, sample, slow, slow, *map(int, flags), utc, int(held), int(power_held),
                  maintenance, *x, file=data)
            inputs = dict(slow=slow, sequence=slow, valid=flags[0], authorized=flags[1], gap=flags[2])
            inputs.update(utc=utc, held=held, power_held=power_held, maintenance=bool(maintenance))
            inputs.update(operator_pause=bool(mask & 64), operator_resume=bool(mask & 128))

            if reset == 2:
                cleared = resetHardwareLockout(config, x, state, sample, **inputs)
                expected.append((cleared, state.hardwareLockout, state.healthy, state.last, *operator_state(state, mask)))
                continue
            result = evaluate(config, x, state, sample, **inputs)
            if len(offset) > 2:
                reason = WRITE_UNCERTAIN if offset[2] == UNKNOWN_WRITE else WRITE_RECOVERED
                if result.status != offset[2] or not result.reasons & reason:
                    raise AssertionError((i, result.status, result.reasons))
            envelope = ()
            if result.status == RULE_ONLY:
                prior, step, lower, upper, target, load, previous, grid_q, pcs_q = result.envelope
                envelope = (*result.lo, *result.hi, *result.shift, *load, *previous, *grid_q, *pcs_q,
                            result.limit, step, lower, upper, target, *prior)
                allowed += 1
                if mask == 2 and not held and sum(result.steps) and not (lower > 0 or upper < 0):
                    raise AssertionError((i, result))
            expected.append((result.status, state.charge, state.discharge, state.stopped, *state.low,
                             *state.high, *result.steps, result.reasons, result.startEligible, state.hardwareLockout,
                             state.waitingForStart, state.healthy, state.required, state.last, state.slow, state.sequence,
                             state.frozen, state.gap, state.revision, state.lastVoltageMs, state.readbackFailures, state.writeConfirmations,
                             bool(state.confirmed), result.physicalOnly, *(state.confirmed or (0,)*3), *getattr(state, "limits", (0,)*4),
                             result.charge, result.discharge, result.gross_charge, result.gross_discharge,
                             state.headroomLatch, state.headroomSinceMs, state.headroomRevision, *result.request, *envelope,
                             state.lastPowerMs, state.lastPowerSequence, *operator_state(state, mask)))
        data.seek(0)
        output = subprocess.check_output([binary, fixture, "parity"], stdin=data, text=True).splitlines()
        if len(output) != len(expected):
            raise AssertionError("结果数量不符")
        for i, (row, reference) in enumerate(zip(output, expected), 1):
            fields = row.split()
            if (*map(int, fields[:30]), *map(float, fields[30:])) != reference:
                raise AssertionError((i, row, reference))
    if not allowed:
        raise AssertionError("没有可复验的动作")
    print(f"random={count} fixed={len(expected)-count} allowed={allowed} mismatches=0")


if __name__ == "__main__":
    program, example, action = sys.argv[1:]
    if action == "reload":
        with tempfile.TemporaryDirectory() as root:
            subprocess.run([program, example, root], check=True)
    else:
        compare(program, example, int(action))
