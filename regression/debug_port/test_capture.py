#!/usr/bin/env python3
"""Deterministic Debug Port capture regression, no game or network required."""
import argparse
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "utils"))
import pxp_capture as capture
from pxp_debug import DebugClient


def row(speed, remaining=100, **fields):
    train = dict(vehicle_id=95196, company=13, unit=142, speed=speed, destination=2418, loading=False,
                 depot=False, crashed=False, stopped=False, underground=False, tail_underground=False,
                 claim=False, pbs=None if remaining is None else dict(remaining=remaining, depot_end=False))
    return {**train, **fields}


def sample(tick, *trains, **fields):
    stamp = dict(snapshot=tick, tick=tick, frame=tick, mode="game", role="client", paused=False)
    return {**stamp, "trains": list(trains), **fields}


class CaptureTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        parser = argparse.ArgumentParser()
        capture.add_commands(parser.add_subparsers(), self.folder)
        self.args = parser.parse_args(["capture", "--after", "4", "--interval-ms", "50"])
        self.args.port = 3980
        self.rec = capture.Recorder(self.folder, "test", self.args)

    def read(self, n=1):
        return json.loads((self.folder / f"event-{n:04d}.json").read_text())

    def test_reported_142_speed_sequence(self):
        # Selected observations from the report with synthetic PBS context, not a game replay.
        for tick, speed in [(226980, 199), (226981, 198), (227100, 88), (227101, 86),
                            (227157, 131), (227236, 171), (227261, 181), (227324, 199)]:
            self.rec.feed(sample(tick, row(speed, 31 if tick == 227100 else 100)))
        event = self.read()
        self.assertEqual((event["trigger_tick"], event["peak_speed"], event["min_speed"]), (227100, 199, 86))
        self.assertEqual(event["classification"], "suspected")
        self.assertEqual([t["kind"] for t in event["triggers"]], ["speed_drop"])
        self.assertEqual(event["state"], "complete")
        self.assertEqual(len(event["samples"]), 7)
        self.assertEqual(self.rec.total, 1)

    def test_loading_during_window(self):
        for k, v in enumerate([180, 130, 70, 0, 0, 0]):
            self.rec.feed(sample(k, row(v, loading=v == 0, unit=61, vehicle_id=95090)))
        self.assertEqual(self.read()["classification"], "station_stop")
        self.assertEqual(self.rec.total, 1)

    def test_intentional_stop(self):
        for key in ("stopped", "depot", "crashed", "loading"):
            self.rec.feed(sample(1, row(160)))
            self.rec.feed(sample(2, row(0, None, **{key: True})))
        self.assertEqual(self.rec.total, 0)

    def test_curve_limit_is_evidence_not_a_pbs_fault(self):
        self.rec.feed(sample(1, row(112)))
        cap = dict(tick=2, strict_source="curve_ahead", strict=88, advisory_source="curve", advisory=88)
        self.rec.feed(sample(2, row(88, braking=cap)))
        self.assertEqual(self.read()["classification"], "curve_limit")
        self.rec.feed(sample(3, row(70, None)))
        self.assertEqual(self.read()["classification"], "suspected")

    def test_single_target_and_timeout(self):
        self.args.vehicle_id = 95196
        self.args.count = 4
        client = Mock(session="session")
        def detail(tick, speed):
            data = sample(tick)
            del data["trains"]
            return dict(data, train=row(speed))
        client.train.side_effect = [detail(1, 150), ValueError("sample_timeout"), detail(2, 80), detail(3, 0)]
        capture.capture(client, self.args)
        event = json.loads(next(self.args.output.glob("*/event-*.json")).read_text())
        self.assertEqual(event["trigger_tick"], 3)
        self.assertEqual(event["state"], "count_limit")
        self.assertEqual(event["before"], 1)
        client.train.assert_called_with(vehicle_id=95196)

    def test_stop_without_large_drop(self):
        self.rec.feed(sample(10, row(8)))
        self.rec.feed(sample(11, row(0)))
        self.assertEqual(self.read()["triggers"][0]["kind"], "unexpected_stop")

    def test_gap_and_stop_grouping(self):
        self.rec.feed(sample(1, row(155)))
        self.rec.feed(sample(2, row(155, None)))
        self.rec.feed(sample(3, row(0)))
        self.rec.finish("disconnected")
        event = self.read()
        self.assertEqual(event["state"], "disconnected")
        self.assertEqual([i["kind"] for i in event["triggers"]], ["pbs_gap", "speed_drop", "unexpected_stop"])
        self.assertEqual(self.rec.total, 1)

    def test_underground_only(self):
        self.rec.feed(sample(1, row(180, claim=True, underground=True)))
        self.rec.feed(sample(2, row(180)))
        self.assertEqual(self.rec.total, 0)
        self.rec.feed(sample(3, row(180, claim=True, underground=True)))
        self.rec.feed(sample(4, row(180, underground=True)))
        self.assertEqual(self.read()["triggers"][0]["kind"], "underground_claim_lost")

    def test_pause_rewind_and_reuse(self):
        self.rec.feed(sample(5, row(160)))
        self.rec.feed(sample(5, row(0), paused=True))
        self.rec.feed(sample(1, row(0)))
        self.rec.feed(sample(2, row(160)))
        self.rec.feed(sample(3, row(0, unit=999)))
        self.rec.feed(sample(4, row(160)))
        self.rec.feed(sample(5, row(0, destination=25)))
        self.assertEqual(self.rec.total, 0)

    def test_per_train_bounds_and_missing(self):
        self.args.before = 3
        for i in range(10):
            self.rec.feed(sample(i, row(150), row(125, vehicle_id=2)))
        self.rec.feed(sample(10, row(80), row(125, vehicle_id=2)))
        self.rec.feed(sample(11, row(120, vehicle_id=2)))
        self.assertEqual(self.read()["state"], "train_missing")
        self.assertEqual([r["tick"] for r in self.read()["samples"]], [7, 8, 9, 10])

    def test_interrupt_and_read_offline(self):
        client = Mock(session="session")
        client.scan.side_effect = [sample(1, row(190)), sample(2, row(90)), ConnectionError("offline")]
        with self.assertRaises(ConnectionError):
            capture.capture(client, self.args)
        self.args.id = 1
        self.args.run = None
        with contextlib.redirect_stdout(io.StringIO()) as output:
            capture.history(self.args)
        self.assertEqual(json.loads(output.getvalue())["state"], "disconnected")

    def test_scan_pages(self):
        for tick in (1, 2):
            client = Mock(request_id=3, timeout=1)
            client.request.return_value = sample(1, row(150), next=1)
            client._read.return_value = dict(id=3, result=sample(tick, row(110, vehicle_id=3), next=None))
            if tick == 1:
                self.assertEqual(len(DebugClient.scan(client)["trains"]), 2)
            else:
                with self.assertRaises(ValueError):
                    DebugClient.scan(client)


if __name__ == "__main__":
    unittest.main()
