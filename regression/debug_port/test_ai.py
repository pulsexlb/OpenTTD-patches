"""PXP auto-capture and AI adapter tests. No external service or real passwords."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "utils"))
from pxp_ai import Adapter, TOOLS, recording, serve
from pxp_auto import capture_args, monitor
from pxp_capture import AutomaticRecorder, capture, read_incident
from test_capture import sample, row


class LocalClient:
    def __init__(self, session="a", **status):
        self.session = session * 64
        self.info = dict(authorized=True, role="client", mode="game", pid=20, paused=False,
                         tick=227324, frame=227324, age_ms=1)
        self.info.update(status)
        self.scan = Mock(side_effect=ConnectionError)
        self.train = Mock(return_value=dict(train=row(86), frame=227101, role="client", mode="game"))
        self.trains = Mock(return_value=sample(20, row(86), row(120, vehicle_id=88)))

    def status(self):
        return self.info

    def __enter__(self):
        return self

    def __exit__(self, *args):
        pass


def sequence():
    # Observations from the reported train, synthetic timestamps/PBS. Not a game replay.
    frames = [(226980, 199), (226981, 198), (227100, 88), (227101, 86),
              (227157, 131), (227236, 171), (227261, 181), (227324, 199)]
    return [sample(t, row(v, 31 if t == 227100 else 100)) for t, v in frames] + [ConnectionError()]


class AITest(unittest.TestCase):
    def test_status_replacement_retries_only_temporary_open_failures(self):
        session = self.client.session
        folder = self.root / "captures" / f"capture-auto-{session}-native"
        folder.mkdir(parents=True)
        (folder / "status.json").touch()
        info = {"session": session, "state": "recording"}
        with patch("pxp_ai.time.sleep"), patch.object(Path, "read_text") as read:
            read.side_effect = [PermissionError(), json.dumps(info)]
            self.assertEqual(recording(self.root, session), (folder, info))
            read.reset_mock()
            read.side_effect = PermissionError()
            with self.assertRaises(PermissionError):
                recording(self.root, session)
            self.assertEqual(read.call_count, 5)
            read.side_effect = [PermissionError(), json.dumps({"session": "b" * 64})]
            with self.assertRaises(ValueError):
                recording(self.root, session)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.client = LocalClient()
        self.connect = Mock(side_effect=lambda: self.client)
        self.ai = Adapter(self.connect, self.root)
        self.request("initialize", {"protocolVersion": "2025-06-18"})
        self.ai.handle({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def request(self, method, params):
        return self.ai.handle({"jsonrpc": "2.0", "id": 7, "method": method, "params": params})

    def call(self, name, **params):
        return self.request("tools/call", {"name": name, "arguments": params})

    def data(self, name, **params):
        result = self.call(name, **params)["result"]
        self.assertFalse(result["isError"], result)
        return json.loads(result["content"][0]["text"])

    def run_clients(self, *clients):
        process = Mock(pid=20, returncode=0)
        process.poll.return_value = None
        process.wait.side_effect = [subprocess.TimeoutExpired("test", 1)] * (len(clients) - 1) + [0]
        with patch("pxp_capture.time.sleep"), contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(monitor(process, b"0" * 32, 3980, self.root, Mock(side_effect=clients)), 0)

    def test_no_capture_until_matching_grant(self):
        denied = [LocalClient(role="offline"), LocalClient(role="server"), LocalClient(authorized=False),
                  LocalClient(mode="menu"), LocalClient(pid=21), LocalClient(authorized=1)]
        self.run_clients(ConnectionRefusedError(), *denied)
        for client in denied:
            client.scan.assert_not_called()
        self.assertFalse((self.root / "captures").exists())

    def test_revoke_regrant_and_history_isolation(self):
        self.client.scan.side_effect = sequence()
        second = LocalClient("b")
        second.scan.side_effect = [sample(40, row(111)), ConnectionError()]
        self.run_clients(self.client, ConnectionRefusedError(), second)
        self.assertEqual(len(list((self.root / "captures").glob("capture-auto-*"))), 2)
        self.assertEqual(self.data("pxp_status")["capture"]["state"], "disconnected")
        event = self.data("pxp_incidents", company=13, unit=142)["incidents"][0]
        self.assertEqual((event["peak_speed"], event["min_speed"], event["drop_percent"]), (199, 86, 56.8))
        self.assertEqual(self.data("pxp_incident", id=1)["samples"][3]["train"]["speed"], 86)
        self.assertEqual(self.data("pxp_incidents", company=2)["incidents"], [])
        self.client.info["authorized"] = False
        for name in ("pxp_status", "pxp_incidents", "pxp_fleet"):
            self.assertTrue(self.call(name)["result"]["isError"])
        self.client = second
        self.assertEqual(self.data("pxp_incidents")["incidents"], [])
        self.assertFalse(self.data("pxp_incident", id=1)["found"])

    def test_status_rechecked_after_read(self):
        self.client.status = Mock(side_effect=[self.client.info, ConnectionError("private detail")])
        response = self.call("pxp_train", company=13, unit=142)
        self.assertTrue(response["result"]["isError"])
        self.assertNotIn("private detail", str(response))
        self.assertNotIn("95196", str(response))

    def test_no_user_supplied_files_or_commands(self):
        for name, args in [("exec", {}), ("pxp_status", {"path": "status.json"}),
                           ("pxp_train", {"vehicle_id": True}), ("pxp_train", {"company": 13}),
                           ("pxp_train", {"vehicle_id": 1, "company": 13}),
                           ("pxp_incident", {"id": "../1"}), ("pxp_fleet", {"limit": 51})]:
            self.assertEqual(self.call(name, **args)["error"]["code"], -32602)
        self.connect.assert_not_called()

    def test_live_tools(self):
        self.assertEqual(self.data("pxp_status")["capture"]["state"], "not_recording")
        self.assertEqual(self.data("pxp_train", vehicle_id=95196)["train"]["unit"], 142)
        self.client.train.assert_called_once_with(vehicle_id=95196)
        fleet = self.data("pxp_fleet", company=13, limit=1)
        self.assertEqual((fleet["total"], fleet["next"], len(fleet["trains"])), (2, 1, 1))
        self.assertEqual(self.data("pxp_fleet", offset=1)["trains"][0]["vehicle_id"], 88)

    def test_automatic_scan_survives_station_burst(self):
        args = capture_args(self.root, 3980)
        args.after = 1
        args.count = 6
        station = [row(199, vehicle_id=i, unit=i) for i in range(1, 151)]
        braking = [dict(t, speed=80) for t in station]
        stopped = [dict(t, speed=0, loading=True) for t in station]
        self.client.scan.side_effect = [sample(1, *station), sample(2, *braking), sample(3, *stopped),
                                        sample(4, row(199)), sample(5, row(86)), sample(6, row(90))]
        with patch("pxp_capture.time.sleep"), contextlib.redirect_stdout(io.StringIO()):
            capture(self.client, args, automatic=True)
        info = self.data("pxp_status")["capture"]
        self.assertEqual((info["events"], info["station_stops"], info["retained"]), (151, 150, 33))
        self.assertEqual(info["last"]["tick"], 6)
        self.assertEqual(self.data("pxp_incident", id=151)["analysis"]["min_speed"], 86)
        self.assertFalse(self.data("pxp_incident", id=1)["found"])
        self.assertEqual(self.data("pxp_incidents", unit=142)["incidents"][0]["id"], 151)
        self.assertEqual(len(list(args.output.glob("*/event-*.json"))), 33)

    def test_manual_capture_keeps_stop_at_limit_and_original_names(self):
        args = capture_args(self.root, 3980)
        args.after = 0
        args.max_events = 1
        self.client.scan.side_effect = [sample(1, row(199)), sample(2, row(86)), sample(3, row(90))]
        with patch("pxp_capture.time.sleep"), contextlib.redirect_stdout(io.StringIO()):
            capture(self.client, args)
        run = next(args.output.glob("capture-*"))
        info = json.loads((run / "status.json").read_text())
        self.assertEqual((info["state"], info["events"], self.client.scan.call_count), ("event_limit", 1, 2))
        self.assertNotIn("slots", info)
        self.assertEqual(read_incident(run, info, 1)["min_speed"], 86)
        self.assertEqual(self.data("pxp_status")["capture"]["state"], "not_recording")

    def test_disconnect_burst_preserves_completed_windows(self):
        args = capture_args(self.root, 3980)
        args.after = 1
        args.max_events = 8
        rec = AutomaticRecorder(self.root, self.client.session, args)
        def trains(tick, speed, count):
            rec.feed(sample(tick, *(row(speed, vehicle_id=i) for i in range(count))))
        trains(1, 199, 8)
        trains(2, 86, 8)
        trains(3, 89, 8)
        trains(4, 199, 20)
        trains(5, 86, 20)
        with contextlib.redirect_stdout(io.StringIO()):
            rec.finish("disconnected")
        status = json.loads((self.root / "status.json").read_text())
        self.assertEqual((status["retained"], status["partial_retained"], status["pending"]), (8, 2, 0))
        finished = [read_incident(self.root, status, int(n)) for n in status["slots"]]
        self.assertEqual(sum(e["state"] == "complete" for e in finished), 6)
        self.assertEqual(sorted(e["id"] for e in finished if e["state"] == "disconnected"), [27, 28])

    def test_partial_station_stops_cannot_replace_sparse_complete_evidence(self):
        args = capture_args(self.root, 3980)
        args.max_events = 8
        args.after = 1
        rec = AutomaticRecorder(self.root, self.client.session, args)
        for tick, speed in enumerate((199, 86, 0), 1):
            rec.feed(sample(tick, *(row(speed, vehicle_id=i, loading=tick == 3) for i in range(2))))
        args.after = 48
        for tick, speed in enumerate((199, 86, 0), 4):
            rec.feed(sample(tick, *(row(speed, vehicle_id=i, loading=tick == 6) for i in range(10))))
        with contextlib.redirect_stdout(io.StringIO()):
            rec.finish("disconnected")
        status = json.loads((self.root / "status.json").read_text())
        self.assertEqual((status["retained"], status["partial_retained"]), (2, 0))
        self.assertEqual(read_incident(self.root, status, 1)["state"], "complete")

    def test_slot_reuse_never_returns_another_event_by_old_id(self):
        args = capture_args(self.root, 3980)
        args.after = 0
        args.max_events = 4
        rec = AutomaticRecorder(self.root, self.client.session, args)
        for i in range(1, 8):
            rec.feed(sample(i * 2, row(199, vehicle_id=i)))
            rec.feed(sample(i * 2 + 1, row(86, vehicle_id=i)))
            rec.status("recording")
            info = json.loads((self.root / "status.json").read_text())
            if i == 1:
                first = info
        self.assertIsNone(read_incident(self.root, first, 1))
        self.assertIsNone(read_incident(self.root, info, 2))
        self.assertEqual(read_incident(self.root, info, 7)["vehicle_id"], 7)
        self.assertEqual(len(list(self.root.glob("event-*.json"))), 4)

    def test_live_preview_is_bounded_and_ids_over_512_work(self):
        args = capture_args(self.root, 3980)
        args.output.mkdir()
        run = args.output / ("capture-auto-" + self.client.session + "-fixture")
        run.mkdir()
        rec = AutomaticRecorder(run, self.client.session, args)
        rec.total = 512
        rec.feed(sample(1, *(row(199, vehicle_id=i) for i in range(12))))
        rec.feed(sample(2, *(row(86, vehicle_id=i) for i in range(12))))
        rec.status("recording")
        info = self.data("pxp_status")["capture"]
        self.assertEqual((info["pending"], info["retained"]), (12, 0))
        self.assertEqual(len(self.data("pxp_incidents")["incidents"]), 4)
        self.assertEqual(self.data("pxp_incident", id=524)["analysis"]["vehicle_id"], 11)

    def test_normal_capture_return_does_not_reopen_same_grant(self):
        second = LocalClient("b")
        with patch("pxp_auto.capture", return_value=0) as recorder:
            self.run_clients(self.client, self.client, second)
            self.assertEqual(recorder.call_count, 2)
            self.assertEqual(recorder.call_args.kwargs, {"automatic": True})

    def test_stdio_lifecycle_and_bounds(self):
        raw = io.BytesIO(b"{" + b"x"*70000 + b"\n{\n")
        raw.seek(0, 2)
        for method in ("tools/list", "initialize", "notifications/initialized", "tools/list", "tools/call"):
            req = {"jsonrpc": "2.0", "method": method}
            if method == "tools/call":
                req["params"] = {"name": "pxp_status"}
            if not method.startswith("notifications/"):
                req["id"] = "x"
            raw.write(json.dumps(req).encode() + b"\n")
        raw.seek(0)
        out = io.BytesIO()
        serve(Adapter(self.connect, self.root), raw, out)
        replies = [json.loads(line) for line in out.getvalue().splitlines()]
        self.assertEqual([r["error"]["code"] for r in replies[:3]], [-32600, -32700, -32002])
        self.assertEqual(len(replies), 6)
        self.assertEqual(set(t["name"] for t in replies[4]["result"]["tools"]), set(TOOLS))
        self.assertFalse(replies[-1]["result"]["isError"])
        self.assertNotIn(self.client.session, str(replies))


if __name__ == "__main__":
    unittest.main()
