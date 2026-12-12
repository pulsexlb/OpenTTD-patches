#!/usr/bin/env python3
"""Regression checks for frame alignment and conservative train evidence comparison."""
from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
from threading import Event
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "utils"))
from pxp_sync import Trace, capture_peer, compare_pair, compare


def train(n=95196, speed=199, **fields):
    item = dict(vehicle_id=n, company=13, unit=142, speed=speed, pbs={"remaining": 31},
                reservation=None, braking=None, braking_check=None)
    item.update(fields)
    return item


def frame(n, *trains):
    return dict(role="server", mode="game", paused=False, tick=n + 1000, frame=n, trains=list(trains))


class SyncTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)

    def record(self, frames, name="server", label="test"):
        client = Mock(session=name)
        rows = deepcopy(frames)
        for r in rows:
            if isinstance(r, dict):
                r["role"] = "server" if name == "server" else "client"
        client.scan.side_effect = rows
        return Trace(capture_peer(client, self.folder / name, len(rows), {}, label, Event()))

    def pair(self, left, right):
        return compare_pair(self.record(left), self.record(right, "client"))

    def test_unaligned(self):
        r = self.pair([frame(10, train())], [frame(20, train())])
        self.assertEqual(r["verdict"], "no_overlap")
        self.assertIsNone(r["first_difference"])

    def test_stale_calculations(self):
        t = train(braking=dict(tick=1001, strict=31), braking_check=dict(tick=1010, enough=False))
        r = self.pair([frame(10, t)], [frame(10, train())])
        self.assertEqual(r["verdict"], "matched")
        self.assertEqual(r["coverage"]["braking"], 0)
        self.assertEqual(r["unavailable"]["braking_check"], 1)

    def test_conflicting_ticks(self):
        other = frame(10, train(speed=1))
        other["tick"] += 2
        r = self.pair([frame(10, train())], [other])
        self.assertEqual((r["verdict"], r["compared"]), ("timeline", 0))

    def test_identity_and_order(self):
        left = frame(10, train(), train(2))
        right = frame(10, train(2), train(), train(5))
        r = self.pair([left], [right])
        self.assertEqual(r["verdict"], "partial")
        self.assertEqual(r["first_missing"]["vehicle_id"], 5)
        self.assertEqual(r["compared"], 2)

    def test_first_field_difference(self):
        left = [frame(10, train()), frame(20, train()), frame(30, train())]
        right = [frame(10, train()), frame(20, train(pbs={"remaining": 3})), frame(30, train(speed=86))]
        r = self.pair(left, right)
        self.assertEqual(r["differing_rows"], 2)
        first = r["first_difference"]
        self.assertEqual((first["frame"], first["field"], first["server"], first["client"]), (20, "pbs.remaining", 31, 3))

    def test_changed_claim_and_actual_braking(self):
        a = train(reservation=dict(first=1, end=4), braking=dict(tick=1010, strict=95))
        b = train(reservation=dict(first=1, end=3), braking=dict(tick=1010, strict=85))
        r = self.pair([frame(10, a)], [frame(10, b)])
        self.assertEqual(r["fields"], {"reservation.end": 1, "braking.strict": 1})

    def test_missing_vs_null(self):
        a = train()
        del a["reservation"]
        b = train(reservation=dict(first=1, end=3), pbs=None)
        r = self.pair([frame(10, a)], [frame(10, b)])
        self.assertEqual(r["unavailable"]["reservation"], 1)
        self.assertEqual(r["first_difference"]["field"], "pbs")

    def test_selection_and_session(self):
        rows = [frame(20, train())]
        a, b = self.record(rows), self.record(rows, "client", label="other")
        with self.assertRaises(ValueError):
            compare_pair(a, b)
        b.meta.update(match="test", selector={"company": 2})
        with self.assertRaises(ValueError):
            compare_pair(a, b)
        b.meta.update(selector={}, session="server")
        with self.assertRaises(ValueError):
            compare_pair(a, b)

    def test_rewind_rejected(self):
        with self.assertRaises(ValueError):
            self.record([frame(20, train()), frame(10, train())])

    def test_duplicate_id(self):
        with self.assertRaises(ValueError):
            self.pair([frame(10, train(), train())], [frame(10, train())])

    def test_timeout_and_partial_capture(self):
        t = self.record([frame(10, train()), ValueError("sample_timeout")])
        self.assertEqual(t.meta["state"], "partial")
        self.assertEqual(t.meta["timeouts"], 1)
        self.assertEqual(len(t.frames), 1)

    def test_interrupted_trace(self):
        with self.assertRaises(ConnectionError):
            self.record([frame(10, train()), ConnectionError("closed")])
        t = Trace(self.folder / "server")
        self.assertEqual(t.meta["state"], "interrupted")
        self.assertEqual(t.read(10)[1][95196]["speed"], 199)

    def test_event_input(self):
        traces = []
        for name in ("server", "client"):
            folder = self.folder / name
            folder.mkdir()
            obj = dict(session=name, role=name, vehicle_id=95196, samples=[dict(frame=227101, tick=22333, train=train())])
            (folder / "event-0001.json").write_text(json.dumps(obj))
            traces.append(Trace(folder))
        self.assertEqual(compare_pair(*traces)["compared"], 1)

    def test_truncated_frame(self):
        t = self.record([frame(10, train())])
        path = t.frames[10]
        path.write_bytes(path.read_bytes()[:-4])
        with self.assertRaisesRegex(ValueError, "compressed frame 10"):
            t.read(10)

    def test_three_endpoints(self):
        left = self.record([frame(10, train()), frame(20, train())])
        a = self.record([frame(10, train()), frame(20, train())], "A")
        b = self.record([frame(20, train(unit="<script>"))], "B")
        r = compare(left, [a, b], self.folder)
        self.assertEqual(r["common_frames"], [20])
        self.assertEqual(r["first_difference"]["field"], "unit")
        self.assertNotIn("<script>", (self.folder / "comparison.html").read_text(encoding="utf8"))
        self.assertEqual([v["verdict"] for v in r["clients"]], ["matched", "different"])


if __name__ == "__main__":
    unittest.main()
