"""按批次跨进程比较两端实际状态和整数档，不复用被测端的输出。"""
import random
import subprocess
import sys
import tempfile
from pathlib import Path

from policy_training.site_limits import loads
from policy_training.site_teacher import evaluate, State, RULE_ONLY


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
        if i % 191 == 0:
            x[53] = 0
        yield (i % 16 == 0, rand.choice((31, 2, 1, 8, 0, rand.randrange(64))), i % 2, x)


def compare(binary, fixture, count):
    config = loads(Path(fixture).read_bytes())
    state = State()
    allowed = 0
    with tempfile.TemporaryFile(mode="w+t") as data:
        expected = []
        for i, (reset, mask, mode, x) in enumerate(vectors(count), 1):
            if reset:
                state = State()
            config["enabled"] = [bool(mask & (1 << j)) for j in range(6)]
            config["s4"]["mode"] = "trueExport" if mode else "highOnly"
            slow = i-1 if i % 7 == 0 or i == 36 else i
            flags = [i % 223 != 0, i % 337 != 0, i % 233 == 0]
            print(int(reset), mask, mode, i, slow, slow, *map(int, flags), *x, file=data)
            result = evaluate(config, x, state, i, slow, slow, valid=flags[0], authorized=flags[1], gap=flags[2])
            if result.status == RULE_ONLY:
                allowed += 1
                if mask == 2 and sum(result.steps):
                    raise AssertionError((i, result))
            expected.append((result.status, state.charge, state.discharge, state.stopped, *state.low,
                             *state.high, *result.steps, result.reasons))
        data.seek(0)
        output = subprocess.check_output([binary, fixture, "parity"], stdin=data, text=True).splitlines()
        if len(output) != len(expected):
            raise AssertionError("结果数量不符")
        for i, (row, reference) in enumerate(zip(output, expected), 1):
            if tuple(map(int, row.split())) != reference:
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
