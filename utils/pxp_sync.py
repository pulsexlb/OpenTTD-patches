"""Read-only aligned multiplayer sampling and offline train evidence comparison."""
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import gzip
from html import escape
import json
import os
from pathlib import Path
import secrets
import tempfile
from threading import Event
import time
import zlib

from pxp_analyze import HEADER, write_file
from pxp_capture import save

MAX_BYTES = 32 * 1024 * 1024
MAX_FRAMES = 300
GROUPS = ("braking", "braking_check", "pbs", "reservation")
OBSERVATIONS = ("braking", "braking_check")


def add_commands(sub, directory):
    sync = sub.add_parser("sync", help="record one endpoint or a local set of server and clients")
    sync.add_argument("--peers", type=int, nargs="+", help="additional local Debug Ports sharing the same key")
    sync.add_argument("--count", type=int, default=30, help="aligned samples per endpoint, 1..300")
    sync.add_argument("--company", type=int)
    sync.add_argument("--unit", type=int)
    sync.add_argument("--vehicle-id", type=int)
    sync.add_argument("--match", default="", help="same run label on independently recorded machines")
    compare = sub.add_parser("compare", help="compare trace directories without a game or key")
    compare.add_argument("--server", required=True, type=Path)
    compare.add_argument("--client", required=True, nargs="+", type=Path)
    for cmd in (sync, compare):
        cmd.add_argument("--output", type=Path, default=directory / "sync")
        cmd.add_argument("--open", action="store_true", help="open comparison in a Windows browser")


def new_dir(parent, name):
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    return Path(tempfile.mkdtemp(prefix=time.strftime(name + "-%Y%m%d-%H%M%S-"), dir=parent))


def capture_peer(client, folder, count, selector, match, stop):
    """Keep each finished snapshot recoverable independently of the final connection state."""
    folder.mkdir()
    meta = dict(version=1, session=client.session, match=match, selector=selector, role=None,
                state="recording", samples=0, requested=count, timeouts=0, bytes=0)
    path = folder / "trace.json"
    save(path, meta)
    last = None
    try:
        for _ in range(count):
            if stop.is_set():
                meta["state"] = "cancelled"
                break
            try:
                if "unit" in selector or "vehicle_id" in selector:
                    row = client.request("train.sync", **selector)
                    train = row.pop("train")
                    row["trains"] = [train] if train else []
                else:
                    row = client.scan(selector.get("company"), aligned=True)
            except ValueError as error:
                if str(error) != "sample_timeout":
                    raise
                meta["timeouts"] += 1
                save(path, meta)
                if meta["timeouts"] >= 3:
                    meta["state"] = "timeout"
                    break
                continue
            frame, tick = row["frame"], row["tick"]
            if (row["role"] not in ("server", "client") or row["mode"] != "game" or row["paused"]
                    or frame is None or frame % 10 or meta["role"] not in (None, row["role"])
                    or (last and (frame <= last[0] or tick <= last[1]))):
                raise ValueError("Invalid or reset multiplayer timeline")
            meta["role"] = row["role"]
            row["session"] = client.session
            raw = json.dumps(row, separators=(",", ":")).encode()
            payload = gzip.compress(raw, compresslevel=1) if len(raw) <= MAX_BYTES else b""
            if not payload or meta["bytes"] + len(payload) > MAX_BYTES:
                meta["state"] = "size_limit"
                break
            tmp = folder / "frame.tmp"
            tmp.write_bytes(payload)
            tmp.replace(folder / f"frame-{frame:010d}.json.gz")
            meta["bytes"] += len(payload)
            meta["samples"] += 1
            last = frame, tick
            save(path, meta)
        else:
            meta["state"] = "complete" if not meta["timeouts"] else "partial"
    except BaseException:
        meta["state"] = "interrupted"
        raise
    finally:
        save(path, meta)
        print(folder, meta["role"], meta["state"], meta["samples"], flush=True)
    return folder


class Trace:
    """Index by frame. Read the large fleet payloads one snapshot at a time."""
    def __init__(self, folder):
        self.folder = folder
        self.frames = {}
        self.events = {}
        if (folder / "trace.json").is_file():
            self.meta = json.loads((folder / "trace.json").read_text(encoding="utf8"))
            if self.meta["version"] != 1:
                raise ValueError("Unknown trace version")
            for path in folder.glob("frame-*.json.gz"):
                frame = int(path.name[6:-8])
                if frame < 0 or frame % 10:
                    raise ValueError("Unexpected synchronized frame number")
                if frame in self.frames:
                    raise ValueError("Duplicate frame")
                self.frames[frame] = path
            if len(self.frames) > MAX_FRAMES:
                raise ValueError("Too many snapshots")
        else:
            self.load_events()
        if not self.frames:
            raise ValueError(f"No network frames in {folder}")

    def load_events(self):
        # Overlapping incidents can contain the same vehicle and frame.
        self.meta = dict(role=None, session=None, selector=None, match="", state="events")
        for path in sorted(self.folder.glob("event-*.json")):
            event = json.loads(path.read_text(encoding="utf8"))
            for k in ("role", "session"):
                if self.meta[k] not in (None, event[k]):
                    raise ValueError("Mixed sessions or roles in event directory")
                self.meta[k] = event[k]
            for row in event["samples"]:
                frame, tick, t = row["frame"], row["tick"], row["train"]
                if frame is None:
                    raise ValueError("Offline samples have no multiplayer frame")
                if t["vehicle_id"] != event["vehicle_id"]:
                    raise ValueError("Mixed event vehicle IDs")
                if self.frames.setdefault(frame, tick) != tick:
                    raise ValueError("Multiple ticks for one frame")
                trains = self.events.setdefault(frame, {})
                if trains.setdefault(t["vehicle_id"], t) != t:
                    raise ValueError("Ambiguous duplicate observation")
        previous = None
        for frame in sorted(self.frames):
            if previous is not None and self.frames[frame] < previous:
                raise ValueError("Inconsistent event timeline")
            previous = self.frames[frame]

    def read(self, frame):
        if self.events:
            return self.frames[frame], self.events[frame]
        try:
            with gzip.open(self.frames[frame], "rb") as fp:
                raw = fp.read(MAX_BYTES + 1)
        except (OSError, EOFError, zlib.error) as error:
            raise ValueError(f"Unreadable compressed frame {frame} in {self.folder}") from error
        if len(raw) > MAX_BYTES:
            raise ValueError("Oversize frame")
        data = json.loads(raw)
        if (data["session"] != self.meta["session"] or data["role"] != self.meta["role"] or
                data["frame"] != frame or data["mode"] != "game" or data["paused"]):
            raise ValueError("Invalid frame identity")
        trains = {t["vehicle_id"]: t for t in data["trains"]}
        if len(trains) != len(data["trains"]):
            raise ValueError("Duplicate vehicle in snapshot")
        return data["tick"], trains

def changes(left, right, prefix=""):
    """Do not equate missing instrumentation with a change in the simulation."""
    for key in sorted(left.keys() | right.keys()):
        path = prefix + key
        a, b = left.get(key), right.get(key)
        if not prefix and key in OBSERVATIONS and a is None and b is None:
            continue
        if key not in left or key not in right:
            yield path, "unavailable", a, b
        elif isinstance(a, dict) and isinstance(b, dict):
            if a != b:
                yield from changes(a, b, path + ".")
        elif a != b:
            yield path, "different", a, b


def compare_pair(server, peer):
    if server.meta["role"] != "server" or peer.meta["role"] != "client":
        raise ValueError("Expected server then client trace")
    if not server.meta["session"] or not peer.meta["session"] or server.meta["session"] == peer.meta["session"]:
        raise ValueError("Missing or duplicate session")
    if server.meta["match"] != peer.meta["match"]:
        raise ValueError("Run labels do not match")
    if server.meta["selector"] != peer.meta["selector"]:
        raise ValueError("Different train selections")
    sf, cf = server.frames.keys(), peer.frames.keys()
    result = dict(client=peer.folder.name, server_state=server.meta["state"], client_state=peer.meta["state"],
                  server_frames=len(sf), client_frames=len(cf), server_only=sorted(sf - cf),
                  client_only=sorted(cf - sf), same_time=[], tick_conflicts=[], missing_vehicles=0,
                  first_missing=None, compared=0, differing_rows=0, first_difference=None,
                  examples=[], coverage=Counter({k: 0 for k in GROUPS}), unavailable=Counter(), fields=Counter())
    last = None
    for frame in sorted(sf & cf):
        st, left = server.read(frame)
        ct, right = peer.read(frame)
        if last and (st <= last[0] or ct <= last[1]):
            raise ValueError("Frame sequence crosses paused or reset timeline")
        last = st, ct
        if st != ct:
            result["tick_conflicts"].append(dict(frame=frame, server=st, client=ct))
            continue
        result["same_time"].append(frame)
        missing = left.keys() ^ right.keys()
        result["missing_vehicles"] += len(missing)
        if missing and not result["first_missing"]:
            vehicle = min(missing)
            result["first_missing"] = dict(frame=frame, tick=st, vehicle_id=vehicle,
                                           present="server" if vehicle in left else "client")
        for vehicle in sorted(left.keys() & right.keys()):
            a, b = left[vehicle], right[vehicle]
            if any(not {"speed", "company", "unit"} <= t.keys() for t in (a, b)):
                raise ValueError("Incomplete train identity or speed")
            result["compared"] += 1
            for key in GROUPS:
                if key in OBSERVATIONS:
                    # Only an actual calculation in the sampled tick is comparable.
                    if not all(t.get(key) and t[key].get("tick") == st for t in (a, b)):
                        result["unavailable"][key] += 1
                        if a.get(key) is not None or b.get(key) is not None:
                            a = dict(a, **{key: None})
                            b = dict(b, **{key: None})
                        continue
                if key in a and key in b:
                    result["coverage"][key] += 1
            if a == b:
                continue
            different = False
            for path, state, av, bv in changes(a, b):
                if state == "unavailable":
                    result["unavailable"][path] += 1
                    continue
                different = True
                result["fields"][path] += 1
                if len(result["examples"]) < 50:
                    e = dict(frame=frame, tick=st, vehicle_id=vehicle, company=a["company"], unit=a["unit"],
                             field=path, server=av, client=bv)
                    result["examples"].append(e)
                    if not result["first_difference"]:
                        result["first_difference"] = e
            result["differing_rows"] += int(different)
    if result["first_difference"]:
        verdict = "different"
    elif result["tick_conflicts"]:
        verdict = "timeline"
    elif not result["compared"]:
        verdict = "no_overlap"
    elif result["missing_vehicles"]:
        verdict = "partial"
    else:
        verdict = "matched"
    result["verdict"] = verdict
    if not server.events and not peer.events:
        union = sf | cf
        result["unsampled_between"] = (max(union) - min(union)) // 10 + 1 - len(union)
    return result


VERDICTS = {"different": "发现字段差异", "timeline": "同帧模拟时刻不一致", "no_overlap": "无可比车辆样本",
            "partial": "部分车辆缺少对端样本", "matched": "可比字段一致"}


def show(v):
    return escape(json.dumps(v, ensure_ascii=False)) if not isinstance(v, str) else escape(v)


def section(r):
    totals = r["coverage"]
    line = (f"服务器 {r['server_frames']} 帧，客户端 {r['client_frames']} 帧。"
            f"同帧同时刻 {len(r['same_time'])} 帧，共比较 {r['compared']} 条车辆记录，"
            f"其中 {r['differing_rows']} 条有差异。")
    notes = [f"仅服务器采到 {len(r['server_only'])} 帧，仅客户端采到 {len(r['client_only'])} 帧，"
             f"共同帧内单边车辆记录 {r['missing_vehicles']} 条。",
             f"可比记录数　限速 {totals['braking']}　制动余量 {totals['braking_check']}　"
             f"PBS 状态 {totals['pbs']}　地下预留状态 {totals['reservation']}。"]
    if r.get("unsampled_between"):
        notes.append(f"两端均未采到的十帧节点 {r['unsampled_between']} 个。")
    if r["same_time"]:
        notes.append(f"共同帧范围 {r['same_time'][0]} 至 {r['same_time'][-1]}，不保证连续。")
    if r["tick_conflicts"]:
        c = r["tick_conflicts"][0]
        notes.append(f"首次时刻冲突在帧 {c['frame']}，服务端 {c['server']}，客户端 {c['client']}。该帧不做车辆比较。")
    if r["first_missing"]:
        m = r["first_missing"]
        notes.append(f"帧 {m['frame']} 车辆 ID {m['vehicle_id']} 仅在 {m['present']} 记录中出现。")
    notes.append(f"记录状态　{r['server_state']} / {r['client_state']}")
    details = ""
    if r["examples"]:
        first = r["first_difference"]
        details = f"<h3>首次观测差异 · 帧 {show(first['frame'])} · ID {show(first['vehicle_id'])}</h3>"
        details += "<table><tr><th>帧 / 时刻</th><th>公司 / 车号 / ID</th><th>字段</th><th>服务器</th><th>客户端</th></tr>"
        for e in r["examples"]:
            details += (f"<tr><td>{show(e['frame'])} / {show(e['tick'])}</td>"
                        f"<td>{show(e['company'])} / {show(e['unit'])} / {show(e['vehicle_id'])}</td>"
                        f"<td>{show(e['field'])}</td><td>{show(e['server'])}</td><td>{show(e['client'])}</td></tr>")
        details += "</table><p>按帧、车辆 ID 和字段名排序，最多展示 50 条字段差异。</p>"
    return (f"<article><header><b>{escape(r['client'])}</b><em>{VERDICTS[r['verdict']]}</em></header>"
            f"<p>{line}</p><ul>" + "".join(f"<li>{escape(n)}</li>" for n in notes) + "</ul>"
            + details + "</article>")


def compare(server, clients, output, open_page=False):
    if not clients or len({c.meta["session"] for c in clients}) != len(clients):
        raise ValueError("Provide distinct client recordings")
    pairs = [compare_pair(server, c) for c in clients]
    overlap = sorted(set.intersection(*(set(r["same_time"]) for r in pairs)))
    result = dict(version=1, server=server.folder.name, match=server.meta["match"],
                  selector=server.meta["selector"], common_frames=overlap, clients=pairs)
    examples = [dict(r["first_difference"], client_name=r["client"]) for r in pairs if r["first_difference"]]
    result["first_difference"] = min(examples, key=lambda e: (e["frame"], e["vehicle_id"], e["field"]), default=None)
    header = HEADER.split("<h1>")[0].replace("列车异常分析", "多端同步比对")
    text = (f"<h1>PXP 多端同步比对</h1><p>服务器 {escape(server.folder.name)} · {len(clients)} 个客户端"
            f" · 所有端同时采到 {len(overlap)} 个同帧同时刻样本</p>"
            "<p>请确认各记录来自同一局游戏。只比较相同联机帧、模拟时刻和车辆 ID 的可用字段。"
            "漏采和未执行的计算单独统计。首次观测差异不能证明首次失步或故障根因。</p>")
    first = result["first_difference"]
    if first:
        text += (f"<h2>首次观测差异 · 帧 {show(first['frame'])}</h2><p>{show(first['client_name'])} · "
                 f"车辆 ID {show(first['vehicle_id'])} · {show(first['field'])}　"
                 f"服务器 {show(first['server'])} / 客户端 {show(first['client'])}</p>")
    page = output / "comparison.html"
    write_file(output / "comparison.json", json.dumps(result, ensure_ascii=False, indent=2))
    write_file(page, header + text + "".join(section(r) for r in pairs) + "</main></body></html>")
    print("Comparison", page, "common frames", len(overlap))
    for r in pairs:
        print(r["client"], r["verdict"], "compared", r["compared"], "different", r["differing_rows"])
    if open_page and os.name == "nt":
        os.startfile(str(page.resolve()))
    return result

def compare_command(args):
    server = Trace(args.server)
    clients = [Trace(p) for p in args.client]
    compare(server, clients, new_dir(args.output, "comparison"), args.open)
    return 0


def record_command(args, key, client_type):
    ports = [args.port] + (args.peers or [])
    if len(set(ports)) != len(ports) or len(ports) > 4 or any(not 1 <= p <= 65535 for p in ports):
        raise ValueError("Choose 1 to 4 distinct local ports")
    if not 1 <= args.count <= MAX_FRAMES:
        raise ValueError("Count must be 1..300")
    if (args.vehicle_id is not None and args.company is not None) or (args.unit is not None and args.company is None):
        raise ValueError("Select a vehicle ID, company or company and unit")
    selector = {k: getattr(args, k) for k in ("vehicle_id", "company", "unit") if getattr(args, k) is not None}
    run = new_dir(args.output, "sync")
    print("Recording", run, flush=True)
    match = args.match or (secrets.token_hex(8) if args.peers else "")
    stop = Event()

    def record(port):
        try:
            with client_type(key, port) as client:
                return capture_peer(client, run / f"port-{port}", args.count, selector, match, stop)
        except BaseException:
            stop.set()
            raise

    with ThreadPoolExecutor(max_workers=len(ports)) as pool:
        jobs = [pool.submit(record, p) for p in ports]
        try:
            traces = [Trace(job.result()) for job in jobs]
        finally:
            stop.set()
    if len(traces) > 1:
        compare(traces[0], traces[1:], run, args.open)
    return int(any(t.meta["state"] != "complete" for t in traces))
