"""Explain sampled PXP train events offline. No game connection or third-party dependencies."""
from collections import Counter
from html import escape
import json
from pathlib import Path
import tempfile


SOURCES = {
    "track": "当前线路上限", "track_ahead": "前方线路上限", "curve": "当前弯道", "curve_ahead": "前方弯道",
    "station": "车站", "layered_station": "分层车站", "depot": "车库", "depot_approach": "接近车库",
    "bridge": "桥梁", "order": "订单", "breakdown": "故障", "restriction": "限速限制",
    "restriction_ahead": "前方限速限制", "signal_adaptation": "信号速度适配", "signal_sight": "信号视距",
    "pbs_end": "PBS 预留终点", "buried_horizon": "地下前瞻边界", "no_lookahead": "缺少前瞻",
    "reverse": "换向", "coupling": "连挂", "no_cab": "无驾驶室", "cab_flip": "切换驾驶室",
    "through_loading": "途中装卸", "lookahead": "前瞻",
}
LABELS = {
    "unknown": "证据不足", "curve": "弯道限速吻合", "station": "停车后装卸", "other_stop": "停车状态变化",
    "pbs": "预留终点限制吻合", "horizon": "地下前瞻限制吻合", "room": "实测制动余量不足",
    "claim": "地下认领中断待查", "gap": "预留变化待查", "limit": "限速来源吻合",
    "extension": "预留延伸后提速，原因待查", "stop": "停车原因待查", "mixed": "多种线索并存",
}


def stamp(sample):
    return {"frame": sample["frame"], "tick": sample["tick"]}


def current(sample, key):
    item = sample["train"].get(key)
    return item if item and item.get("tick") == sample["tick"] else None


def analyze_event(event):
    """Use a single identity and timeline. Recompute findings independently of the capture label."""
    rows = event["samples"]
    if not isinstance(rows, list) or not 1 <= len(rows) <= 257:
        raise ValueError("Invalid sample window")
    fields = ("id", "vehicle_id", "company", "unit", "state", "trigger_tick", "trigger_frame")
    out = {key: event[key] for key in fields}
    trains = [s["train"] for s in rows]
    for i, (s, t) in enumerate(zip(rows, trains)):
        if any(t[k] != event[k] for k in ("vehicle_id", "company", "unit")):
            raise ValueError("Mixed vehicle identities")
        if i and (s["tick"] <= rows[i-1]["tick"] or
                  (s["frame"] is not None and rows[i-1]["frame"] is not None and s["frame"] < rows[i-1]["frame"])):
            raise ValueError("Non-monotonic event timeline")
    trigger = next((i for i, s in enumerate(rows) if s["tick"] == event["trigger_tick"]), None)
    if trigger is None or rows[trigger]["frame"] != event["trigger_frame"]:
        raise ValueError("Missing trigger sample")
    speeds = [t["speed"] for t in trains]
    start = max(range(trigger + 1), key=lambda j: (speeds[j], j))
    peak = speeds[start]
    # Stop matching causes once the train has recovered or changed orders.
    end = len(rows)
    for j in range(trigger + 1, end):
        if trains[j]["destination"] != trains[trigger]["destination"] or (speeds[trigger] < peak and speeds[j] >= peak):
            end = j
            break
    low = min(range(trigger, end), key=speeds.__getitem__)
    first = next((i for i in range(start + 1, low + 1) if speeds[i] < speeds[i-1]), None)
    evidence, notes = [], []

    def note(i, kind, text, **extra):
        t = trains[i]
        pos = [t[k] for k in ("x", "y", "z")] if all(k in t for k in ("x", "y", "z")) else None
        evidence.append(dict(**stamp(rows[i]), kind=kind, text=text, position=pos, **extra))

    if first is not None:
        note(first, "deceleration", f"首次采到降速，{speeds[first-1]} → {speeds[first]}")
    note(trigger, "trigger", f"触发记录，速度 {speeds[trigger]}")
    note(low, "minimum", f"本次降速最低值 {speeds[low]}")
    if end < len(rows) and speeds[end] >= peak and peak > speeds[low]:
        note(end, "recovered", f"恢复至 {speeds[end]}")
    checks = []
    matched = []
    short = []
    extension = False
    gap = lost = loading = stopped = False
    last_source = None
    for i, (s, t) in enumerate(zip(rows, trains)):
        prev = trains[i-1] if i else None
        active = start <= i < end
        caps = current(s, "braking")
        if caps and active and i <= low:
            hits = [(caps[k], caps[k + "_source"], label) for k, label in
                    (("strict", "硬上限"), ("advisory", "建议上限"))
                    if caps[k] < peak and abs(caps[k] - speeds[i]) <= 2]
            if hits:
                cap, source, label = min(hits, key=lambda h: abs(h[0] - speeds[i]))
                matched.append(source)
                if last_source != source:
                    note(i, "limit", f"{SOURCES.get(source, source)}，{label} {cap}，速度 {speeds[i]}",
                         source=source, limit=cap, speed=speeds[i])
                last_source = source
        room = current(s, "braking_check")
        if room:
            spare = room["remaining"] - room["required"] - room["margin"]
            checks.append((spare, i, room))
            if active and i <= low and spare <= 0:
                short.append(i)
        if t["loading"] and (not prev or not prev["loading"]):
            note(i, "loading", f"进入装卸，目的地 {t['destination']}")
            loading |= i >= trigger and i <= end and speeds[i] == 0 and (not prev or prev["destination"] == t["destination"])
        for key, title in (("depot", "进入车库"), ("stopped", "停止标志置位"), ("crashed", "事故标志置位")):
            if t.get(key) and (not prev or not prev.get(key)):
                note(i, key, title)
                stopped |= trigger <= i <= end
        route = t.get("reservation")
        prior = prev.get("reservation") if prev else None
        if route and (not prior or route["end"] != prior["end"] or route["joined_exit"] != prior["joined_exit"]):
            joined = route["joined_exit"] if route["joined_exit"] is not None else "无"
            note(i, "route", f"地下区间 [{route['first']}, {route['end']})，路径长度 {route['route_size']}，衔接出口 {joined}")
        if not prev:
            continue
        if t["destination"] != prev["destination"]:
            note(i, "destination", f"目的地 {prev['destination']} → {t['destination']}")
        for key, name, on, off in (("underground", "车头", "进洞", "出洞"),
                                   ("tail_underground", "车尾", "进洞", "出洞"),
                                   ("claim", "地下预留", "取得", "释放")):
            if key in t and key in prev and t[key] != prev[key]:
                note(i, key, f"{name}{on if t[key] else off}，速度 {speeds[i]}")
        if prev["claim"] and not t["claim"] and t["underground"]:
            note(i, "claim_gap", "车头仍在地下，已无地下认领")
            lost |= active
        p, q = prev.get("pbs"), t.get("pbs")
        if p and not p.get("depot_end") and prev["speed"] > 0 and p["remaining"] >= 32 and (
                q is None or (not q.get("depot_end") and q["remaining"] <= 0)):
            gap |= active
            suffix = "未采到前瞻" if q is None else str(q["remaining"])
            note(i, "pbs_gap", f"PBS 剩余距离 {p['remaining']} → {suffix}")
        if q and not p:
            note(i, "pbs_return", f"重新采到 PBS 前瞻，剩余 {q['remaining']}")
        if q and p and (q.get("end_tile") != p.get("end_tile") or q["remaining"] - p["remaining"] >= 16):
            note(i, "pbs_change", f"PBS 终点 {p.get('end_tile')} → {q.get('end_tile')}，剩余 {p['remaining']} → {q['remaining']}")
            # A short previous lookahead alone does not establish a braking cause.
            if (i in (low, low + 1) and 0 <= p["remaining"] <= 32 and q["remaining"] - p["remaining"] >= 16
                    and peak > speeds[low] and not p.get("depot_end") and not q.get("depot_end")
                    and i + 1 < len(rows) and speeds[i+1] > speeds[low]
                    and trains[i+1]["destination"] == trains[trigger]["destination"]):
                extension = True
                note(i + 1, "after_extension", f"延伸后采到速度 {speeds[i+1]}，时间先后不能证明因果")
    distances = [(t["pbs"]["remaining"], i) for i, t in enumerate(trains) if t.get("pbs")]
    if distances:
        remaining, pos = min(distances)
        note(pos, "pbs_min", f"窗口内 PBS 剩余距离最小值 {remaining}")
    else:
        notes.append("未采到 PBS 前瞻，无法判断原生预留是否中断。")
    if checks:
        spare, pos, check = min(checks, key=lambda x: x[0])
        if short and pos not in short:
            note(short[0], "room_short", "减速期间实测制动余量不足")
        result = "满足" if spare > 0 else "不足"
        note(pos, "room", f"窗口最小制动余量 {spare}（{result}），剩余 {check['remaining']} − 所需 {check['required']} − 安全边距 {check['margin']}",
             spare=spare, **{k: check[k] for k in ("remaining", "required", "margin")})
    else:
        notes.append("未采到同一时刻的制动距离检查，不能推算所需距离。")
    if not any(current(s, "braking") for s in rows):
        notes.append("没有同一时刻的限速计算，无法确认限速来源。")
    if event["state"] != "complete":
        notes.append(f"窗口未完整结束（{event['state']}），后续变化可能缺失。")
    if any(t["claim"] and not t.get("reservation") for t in trains):
        notes.append("有地下认领但未采到区间明细。")
    if any(t["destination"] != trains[trigger]["destination"] for t in trains):
        notes.append("窗口内目的地有变化，需核对订单。")
    if lost or gap:
        notes.append("采样间隔内可能发生自然释放或重新预留，需要逐帧核对。")

    specific = [x for x in matched if x not in ("track", "lookahead")]
    source = Counter(specific or matched).most_common(1)[0][0] if matched else None
    if (loading or stopped) and (lost or gap or short):
        code = "mixed"
    elif loading:
        code = "station"
    elif stopped:
        code = "other_stop"
    elif lost:
        code = "claim"
    elif source == "pbs_end":
        code = "pbs"
    elif source == "buried_horizon":
        code = "horizon"
    elif gap:
        code = "gap"
    elif short:
        code = "room"
    elif source in ("curve", "curve_ahead"):
        code = "curve"
    elif source:
        code = "limit"
    elif extension:
        code = "extension"
    else:
        code = "stop" if speeds[low] == 0 else "unknown"
    out.update(code=code, finding=LABELS[code], source=source, peak_speed=peak, min_speed=speeds[low],
               drop_percent=round(100 * (peak - speeds[low]) / peak, 1) if peak else None,
               min_pbs=min(distances)[0] if distances else None,
               min_spare=min(x[0] for x in checks) if checks else None, sample_count=len(rows),
               first_drop=stamp(rows[first]) if first is not None else None, minimum=stamp(rows[low]),
               evidence=sorted(evidence, key=lambda e: e["tick"]), notes=notes)
    return out


def when(sample):
    return f"帧 {sample['frame']}" if sample["frame"] is not None else f"时刻 {sample['tick']}"


def value(x):
    return "未采到" if x is None else escape(str(x))


def chart(rows, result):
    """Static SVG using game ticks for horizontal spacing. Break missing limit series."""
    t0, t1 = rows[0]["tick"], rows[-1]["tick"]
    top = max(10, max(r["train"]["speed"] for r in rows) * 1.12)

    def x(tick):
        return 44 + 824 * (tick - t0) / max(1, t1 - t0)

    def y(speed):
        return 173 - 146 * speed / top

    svg = ['<svg viewBox="0 0 910 209" role="img" aria-label="按模拟时刻标出的车速和硬上限">']
    for v in [0, round(top / 2), round(top)]:
        yy = y(v)
        svg.append(f'<path d="M44 {yy:.1f}H868" stroke="#dbe5eb"/><text x="6" y="{yy+5:.1f}">{v}</text>')
    tx = x(result["trigger_tick"])
    svg.append(f'<path d="M{tx:.1f} 23V174" stroke="#b75125" stroke-dasharray="4 4"/>'
               f'<text x="{tx:.1f}" y="16" text-anchor="middle">触发</text>')
    for key, color in (("strict", "#ed9935"), ("speed", "#076a80")):
        path = []
        op = "M"
        for r in rows:
            v = r["train"]["speed"] if key == "speed" else (current(r, "braking") or {}).get(key)
            if v is None or v > top:
                op = "M"
                continue
            path.append(f'{op}{x(r["tick"]):.1f} {y(v):.1f}')
            op = "L"
        width = 2 if key == "speed" else 5
        svg.append(f'<path d="{" ".join(path)}" fill="none" stroke="{color}" stroke-width="{width}"/>')
    for r in rows:
        speed = r["train"]["speed"]
        svg.append(f'<circle cx="{x(r["tick"]):.1f}" cy="{y(speed):.1f}" r="3" fill="#076a80">'
                   f'<title>{escape(when(r))} · 速度 {speed}</title></circle>')
    svg.append(f'<text x="44" y="198">{escape(when(rows[0]))}</text>'
               f'<text x="868" y="198" text-anchor="end">{escape(when(rows[-1]))}</text></svg>')
    return "".join(svg)


def card(r, rows):
    events = "".join(f"<tr><td>{escape(when(e))}</td><td>{value(e['tick'])}</td><td>{value(e['position'])}</td><td>{escape(e['text'])}</td></tr>"
                     for e in r["evidence"])
    notes = "".join(f"<li>{escape(s)}</li>" for s in r["notes"])
    title = f"公司 {r['company']} · {r['unit']} 号 / ID {r['vehicle_id']}"
    drop = "—" if r["drop_percent"] is None else str(r["drop_percent"]) + "%"
    source = SOURCES.get(r["source"], r["source"] or "未匹配")
    return f"""<article><header><b>#{value(r['id'])}　{escape(title)}</b><em>{escape(r['finding'])}</em></header>
    <h2>{value(r['peak_speed'])} → {value(r['min_speed'])}　<small>降幅 {drop}</small></h2>
    <p>匹配来源　{escape(source)}　 · 　最短 PBS 距离　{value(r['min_pbs'])}　 · 　最小制动余量　{value(r['min_spare'])}</p>
    <div class="legend">● 车速　<span>━ 硬上限（图内）</span>　 · 　{len(rows)} 个采样点</div>{chart(rows,r)}
    <details open><summary>关键变化</summary><table><thead><tr><th>定位</th><th>模拟时刻</th><th>坐标 X / Y / Z</th><th>证据</th></tr></thead>
    <tbody>{events}</tbody></table></details><ul>{notes}</ul></article>"""


HEADER = """<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1"><title>PXP 列车异常分析</title>
<style>
body{background:#eef3f5;color:#122e43;font:15px/1.6 system-ui,"Microsoft YaHei",sans-serif;margin:32px auto;padding:0 16px;max-width:980px}
article{background:white;border:1px solid #d6e2e7;border-radius:14px;padding:22px;margin:20px 0;break-inside:avoid}
header{display:flex;justify-content:space-between;gap:8px;flex-wrap:wrap}em{font-style:normal;color:#0b625c;background:#dff3ed;padding:2px 12px;border-radius:14px}
h1{margin:0}h2{font-size:29px;margin:10px 0}small{font-size:16px;color:#8a4217}
svg,table{width:100%}svg{font-size:14px;fill:#436076}.legend{color:#076a80}.legend span{color:#9c5700}
table{border-collapse:collapse;font-variant-numeric:tabular-nums}th,td{border-bottom:1px solid #e4eaef;padding:6px;text-align:left}
summary{cursor:pointer;font-weight:600}ul,p{color:#455e70}ul{padding-left:20px}td:first-child{white-space:nowrap}
</style><body><main><h1>PXP 列车异常分析</h1>
<p>以模拟时刻对齐样本。速度、距离使用游戏内部单位。匹配结果是排查线索，采样可能遗漏帧间变化。</p>"""

def write_file(path, content):
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent, delete=False) as fp:
        tmp = Path(fp.name)
        fp.write(content)
    tmp.replace(path)


def matches(event, args):
    if not args:
        return True
    for key in ("id", "company", "unit", "vehicle_id"):
        v = getattr(args, key)
        if v is not None and event[key] != v:
            return False
    frame = event["trigger_frame"]
    return ((args.from_frame is None or frame is not None and frame >= args.from_frame) and
            (args.to_frame is None or frame is not None and frame <= args.to_frame))


def report(run, args=None):
    """Read only original event files. Keep invalid records separate and visible."""
    results, cards, errors = [], [], []
    if not run.is_dir() or not (run / "status.json").is_file():
        raise ValueError(f"Not a capture directory: {run}")
    for file in sorted(run.glob("event-*.json")):
        try:
            event = json.loads(file.read_text(encoding="utf-8"))
            if not matches(event, args):
                continue
            r = analyze_event(event)
            cards.append(card(r, event["samples"]))
            results.append(r)
        except (ValueError, KeyError, TypeError, AttributeError, OverflowError, OSError) as error:
            errors.append(f"{file.name} · {error}")
    filtered = args and any(getattr(args, k) is not None for k in
                            ("id", "company", "unit", "vehicle_id", "from_frame", "to_frame"))
    stem = "filtered" if filtered else "analysis"
    payload = {"version": 1, "events": results, "errors": errors}
    if filtered:
        payload["filter"] = {key: getattr(args, key) for key in
                             ("id", "company", "unit", "vehicle_id", "from_frame", "to_frame")}
    line = "筛选结果" if filtered else "全部记录"
    summary = f"<p>{escape(run.name)}　·　{line} {len(results)} 件　·　无法解析 {len(errors)} 件</p>"
    if errors:
        summary += "<ul>" + "".join(f"<li>{escape(e)}</li>" for e in errors) + "</ul>"
    page = run / (stem + ".html")
    write_file(run / (stem + ".json"), json.dumps(payload, ensure_ascii=False, indent=2))
    write_file(page, HEADER + summary + "".join(cards) + "</main></body></html>")
    print("Report", page, "events", len(results), "errors", len(errors), flush=True)
    return page, len(errors)


def add_command(sub, directory):
    cmd = sub.add_parser("analyze", help="build an offline evidence report from saved events")
    cmd.add_argument("--run", type=Path, help="specific capture directory (default: latest)")
    cmd.add_argument("--output", type=Path, default=directory / "captures", help="capture parent directory")
    for key in ("id", "company", "unit", "vehicle-id", "from-frame", "to-frame"):
        cmd.add_argument("--" + key, type=int)
    cmd.add_argument("--open", action="store_true", help="open the HTML report on Windows")


def run_analysis(args):
    import os
    from pxp_capture import find_run
    if args.from_frame is not None and args.to_frame is not None and args.from_frame > args.to_frame:
        raise ValueError("Invalid frame interval")
    page, errors = report(find_run(args), args)
    if args.open and os.name == "nt":
        os.startfile(str(page.resolve()))
    return 1 if errors else 0
