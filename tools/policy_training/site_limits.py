"""离线仿真可省略铭牌，发布时必须另外提供已核定的上限。"""
import hashlib
import json
import re
from pathlib import Path

SCHEMA = json.loads(Path(__file__).with_name("policy_site_limits.schema.json").read_text(encoding="utf8"))


def require(ok, path):
    if not ok:
        raise ValueError(path)


def check(value, rule, path="$"):
    if "enum" in rule:
        require(value in rule["enum"], path)
    elif rule["type"] == "object":
        require(type(value) is dict and set(rule["required"]) <= value.keys() <= rule["properties"].keys(), path)
        for key, sub in rule["properties"].items():
            if key in value:
                check(value[key], sub, path+"."+key)
    elif rule["type"] == "array":
        require(type(value) is list and rule["minItems"] <= len(value) <= rule["maxItems"], path)
        for i, item in enumerate(value):
            check(item, rule["prefixItems"][i] if "prefixItems" in rule else rule["items"], f"{path}[{i}]")
    elif rule["type"] == "boolean":
        require(type(value) is bool and value == rule.get("const", value), path)
    elif rule["type"] == "string":
        require(type(value) is str and re.fullmatch(rule["pattern"], value), path)
    else:
        require(type(value) in ((int,) if rule["type"] == "integer" else (int, float))
                and rule.get("minimum", 0) <= value <= rule["maximum"]
                and ("exclusiveMinimum" not in rule or value > rule["exclusiveMinimum"]), path)


HEADROOM_DEFAULTS = {key: rule["default"] for key, rule in
                     SCHEMA["properties"]["headroomRelease"]["properties"].items()}


def model_contract_sha(d):
    """按 C++ 相同顺序计算模型合同，运维参数和版本号不影响结果。"""
    def encode(value):
        if isinstance(value, dict):
            return "{" + "".join(k+"="+encode(value[k]) for k in sorted(value)) + "}"
        if isinstance(value, list):
            return "[" + "".join(map(encode, value)) + "]"
        if isinstance(value, bool):
            return "T" if value else "F"
        if isinstance(value, str):
            return '"'+value+'"'
        return format(value, ".17g")+","

    keys = "capacity soc voltage s1 s2 s3 s4 s5 s6 enabled weight tariff adaptive".split()
    contract = "".join(encode(d[key]) for key in keys)
    if d.get("headroomRelease", {}).get("enabled"):
        contract += encode({**HEADROOM_DEFAULTS, **d["headroomRelease"]})
    return hashlib.sha256(contract.encode()).hexdigest()


def validate(d, approved=None):
    return _validate(d, approved, False)


def _validate(d, approved, is_approval):
    check(d, SCHEMA)
    # 补默认值不能改动原始样本，否则训练归档的来源摘要会在校验后变化。
    d = d.copy()
    d.setdefault("maxAgeMs", 3500)
    c, s, v, a, b, h, r, t, f = (d[k] for k in "capacity soc voltage s1 s2 s4 s5 tariff adaptive".split())
    for key, rule in SCHEMA["properties"].items():
        if "default" in rule:
            d.setdefault(key, rule["default"])
    d.setdefault("branchReadbackToleranceKw", d["readbackToleranceKw"])
    d.setdefault("heldQToleranceKvar", c["qMarginKvar"])
    if "headroomRelease" in d:
        n = d["headroomRelease"] = {**HEADROOM_DEFAULTS, **d["headroomRelease"]}
        require(n["startMinuteOfDay"] != n["endMinuteOfDay"]
                and n["exitSocPct"] < n["enterSocPct"] and n["uMaxHoldV"] < n["uMaxRetreatV"],
                "headroomRelease")
        if n["enabled"]:
            require(s["socMin"] < n["exitSocPct"] and n["enterSocPct"] <= s["socMax"]
                    and n["maxDischargeKw"] <= c["dischargeKw"] and n["rampPhaseKw"] <= c["rampPhaseKw"]
                    and v["uLowExit"] < n["uMaxHoldV"] and n["uMaxRetreatV"] < v["uHardMax"]
                    and max(n["exportGuardKw"], n["reverseRetreatKw"]) <= c["gridKva"], "headroomRelease")
    rated = c["ratedKw"]
    require(c["gridKva"] <= c["transformerKva"] and rated <= c["pcsKva"], "capacity")
    for side in ("grid", "pcs"):
        use = c[side+"UseKva"]
        require(c["qMarginKvar"] < use <= c[side+"PhaseKva"] <= c[side+"Kva"] and 3*use <= c[side+"Kva"], side+"UseKva")
    require(max(c["importKw"], c["exportKw"]) <= c["gridKva"] and c["rampPhaseKw"] <= c["pcsPhaseKva"]
            and max(c["chargeKw"], c["dischargeKw"], v["auxKw"], r["reserveKw"]) <= rated, "capacity")
    lo, low, end, start, high, hi = (s[k] for k in "socMin socLowRelease socDischargeRampEnd socChargeRampStart socHighRelease socMax".split())
    require(lo+.1 <= low <= end < start <= high <= hi-.1 and lo+.5 <= end and start <= hi-.5
            and s["maxSpread"] < hi-lo and lo < r["reserveSoc"] < hi, "soc")
    nodes = [v[k] for k in "uHardMin uDerateLow uDeepLow uLowTrigger uLowExit uHighExit uHighEnter uBoost uDerateHigh uHardMax".split()]
    require(all(x < y for x, y in zip(nodes, nodes[1:])) and nodes[3]+.5 <= nodes[4] and nodes[5]+.5 <= nodes[6]
            and all(nodes[3] < v["uCharge"+k] < nodes[5] for k in ("Min", "Aux", "Spread")), "voltage")
    for layer in (a, b, h):
        require(sorted(layer["gain"]) == layer["gain"], "gain")
    require(a["startKw"] <= a["stepKw"] <= a["boostStepKw"] <= a["limitKw"] <= rated
            and h["stepKw"] <= h["limitKw"] <= rated and h["marginKw"] <= c["gridKva"], "s1/s4")
    require(all(b["gain"][0] <= g <= b["gain"][2] for g in (b["gainAlert"], b["gainDeep"]))
            and all(sorted(b[k]) == b[k] for k in ("stepKw", "limitKw"))
            and all(x <= y <= c["pcsUseKva"] for x,y in zip(b["stepKw"], b["limitKw"])), "s2")
    require(d["s3"]["demandKw"] <= c["transformerKva"] and all(-c["dischargeKw"] <= x <= c["chargeKw"]
            for x in r["planKw"]+[d["s6"]["maintenanceKw"]]), "s3/s5/s6")
    require(all(not e or w > 0 for e,w in zip(d["enabled"], d["weight"])), "weight")
    require(sorted(t["price"]) == t["price"], "price")
    minute = 0
    for left, right, _ in t["segments"]:
        require(minute == left < right, "segments")
        minute = right
    require(minute == 1440, "segments")
    require(f["minSlope"] < f["nominalSlope"] < f["maxSlope"] and f["crossMax"] <= f["maxSlope"], "adaptive")
    if approved is not None:
        _validate(approved, None, True)
        require(not f["enabled"] or approved["adaptive"]["enabled"], "adaptive.enabled")
        for k in ("machineCode", "siteId", "bindingVersion", "periodMs"):
            require(d[k] == approved[k], k)
        for k in c.keys() - {"qMode", "qMarginKvar"}:
            require(c[k] <= approved["capacity"][k], "capacity."+k)
        for group, key, sign in (("capacity", "qMarginKvar", 1), ("soc", "socMin", 1), ("soc", "socMax", -1),
                                 ("voltage", "uHardMin", 1), ("voltage", "uHardMax", -1), ("adaptive", "settleMs", 1)):
            require(sign*d[group][key] >= sign*approved[group][key], group+"."+key)
    elif not is_approval:
        require(not f["enabled"], "adaptive.enabled")
    return d


def loads(raw, approved=None):
    def unique(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs), "重复键")
        return result

    if isinstance(raw, str):
        raw = raw.encode()
    require(len(raw) <= 32768, "文件过长")
    try:
        # 闭合结构最大深度为五，不能通过额外嵌套扩展。
        return validate(json.loads(raw.decode("utf8"), object_pairs_hook=unique), approved)
    except (RecursionError, OverflowError) as error:
        raise ValueError("超出解析范围") from error
