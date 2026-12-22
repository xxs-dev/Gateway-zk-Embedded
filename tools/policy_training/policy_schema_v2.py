"""63 维站级合同。输入为已验证的当拍观测和独立规则教师的结果。"""
import math
import struct
import zlib
from site_teacher import clip, RULE_ONLY

DESCRIPTION = (
    "schema_v2|sinDay,cosDay,dayFrac,tier,price,priceSpan,gridA,gridB,gridC,loadA,loadB,loadC,"
    "demand,slope,pcsUA,pcsUB,pcsUC,cnUA,cnUB,cnUC,qGridA,qGridB,qGridC,qPcsA,qPcsB,qPcsC,"
    "socLo,socHi,roomDis,roomCh,lockDis,lockCh,grossCh,grossDis,prevA,prevB,prevC,loA,loB,loC,"
    "hiA,hiB,hiC,en1,en2,en3,en4,en5,en6,wt1,wt2,wt3,wt4,wt5,wt6,req1,shiftA,shiftB,shiftC,"
    "req3,req4,req5,req6|pA,pB,pC,qA,qB,qC,confidence|positiveCharge|signedBox1")
SCHEMA = zlib.crc32(DESCRIPTION.encode("ascii"))
assert SCHEMA == 0xf87fd180
CONTRACT = dict(schemaHash="0xf87fd180", signConvention="positiveCharge",
                contractId="schema_v2", outputMap="signedBox1", featureCount=63, outputCount=7)
DOMAIN = "R20-250kW;duration0.5-4h;gridRatio0.4-1;socMin5-25;socMax85-99;low205-216V;high238-248V"


def in_domain(d):
    c, s, v = d["capacity"], d["soc"], d["voltage"]
    return (20 <= c["ratedKw"] <= 250 and .5 <= c["energyKwh"]/c["ratedKw"] <= 4
            and .4 <= c["gridKva"]/c["transformerKva"] <= 1
            and 5 <= s["socMin"] <= 25 and 85 <= s["socMax"] <= 99
            and 205 <= v["uLowTrigger"] <= 216 and 238 <= v["uHighEnter"] <= 248)


def voltage(v, u):
    knots = [v[k] for k in "uHardMin uLowTrigger uLowExit uHighExit uHighEnter uHardMax".split()]
    y = [-2, -1, -.5, .5, 1, 2]
    if u <= knots[0]:
        return -2
    for i, (a, b) in enumerate(zip(knots, knots[1:])):
        if u <= b:
            return y[i]+(u-a)*(y[i+1]-y[i])/(b-a)
    return 2


def features(d, x, state, rule, utc):
    if rule.status != RULE_ONLY or not in_domain(d) or not 0 <= utc < 1440:
        raise ValueError("缺少可接管规则、时钟或超出适用域")
    c, s, v, tariff = (d[k] for k in ("capacity", "soc", "voltage", "tariff"))
    r, a, h = c["ratedKw"], c["gridUseKva"], c["pcsUseKva"]
    demand = d["s3"]["demandKw"]
    minute = (utc+tariff["utcOffsetMin"]) % 1440
    tier = next(k for start, end, k in tariff["segments"] if start <= minute < end)
    price = tariff["price"]
    span = price[3]-price[0]
    t = minute/1440
    values = [math.sin(math.tau*t), math.cos(math.tau*t), t, tier/3,
              (price[tier]-price[0])/span if span else 0., span/10]

    def z(y):
        return clip(y, -2., 2.)

    load, previous = rule.envelope[5:7]
    values.extend(z(y/a) for y in x[:3]+load)
    values.extend((z((x[49]-demand)/demand), z(x[50]/r)))
    values.extend(voltage(v, u) for u in x[24:27]+x[15:18])
    values.extend(z(y/a) for y in x[3:6])
    values.extend(z(y/h) for y in x[21:24])
    lo, hi = sorted(x[39:41])
    low, high = s["socMin"], s["socMax"]
    values.extend((clip((lo-low)/(high-low)), clip((hi-low)/(high-low)),
                   0 if state.discharge else clip((lo-low)/(s["socDischargeRampEnd"]-low)),
                   0 if state.charge else clip((high-hi)/(high-s["socChargeRampStart"])),
                   state.discharge, state.charge, rule.gross_charge/r, rule.gross_discharge/r))
    values.extend(z(y/(r/3)) for y in previous+rule.lo+rule.hi)
    values.extend(d["enabled"])
    values.extend(w if e else 0 for w, e in zip(d["weight"], d["enabled"]))
    values.append(z(rule.request[0]/r))
    values.extend(z(y/rule.limit) if d["enabled"][1] else 0 for y in rule.shift)
    values.extend(z(y/r) for y in rule.request[2:])
    if not all(map(math.isfinite, values)):
        raise ValueError("非有限特征")
    return list(struct.unpack("<63f", struct.pack("<63f", *values)))


def label(p, lo, hi):
    if not lo <= p <= hi:
        raise ValueError("标签在盒外")
    c = clip(0., lo, hi)
    return (p-c)/(hi-c if p > c else c-lo) if p != c else 0.


def check_scores(scores):
    if (len(scores) != 7 or not all(map(math.isfinite, scores)) or
            max(map(abs, scores[:3])) > 1.00001 or max(map(abs, scores[3:6])) > 1e-5
            or not -1e-5 <= scores[6] <= 1.00001):
        raise ValueError("无量纲输出越界")


def decode(scores, lo, hi):
    check_scores(scores)
    if len(lo) != 3 or len(hi) != 3 or not all(-math.inf < a <= b < math.inf for a, b in zip(lo, hi)):
        raise ValueError("盒无效")
    result = []
    for y, a, b in zip(scores, lo, hi):
        c = clip(0., a, b)
        result.append(c+clip(y)*(b-c)+clip(y, -1., 0.)*(c-a))
    return result
