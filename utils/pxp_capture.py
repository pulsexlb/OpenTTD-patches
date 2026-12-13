"""Bounded, read-only recorder for PXP Debug Port snapshots (Python 3.9+)."""
from collections import deque
from datetime import datetime, timezone
import json
from pathlib import Path
import tempfile
import time


def add_commands(sub, directory):
    record = sub.add_parser("capture", help="record train incidents into a new run directory")
    record.add_argument("--company", type=int)
    record.add_argument("--unit", type=int)
    record.add_argument("--vehicle-id", type=int)
    record.add_argument("--interval-ms", type=int, default=250)
    record.add_argument("--before", type=int, default=32)
    record.add_argument("--after", type=int, default=48)
    record.add_argument("--drop-percent", type=int, default=20)
    record.add_argument("--min-drop", type=int, default=20)
    record.add_argument("--count", type=int, default=0, help="number of polls, 0 runs until Ctrl+C")
    record.add_argument("--max-events", type=int, default=128)
    show = sub.add_parser("history", help="read saved incidents without connecting to the game")
    show.add_argument("--run", type=Path, help="specific capture directory (default: latest)")
    show.add_argument("--id", type=int, help="print one full event, including samples")
    for cmd in (record, show):
        cmd.add_argument("--output", type=Path, default=directory / "captures")


def save(path, obj):
    # Each run has a private directory and one writer. Keep the last good version on failure.
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, separators=(",", ":")), encoding="utf-8")
    tmp.replace(path)


def find_run(args):
    run = args.run
    if run is None:
        runs = list(args.output.glob("capture-*/status.json"))
        if not runs:
            raise ValueError("No captures in " + str(args.output))
        run = max(runs, key=lambda p: p.stat().st_mtime_ns).parent
    return run


def retained_ids(info):
    """A rolling run has non-consecutive IDs. Old and manual runs are contiguous."""
    if "slots" in info:
        return sorted(set(map(int, info["slots"])).union(info.get("preview_ids", [])), reverse=True)
    return range(info["events"], 0, -1)


def read_incident(run, info, number):
    # A slot can rotate between the index and file reads. Never return another train.
    if number in info.get("preview_ids", []):
        preview = json.loads((run / "preview.json").read_text(encoding="utf-8"))
        event = preview.get(str(number))
        if event is None or event["id"] != number or event["session"] != info["session"]:
            return None
        return event
    if "slots" in info:
        slot = info["slots"].get(str(number))
        if slot is None:
            return None
        path = run / f"event-{int(slot):04d}.json"
    else:
        path = run / f"event-{number:04d}.json"
    event = json.loads(path.read_text(encoding="utf-8"))
    if event["id"] != number:
        return None
    if event["session"] != info["session"]:
        raise ValueError("Wrong recording session")
    return event


def history(args):
    run = find_run(args)
    if args.id is not None:
        info = json.loads((run / "status.json").read_text(encoding="utf-8"))
        data = read_incident(run, info, args.id)
        if data is None:
            raise ValueError("Incident not retained in this recording")
        print(json.dumps(data, indent=2))
    else:
        print((run / "status.json").read_text(encoding="utf-8"))
        for path in sorted(run.glob("event-*.json")):
            data = json.loads(path.read_text(encoding="utf-8"))
            del data["samples"]
            print(json.dumps(data))
    return 0


def excluded(train):
    for key in ("loading", "depot", "stopped", "crashed"):
        if train[key]:
            return key
    return None


def triggers(previous, current, peak, percent, minimum):
    """A suspicion is an observation, never a claim about the driver's intent."""
    if not previous or excluded(current):
        return []
    result = []
    speed = current["speed"]
    if peak - speed >= minimum and (peak - speed) * 100 >= peak * percent:
        result.append("speed_drop")
    if previous["speed"] > 0 and speed == 0:
        result.append("unexpected_stop")
    old, new = previous["pbs"], current["pbs"]
    if previous["speed"] > 0 and old and not old["depot_end"] and old["remaining"] >= 32:
        if new is None or (not new["depot_end"] and new["remaining"] <= 0):
            result.append("pbs_gap")
    if previous["claim"] and not current["claim"] and current["underground"]:
        result.append("underground_claim_lost")
    return result


class Track:
    def __init__(self, before):
        self.buffer = deque(maxlen=before)
        self.active = None
        self.latched = False


class Recorder:
    rolling = False

    def __init__(self, run, session, args):
        self.run, self.session, self.args = run, session, args
        self.tracks = {}
        self.last = None
        self.total = 0
        self.timeouts = 0
        self.last_write = 0
        self.status("starting")

    def summary(self, state):
        return dict(session=self.session, state=state, events=self.total, trains=len(self.tracks),
                    last=self.last, timeouts=self.timeouts, updated_utc=datetime.now(timezone.utc).isoformat())

    def status(self, state):
        save(self.run / "status.json", self.summary(state))
        self.last_write = time.monotonic()

    def store(self, track, state):
        event = track.active
        if not event:
            return
        event["state"] = state
        save(self.run / f"event-{event['id']:04d}.json", event)
        if state != "recording":
            track.active = None
            from pxp_analyze import analyze_event
            result = analyze_event(event)
            print("analysis", event["id"], result["code"], result["source"], flush=True)

    def reset(self, state):
        for track in self.tracks.values():
            self.store(track, state)
        self.tracks.clear()
        self.last = None

    def finish(self, state):
        for track in self.tracks.values():
            self.store(track, state)
        self.status(state)
        if self.total:
            from pxp_analyze import report
            report(self.run)

    def feed(self, data):
        stamp = {k: data[k] for k in ("snapshot", "tick", "frame", "role", "mode", "paused")}
        last = self.last
        if last and (stamp["tick"] < last["tick"] or stamp["role"] != last["role"] or
                     stamp["mode"] != last["mode"] or (stamp["frame"] is not None and
                     last["frame"] is not None and stamp["frame"] < last["frame"])):
            self.reset("timeline_reset")
            last = None
        self.last = stamp
        if stamp["mode"] == "game" and not stamp["paused"] and (not last or last["tick"] != stamp["tick"]):
            seen = set()
            for train in data["trains"]:
                key = train["vehicle_id"], train["company"], train["unit"]
                seen.add(key)
                if key not in self.tracks:
                    self.tracks[key] = Track(self.args.before)
                self.observe(self.tracks[key], stamp, train)
            for key in self.tracks.keys() - seen:
                self.store(self.tracks.pop(key), "train_missing")
        if time.monotonic() - self.last_write >= 1:
            self.status("recording")

    def observe(self, track, stamp, train):
        sample = dict(tick=stamp["tick"], frame=stamp["frame"], snapshot=stamp["snapshot"], train=train)
        buf = track.buffer
        prev = buf[-1]["train"] if buf else None
        reason = excluded(train)
        if prev and prev["destination"] != train["destination"]:
            reason = reason or "destination_changed"
        if reason:
            buf.clear()
            track.latched = False
        peak = max((r["train"]["speed"] for r in buf), default=0)
        kinds = [] if reason else triggers(prev, train, peak, self.args.drop_percent, self.args.min_drop)
        if "speed_drop" not in kinds:
            track.latched = False
        elif track.latched and not track.active:
            kinds.remove("speed_drop")
        else:
            track.latched = True

        if kinds and not track.active and (self.rolling or self.total < self.args.max_events):
            self.total += 1
            track.active = dict(id=self.total, session=self.session, role=stamp["role"],
                                vehicle_id=train["vehicle_id"], company=train["company"], unit=train["unit"],
                                trigger_tick=stamp["tick"], trigger_frame=stamp["frame"], before=len(buf),
                                peak_speed=peak, min_speed=train["speed"], classification="suspected",
                                triggers=[], samples=list(buf))
            if not self.rolling:
                print("event", self.total, train["company"], train["unit"], stamp["tick"], *kinds, flush=True)

        event = track.active
        if event:
            event["samples"].append(sample)
            event["min_speed"] = min(event["min_speed"], train["speed"])
            for kind in kinds:
                if not any(item["kind"] == kind for item in event["triggers"]):
                    event["triggers"].append(dict(kind=kind, tick=stamp["tick"], frame=stamp["frame"]))
            caps = train.get("braking")
            if event["classification"] in ("suspected", "curve_limit"):
                if len(event["triggers"]) > 1:
                    event["classification"] = "suspected"
                elif (event["triggers"][0]["kind"] == "speed_drop" and caps and caps["tick"] == stamp["tick"]
                      and any(caps[k + "_source"] in ("curve", "curve_ahead") and caps[k] < peak
                              and abs(caps[k] - train["speed"]) <= 2 for k in ("strict", "advisory"))):
                    event["classification"] = "curve_limit"
            if reason and event["classification"] in ("suspected", "curve_limit"):
                event["classification"] = reason
            if train["loading"]:
                event["classification"] = "station_stop"
            done = len(event["samples"]) >= event["before"] + 1 + self.args.after
            self.store(track, "complete" if done else "recording")
        if not excluded(train):
            buf.append(sample)


class AutomaticRecorder(Recorder):
    """One pending observation per train. Retain recent completed windows in bounded slots."""
    rolling = True

    def __init__(self, run, session, args):
        self.slots = {}
        self.scheduled = set()
        self.partial = set()
        self.station_count = 0
        super().__init__(run, session, args)

    def summary(self, state):
        info = super().summary(state)
        active = [t.active for t in self.tracks.values() if t.active is not None]
        # Only a small preview is rewritten while longer sample windows mature.
        preview = {e["id"]: e for e in sorted(active, key=lambda e: e["id"])[-4:]}
        save(self.run / "preview.json", preview)
        info.update(slots=self.slots, retained=len(self.slots), partial_retained=len(self.partial),
                    station_stops=self.station_count,
                    pending=len(active), preview_ids=list(preview))
        return info

    def store(self, track, state):
        # With thousands of trains, serializing every pending window every
        # half-second overwhelms the sampler. Classify before assigning a slot.
        event = track.active
        if not event:
            return
        event["state"] = state
        if state == "recording":
            return
        track.active = None
        number = event["id"]
        # Keep ambiguous stops with PBS/claim changes in the diagnostic pool.
        scheduled = (event["classification"] == "station_stop" and
                     all(t["kind"] in ("speed_drop", "unexpected_stop") for t in event["triggers"]))
        self.station_count += int(scheduled)
        limit = self.args.max_events
        station_limit = limit // 4
        if scheduled and station_limit == 0:
            return
        victims = None
        if scheduled and len(self.scheduled) >= station_limit:
            victims = self.scheduled
        elif len(self.slots) >= limit:
            victims = self.slots
        incomplete = state != "complete"
        if victims is not None:
            # Disconnecting on a large map can finalize hundreds of windows
            # at once. Do not let the interrupted tail erase complete evidence.
            completed = len(self.slots) - len(self.partial)
            if incomplete and completed <= limit - max(1, limit // 4):
                victims = self.partial.intersection(victims)
                if not victims:
                    return
            oldest = min(victims)
            if oldest > number:
                return
            slot = self.slots.pop(oldest)
            self.scheduled.discard(oldest)
            self.partial.discard(oldest)
        else:
            slot = len(self.slots) + 1
        save(self.run / f"event-{slot:04d}.json", event)
        self.slots[number] = slot
        if incomplete:
            self.partial.add(number)
        if scheduled:
            self.scheduled.add(number)


def capture(client, args, *, automatic=False):
    if not (50 <= args.interval_ms <= 60000 and 1 <= args.before <= 128 and 0 <= args.after <= 128
            and 1 <= args.drop_percent <= 100 and args.min_drop > 0 and args.count >= 0
            and 1 <= args.max_events <= 512):
        raise ValueError("Invalid capture interval, threshold, sample window or event limit")
    selector = None
    if args.vehicle_id is not None:
        selector = dict(vehicle_id=args.vehicle_id)
    elif args.unit is not None:
        selector = dict(company=args.company, unit=args.unit)
    args.output.mkdir(parents=True, exist_ok=True, mode=0o700)
    prefix = time.strftime("capture-%Y%m%d-%H%M%S-")
    if automatic:
        prefix = f"capture-auto-{client.session}-"
    run = Path(tempfile.mkdtemp(prefix=prefix, dir=args.output))
    print("Capturing to", run, flush=True)
    save(run / "settings.json", {k: getattr(args, k) for k in (
        "port", "company", "unit", "vehicle_id", "before", "after", "interval_ms",
        "drop_percent", "min_drop", "max_events", "count")})
    recorder = (AutomaticRecorder if automatic else Recorder)(run, client.session, args)
    state = "interrupted"
    try:
        polls = 0
        while not args.count or polls < args.count:
            start = time.monotonic()
            polls += 1
            try:
                if selector is None:
                    data = client.scan(args.company)
                else:
                    data = client.train(**selector)
                    row = data.pop("train")
                    data["trains"] = [row] if row else []
                    if not row and polls == 1:
                        print(data.get("reason", "train_not_found"), flush=True)
            except ValueError as error:
                if str(error) != "sample_timeout":
                    raise
                recorder.timeouts += 1
                recorder.reset("sample_timeout")
                recorder.status("sample_timeout")
            else:
                if automatic and (data["mode"] != "game" or data["role"] != "client"):
                    state = "left_game"
                    return 0
                recorder.feed(data)
                if automatic and polls == 1:
                    recorder.status("recording")
                if not automatic and recorder.total >= args.max_events and not any(t.active for t in recorder.tracks.values()):
                    state = "event_limit"
                    print("Capture event limit reached", flush=True)
                    return 0
            if not args.count or polls < args.count:
                time.sleep(max(0, start + args.interval_ms / 1000 - time.monotonic()))
        state = "count_limit"
        return 0
    except KeyboardInterrupt:
        state = "cancelled"
        raise
    except (ConnectionError, TimeoutError):
        state = "disconnected"
        raise
    finally:
        recorder.finish(state)
