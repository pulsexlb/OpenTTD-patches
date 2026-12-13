#!/usr/bin/env python3
"""Analysis fixtures are synthetic unless a recorded game is explicitly loaded."""
import argparse
import json
from pathlib import Path
import sys
import tempfile
import unittest

from test_capture import row

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "utils"))
from pxp_analyze import analyze_event, report, add_command


def build(*trains, trigger=1):
    return dict(id=1, company=13, unit=142, vehicle_id=95196, trigger_tick=trigger, trigger_frame=trigger,
                state="complete", samples=[dict(tick=i, frame=i, train=t) for i, t in enumerate(trains)])


def cap(source, speed, tick=1):
    return dict(tick=tick, strict=200, advisory=speed, strict_source="track", advisory_source=source)


class AnalyzeTests(unittest.TestCase):
    def test_142_report_with_simulated_extension(self):
        rows = [row(s, remaining=d) for s, d in [(199, 155), (198, 154), (88, 31), (86, 150),
                                                (131, 128), (171, 110), (181, 100), (199, 80)]]
        event = build(*rows, trigger=2)
        ticks = [226980, 226981, 227100, 227101, 227157, 227236, 227261, 227324]
        for s, n in zip(event["samples"], ticks):
            s.update(frame=n, tick=n)
        event.update(trigger_tick=227100, trigger_frame=227100)
        r = analyze_event(event)
        self.assertEqual(r["code"], "extension")
        self.assertEqual((r["first_drop"]["frame"], r["minimum"]["frame"]), (226981, 227101))
        self.assertEqual((r["drop_percent"], r["min_pbs"], r["min_spare"]), (56.8, 31, None))

    def test_short_pbs_alone(self):
        r = analyze_event(build(row(199), row(88, 31), row(86, 28)))
        self.assertEqual(r["code"], "unknown")

    def test_boundary(self):
        for remaining, code in [(79, "room"), (80, "room"), (81, "unknown")]:
            check = dict(tick=1, remaining=remaining, required=60, margin=20)
            r = analyze_event(build(row(190), row(135, braking_check=check)))
            self.assertEqual((r["min_spare"], r["code"]), (remaining - 80, code))

    def test_caps(self):
        for name, code in [("pbs_end", "pbs"), ("buried_horizon", "horizon"),
                           ("curve_ahead", "curve"), ("signal_sight", "limit")]:
            r = analyze_event(build(row(199), row(119, braking=cap(name, 120))))
            self.assertEqual((r["source"], r["code"]), (name, code))
            self.assertIn("建议上限", next(e["text"] for e in r["evidence"] if e["kind"] == "limit"))

    def test_stale(self):
        r = analyze_event(build(row(199), row(88, braking=cap("pbs_end", 88, 0),
                                               braking_check=dict(tick=0, remaining=1, required=2, margin=3))))
        self.assertIsNone(r["min_spare"])
        self.assertEqual(r["code"], "unknown")

    def test_station_and_overlap(self):
        r = analyze_event(build(row(180), row(100), row(0, loading=True)))
        self.assertEqual(r["code"], "station")
        r = analyze_event(build(row(180), row(100, None), row(0, loading=True)))
        self.assertEqual(r["code"], "mixed")

    def test_recovery_before_unrelated_stop(self):
        r = analyze_event(build(row(180), row(100), row(180), row(0, loading=True)))
        self.assertEqual((r["code"], r["min_speed"]), ("unknown", 100))

    def test_claim_handover(self):
        path = dict(first=1, end=4, route_size=8, joined_exit=123)
        rows = [row(160), row(100, claim=True, underground=True, reservation=path),
                row(110, claim=True, underground=False, tail_underground=True, reservation=path),
                row(130, claim=False, underground=False)]
        r = analyze_event(build(*rows))
        self.assertNotEqual(r["code"], "claim")
        self.assertIn("route", [item["kind"] for item in r["evidence"]])
        rows[2].update(claim=False, underground=True, reservation=None)
        self.assertEqual(analyze_event(build(*rows))["code"], "claim")

    def test_gap(self):
        self.assertEqual(analyze_event(build(row(112), row(112, None)))["code"], "gap")

    def test_reject_mixed_identity_and_time(self):
        with self.assertRaises(ValueError):
            analyze_event(build(row(190), row(120, unit=34)))
        e = build(row(160), row(90))
        e["samples"][1]["tick"] = 0
        with self.assertRaises(ValueError):
            analyze_event(e)

    def test_offline_report_and_filters(self):
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
            run = Path(tmp)
            (run / "status.json").write_text("{}")
            event = build(row(199), row(88, braking=cap("<script>", 88)))
            event.update(state="interrupted", trigger_frame=None)
            for s in event["samples"]:
                s["frame"] = None
            path = run / "event-0001.json"
            original = json.dumps(event).encode()
            path.write_bytes(original)
            (run / "event-0002.json").write_text("{")
            page, errors = report(run)
            self.assertEqual(errors, 1)
            html = page.read_text(encoding="utf8")
            self.assertIn("时刻 1", html)
            self.assertIn("interrupted", html)
            self.assertNotIn("<script>", html)
            self.assertEqual(path.read_bytes(), original)
            parser = argparse.ArgumentParser()
            add_command(parser.add_subparsers(), run)
            for opt, count in [(("--company", "13"), 1), (("--vehicle-id", "7"), 0), (("--from-frame", "1"), 0)]:
                report(run, parser.parse_args(["analyze", *opt]))
                self.assertEqual(len(json.loads((run / "filtered.json").read_text(encoding="utf8"))["events"]), count)
            self.assertEqual(page.read_text(encoding="utf8"), html)


if __name__ == "__main__":
    unittest.main()
