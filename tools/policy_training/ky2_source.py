"""只读解析 ky2 元数据和历史点值。离线清洗不加载数据库驱动。"""

import base64
from contextlib import closing
import json
import os
import re
from urllib.parse import urlencode, urlsplit
from urllib.request import build_opener, HTTPRedirectHandler, Request


class HistoryError(ValueError):
    """只包含可向操作者展示的诊断，不附带源数据或连接信息。"""


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args):
        raise HistoryError("只允许直连 InfluxDB 查询地址，拒绝重定向")


LABELS = {"簇允许充电最大功率": "availChargeKw", "簇允许放电最大功率": "availDischargeKw",
          "簇最高单体温度": "bmsTempMaxC"}
TOTALS = {"TQ": {"tqTotal": "KY02100029", "importKwh": "KY02100891", "exportKwh": "KY02100896"},
          "CN": {"cnTotal": "KY02100029"}}
POINTS = {
    "TQ": {"tqP": 60, "tqQ": 63},
    "CN": {"cnP": 60, "cnU": 18},
    "FH": {"loadP": 60},
    "BMS": {"bmsSoc": "KY02100000129"},
    "PCS": {"pcsP": "KY02100029"},
}


def point_map(mapping):
    """按角色补齐常用编码，站点可按列覆盖编码或指定多个簇。"""
    result = {}
    for role, meter in mapping["meters"].items():
        if role not in POINTS:
            raise HistoryError("未知表计角色")
        fields = {}
        for name, code in POINTS[role].items():
            if isinstance(code, int):
                fields.update({name + phase: f"KY021000{code + i:02d}" for i, phase in enumerate("abc")})
            else:
                fields[name] = code
        fields.update(mapping.get("auditPoints", {}).get(role, {}))
        if role == "BMS":
            fields.update(dict.fromkeys(LABELS.values()))
        if mapping.get("auditTotals"):
            fields.update(TOTALS.get(role, {}))
        for name, code in fields.items():
            codes = mapping.get("points", {}).get(name, code)
            if not codes:
                raise HistoryError(f"缺少 {name} 点码，请核对映射")
            if isinstance(codes, list) and name not in LABELS.values():
                raise HistoryError("只有 BMS 各簇功率和温度允许多个点码")
            for item in codes if isinstance(codes, list) else [codes]:
                key = (str(meter), item)
                if not isinstance(item, str) or not item or key in result:
                    raise HistoryError("点码为空或重复绑定")
                result[key] = name
    return result


def export_mapping(metadata, phase_check=False):
    """将运维导出中的表计、点字典和标签转换为本地映射，只保留训练和校验需要的点。"""
    site = metadata["site"]
    meters, bound = {}, {}
    for item in metadata["meters"]:
        role = item["role_code"]
        if role not in POINTS:
            continue
        if role in meters:
            raise HistoryError("同一角色有多块表，请先明确计量范围")
        meters[role] = str(item["meter_id"])
        bound[meters[role]] = set(item["point_codes"])
    if not {"CN", "PCS", "TQ", "BMS"} <= meters.keys():
        raise HistoryError("导出缺少储能、台区、PCS 或 BMS 表计")
    # 本格式对应单簇。不能把多簇中的第一簇当作整柜。
    codes = bound[meters["BMS"]]
    soc_codes = [c for c in codes if metadata["points"].get(c, {}).get("point_name") == "簇SOC"]
    if soc_codes != ["KY02101000124"]:
        raise HistoryError("未找到唯一的簇 SOC，请核对电池簇配置")
    mapping = {
        "site": site.get("site_alias"), "meters": meters, "auditTotals": True,
        "profile": {"ratedKw": site["rated_power_kw"], "capacityKwh": site["rated_capacity_kwh"]},
        "points": {"bmsSoc": "KY02101000124", "bmsTempMaxC": "KY02100000137",
                   "availChargeKw": "KY02101000253", "availDischargeKw": "KY02101000254",
                   "pcsP": "KY02100954"},
        "tariffs": metadata["electricity_prices"], "units": {},
    }
    if mapping["site"] == "zhangzhuang_01" or phase_check:
        from zhangzhuang_etl import audit_points
        mapping["auditPoints"] = audit_points(mapping["site"] == "zhangzhuang_01")
    for (meter, code), field in point_map(mapping).items():
        point = metadata["points"].get(code)
        if not point or code not in bound[meter]:
            raise HistoryError(f"导出缺少 {field} 对应的绑定点")
        unit = point["data_unit"]
        if not unit:
            # 部分 PCS 的点字典没有单位，展示标签的 type_attr 才有。
            candidates = {label.get("point_data_unit") or label.get("type_attr")
                          for label in metadata["chuneng_point_labels"]
                          if label.get("label_value") == point["point_name"]}
            candidates -= {None, ""}
            if not candidates and mapping["site"] == "zhangzhuang_01":
                from zhangzhuang_etl import PCS_UNITS
                if field in PCS_UNITS:
                    candidates.add(PCS_UNITS[field])
            if len(candidates) != 1:
                raise HistoryError(f"{field} 单位缺失或冲突")
            unit = candidates.pop()
        mapping["units"][meter, code] = unit
    return mapping


def resolve_metadata(cursor, site, mapping, first_month, last_month):
    def select(sql, *params):
        cursor.execute(sql, params)
        return cursor.fetchall()

    sites = select("SELECT ed_gonglv, ed_rongliang FROM biz_site_fadian WHERE site_id=%s AND deleted=0", site)
    if len(sites) != 1:
        raise HistoryError("未找到唯一有效站点")
    devices = select("SELECT device_id, ed_gonglv, ed_rongliang FROM biz_device "
                     "WHERE site_id=%s AND deleted=0", site)
    meters = select("SELECT meter_id, meter_type, device_id, tailor_props FROM biz_meter "
                    "WHERE site_id=%s AND deleted=0", site)
    links = select("SELECT m.meter_id, l.point_code, p.data_unit FROM biz_meter m "
                   "JOIN biz_meter_point_link l ON m.meter_id=l.meter_id AND l.deleted=0 "
                   "JOIN basic_meter_point p ON l.point_code=p.point_code AND p.deleted=0 "
                   "WHERE m.site_id=%s AND m.deleted=0", site)
    labels = select("SELECT label_value, extra_data, point_data_unit, type_attr FROM chuneng_point_label "
                    "WHERE label_prefix='BMS_GROUP_BASE_INFO_DATA' AND deleted=0")
    prices = select("SELECT month, sharp_time, peak_time, flat_time, valley_time, deep_time, "
                    "sharp_price, peak_price, flat_price, valley_price, deep_price, "
                    "discharge_sharp_price, discharge_peak_price, discharge_flat_price, "
                    "discharge_valley_price, discharge_deep_price FROM biz_site_electricity_price "
                    "WHERE site_id=%s AND month BETWEEN %s AND %s AND deleted=0", site, first_month, last_month)

    by_id = {str(m["meter_id"]): m for m in meters}
    roles = {role: str(value) for role, value in mapping.get("meters", {}).items()}
    if not set(roles.values()) <= by_id.keys():
        raise HistoryError("指定的表计不属于本站")
    candidates = {role: [] for role in POINTS}
    for meter, row in by_id.items():
        kind = row["meter_type"]
        role = {"CN2": "PCS", "CN3": "BMS"}.get(kind)
        if kind == "CN6":
            props = json.loads(row["tailor_props"] or "{}")
            role = {"1": "CN", "2": "TQ"}.get(str(props.get("type")))
        if role:
            candidates[role].append(meter)
    for role, ids in candidates.items():
        if role in roles or (role == "PCS" and not ids) or role == "FH":
            continue
        if len(ids) != 1:
            raise HistoryError(f"{role} 表计缺失或不唯一，请在 meters 中明确选择")
        roles[role] = ids[0]

    device_id = by_id[roles["BMS"]]["device_id"]
    device = next((d for d in devices if d["device_id"] == device_id), {})
    profile = dict(mapping.get("profile", {}))
    for column, field in (("ed_gonglv", "ratedKw"), ("ed_rongliang", "capacityKwh")):
        value = device.get(column) or sites[0].get(column)
        if value is not None:
            profile.setdefault(field, float(value))

    bound = {(str(row["meter_id"]), row["point_code"]): row["data_unit"] for row in links}
    points, units = dict(mapping.get("points", {})), dict(mapping.get("units", {}))
    groups = int(json.loads(by_id[roles["BMS"]]["tailor_props"] or "{}").get("bmsGroup") or 1)
    for label in labels:
        field = LABELS.get(label["label_value"])
        if not field:
            continue
        code = label["extra_data"]
        if code and field not in points:
            points[field] = ([code.replace("#", f"{n:02d}") for n in range(1, groups + 1)]
                             if "#" in code else code)
        units.setdefault(field, label["point_data_unit"] or label["type_attr"])
    # 部分站点的 PCS 只有累计电量，未绑定瞬时总有功时沿用储能表分相实测值。
    if ("PCS" in roles and "PCS" not in mapping.get("meters", {}) and "pcsP" not in points
            and (roles["PCS"], POINTS["PCS"]["pcsP"]) not in bound):
        del roles["PCS"]
    resolved = dict(mapping, site=site, meters=roles, points=points, units=units, profile=profile)
    for key, field in point_map(resolved).items():
        if key not in bound:
            raise HistoryError(f"{field} 未绑定，请检查站点与 points 配置")
        overrides = mapping.get("units", {})
        unit = overrides.get(key[1]) or overrides.get(field) or bound[key] or units.get(field)
        if not unit:
            raise HistoryError(f"{field} 缺少单位，请在 units 中明确填写")
        units[key] = unit
    if prices and "tariffs" not in resolved:
        resolved["tariffs"] = prices
    return resolved


def mysql_metadata(site, mapping, first_month, last_month):
    try:
        import pymysql
    except ImportError:
        raise HistoryError("云端模式需要安装 PyMySQL") from None
    with closing(pymysql.connect(
            host=os.environ["KY2_MYSQL_HOST"], port=int(os.getenv("KY2_MYSQL_PORT", "3306")),
            user=os.environ["KY2_MYSQL_USER"], password=os.environ["KY2_MYSQL_PASSWORD"],
            database=os.environ["KY2_MYSQL_DB"], cursorclass=pymysql.cursors.DictCursor,
            autocommit=True, connect_timeout=10, read_timeout=30)) as connection:
        with connection.cursor() as cursor:
            return resolve_metadata(cursor, site, mapping, first_month, last_month)


# 云端原始点按整秒入库。限制每页覆盖范围，末尾多留一个点用于检测异常密度。
PAGE_SECONDS = 900


def influx_query(keys, start, end, aggregate=None):
    if (type(start) is not int or type(end) is not int or not 0 < end - start <= PAGE_SECONDS
            or aggregate not in (None, "10s", "60s") or not keys):
        raise HistoryError("查询窗口或聚合粒度无效")
    filters = []
    for meter, code in keys:
        if not all(re.fullmatch(r"[A-Za-z0-9_.:-]{1,128}", tag) for tag in (meter, code)):
            raise HistoryError("表计或点码含非法字符")
        filters.append(f"""("meter_id"='{meter}' AND "point_code"='{code}')""")
    value = 'mean("value") AS "value"' if aggregate else '"value"'
    group = f'time({aggregate}), ' if aggregate else ""
    fill = " fill(none)" if aggregate else ""
    return (f'SELECT {value} FROM "ky2_meter_point_data" WHERE time >= {start}s AND time < {end}s '
            f'AND ({" OR ".join(filters)}) GROUP BY {group}"meter_id", "point_code"{fill} '
            f'LIMIT {PAGE_SECONDS + 1}')


def influx_rows(points, start, end, aggregate):
    url = os.environ["KY2_INFLUX_URL"].rstrip("/")
    parts = urlsplit(url)
    if (parts.scheme not in ("http", "https") or not parts.hostname or parts.username is not None
            or parts.query or parts.fragment):
        raise HistoryError("请使用不带凭据和查询参数的 InfluxDB 服务地址")
    # 只访问指定的查询接口，禁止转发带站点标识的查询。
    opener = build_opener(NoRedirect())
    auth = f'{os.environ["KY2_INFLUX_USER"]}:{os.environ["KY2_INFLUX_PASSWORD"]}'
    for left in range(start, end, PAGE_SECONDS):
        right = min(end, left + PAGE_SECONDS)
        query = influx_query(points, left, right, aggregate)
        params = urlencode({"db": os.environ["KY2_INFLUX_DB"], "epoch": "s", "q": query})
        request = Request(url + "/query?" + params)
        request.add_unredirected_header("Authorization", "Basic " + base64.b64encode(auth.encode()).decode())
        with opener.open(request, timeout=30) as response:
            payload = json.load(response)
        if "error" in payload or len(payload.get("results", [])) != 1:
            raise HistoryError("InfluxDB 查询失败，请核对只读访问和数据源")
        result = payload["results"][0]
        if "error" in result or result.get("partial"):
            raise HistoryError("InfluxDB 返回错误或不完整数据")
        for series in result.get("series", []):
            tags = series["tags"]
            key = tags["meter_id"], tags["point_code"]
            if (key not in points or series.get("partial") or len(series["values"]) > PAGE_SECONDS
                    or series["columns"] != ["time", "value"]):
                raise HistoryError("InfluxDB 序列不完整或格式异常")
            for timestamp, value in series["values"]:
                if not left <= timestamp < right:
                    raise HistoryError("数据时间超出分页范围")
                yield timestamp, {key: value}
