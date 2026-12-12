#!/usr/bin/env python3
"""Exercise a local Debug Port build with an isolated game, fixture and config."""
from contextlib import contextmanager, ExitStack
from pathlib import Path
import argparse
import os
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "utils"))
from pxp_debug import DebugClient, encode, receive


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@contextmanager
def game(args, key, port):
    work = Path(tempfile.mkdtemp(prefix="debug-port-", dir=args.work)).resolve()
    cfg = work / "game.cfg"
    cfg.write_text("[gui]\nprefer_sprite_font = true\nautosave_interval = 0\nautosave_on_exit = false\n"
                   "[misc]\nlanguage = english.lng\n", encoding="ascii")
    (work / "scripts").mkdir()
    (work / "scripts/game_start.scr").write_text("unpause\n", encoding="ascii")
    env = dict(os.environ, TEMP=str(work), TMP=str(work))
    env.pop("PXP_DEBUG_PORT", None)
    env.pop("PXP_DEBUG_KEY", None)
    if port is not None:
        env["PXP_DEBUG_PORT"] = str(port)
    if key is not None:
        env["PXP_DEBUG_KEY"] = key.hex()
    with (work / "game.log").open("wb") as log:
        proc = subprocess.Popen([str(args.game), "-Q", "-x", "-X", "-v", "null:until_exit",
                                 "-s", "null", "-m", "null", "-d", "net=3,misc=5,driver=4",
                                 "-c", str(cfg), "-g", str(args.save)],
                                env=env, cwd=work, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=log, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        try:
            yield proc, work
        finally:
            if proc.poll() is None:
                proc.terminate()
            proc.wait(timeout=10)
            if key and key.hex().encode() in (work / "game.log").read_bytes():
                raise AssertionError("Key in log")


def wait_client(proc, key, port):
    time.sleep(0.6)
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        assert proc.poll() is None, proc.returncode
        try:
            return DebugClient(key, port)
        except (ConnectionRefusedError, socket.timeout):
            time.sleep(0.05)
    raise TimeoutError("No Debug Port listener")


def expect_close(sock):
    sock.settimeout(2)
    try:
        assert sock.recv(1) == b""
    except ConnectionResetError:
        pass


def exercise(args):
    key = secrets.token_bytes(32)
    port = free_port()
    address = ("127.0.0.1", port)
    with game(args, key, port) as (proc, work):
        print("Isolated run", work, flush=True)
        with wait_client(proc, key, port) as client:
            assert client.request("ping") == "pong"
            assert client.capabilities == {"read_only": True, "topics": ["game.tick", "train.state"]}
            for method, params in [("console", {}), ("subscribe", {"topic": "other", "interval_ms": 50}),
                                   ("subscribe", {"topic": "game.tick", "interval_ms": 0})]:
                try:
                    client.request(method, **params)
                except ValueError as error:
                    assert str(error) == "unsupported_method_or_params"
                else:
                    raise AssertionError(method)
            for body in (encode(dict(v=1, id=1, method="status", params={})),
                         struct.pack("!I", 4097), struct.pack("!I", 1) + b"{"):
                with socket.create_connection(address, 2) as raw:
                    receive(raw, time.monotonic() + 2)
                    raw.sendall(body)
                    expect_close(raw)
            try:
                with DebugClient(secrets.token_bytes(32), port):
                    raise AssertionError("Invalid key accepted")
            except ConnectionError:
                pass
            # Validate a fresh challenge, fragmented request and two coalesced frames.
            import hashlib
            with socket.create_connection(address, 2) as raw:
                hello = receive(raw, time.monotonic() + 2)
                text = f"PXP-Debug/1\n{hello['session']}\n{hello['nonce']}".encode()
                proof = hashlib.blake2b(text, key=key, digest_size=32).hexdigest()
                auth = encode(dict(v=1, id=1, method="auth", params=dict(proof=proof)))
                raw.sendall(auth[:2])
                time.sleep(0.04)
                raw.sendall(auth[2:] + b"".join(encode(dict(v=1, id=i, method="ping", params={})) for i in (2, 3)))
                assert [receive(raw, time.monotonic() + 2)["id"] for _ in range(3)] == [1, 2, 3]
            with socket.create_connection(address, 2) as raw:
                assert receive(raw, time.monotonic() + 2)["nonce"] != hello["nonce"]
                raw.sendall(auth)
                expect_close(raw)
            print("Authentication, versioned framing, read-only allowlist and replay rejection passed", flush=True)
            with ExitStack() as stack:
                for _ in range(3):
                    stack.enter_context(DebugClient(key, port))
                with socket.create_connection(address, 2) as raw:
                    expect_close(raw)
                assert client.request("ping") == "pong"
            client.subscribe(50)
            for _ in range(100):
                sample = client.event(2)
                if sample["data"]["mode"] == "game" and not sample["data"]["paused"]:
                    break
            first = sample["data"]
            assert first["mode"] == "game" and first["role"] == "offline" and first["frame"] is None
            status = client.status()
            assert status["mode"] == "game" and status["pid"] == proc.pid
            assert status["role"] == "offline" and status["authorized"] is False
            second = client.event(2)
            assert second["seq"] == sample["seq"] + 1 and second["data"]["tick"] > first["tick"]
            assert client.unsubscribe()
            time.sleep(0.15)
            assert client.request("ping") == "pong" and not client.events
            print("Four peers, snapshots, subscribe/unsubscribe passed", first["tick"], second["data"]["tick"])
            # Match a player-visible number with a logical VehicleID.
            listing = client.trains()
            assert listing["trains"]
            try:
                client.scan(aligned=True)
            except ValueError as error:
                assert str(error) == "network_game_required"
            else:
                raise AssertionError("Offline game accepted synchronized sampling")
            scanned = client.scan()
            assert {t["vehicle_id"] for t in scanned["trains"]} == {t["vehicle_id"] for t in listing["trains"]}
            assert all({"braking", "braking_check", "pbs", "reservation", "claim", "tail_underground", "stopped"} <= t.keys() for t in scanned["trains"])
            for sample in scanned["trains"]:
                for field in ("head_depot_level", "tail_depot_level"):
                    assert sample[field] is None or type(sample[field]) is int
                if sample["head_depot_level"] is not None:
                    assert sample["depot"] and not sample["underground"]
            train = listing["trains"][0]
            number = dict(company=train["company"], unit=train["unit"])
            filtered = client.scan(number["company"])["trains"]
            assert filtered and all(t["company"] == number["company"] for t in filtered)
            print("Fleet scan and company filter passed", len(scanned["trains"]))
            assert number["company"] >= 1
            vehicle = train["vehicle_id"]
            assert all(r["company"] == number["company"] for r in client.trains(number["company"])["trains"])
            for selector in (number, {"vehicle_id": vehicle}):
                row = client.train(**selector)
                assert row["snapshot"] > listing["snapshot"]
                info = row["train"]
                assert info["vehicle_id"] == vehicle
                assert info["x"] == info["x_pos"] // 16 and info["y"] == info["y_pos"] // 16
                assert {"pbs", "braking", "reservation", "braking_check", "head_id", "tail_id"} <= info.keys()
            assert client.train(vehicle_id=4294967295)["reason"] == "train_not_found"
            for name, params in [("train.scan", {"company": 0}), ("train.scan", {"cursor": 1}),
                                 ("train.get", {}), ("train.get", dict(vehicle_id=vehicle, **number)),
                                 ("train.get", {"company": 0, "unit": 1}), ("train.list", {"snapshot": 123, "cursor": 1})]:
                try:
                    client.request(name, **params)
                except ValueError as error:
                    assert str(error) == ("invalid_cursor" if name == "train.list" else "unsupported_method_or_params")
                else:
                    raise AssertionError(params)
            client.subscribe_train(50, **number)
            previous = 0
            for _ in range(4):
                event = client.event(3)
                assert event["event"] == "train.state" and event["data"]["train"]["vehicle_id"] == vehicle
                assert event["data"]["snapshot"] > previous
                previous = event["data"]["snapshot"]
            assert client.unsubscribe()
            print("Fleet, ID/number selection, fresh snapshots and train.state passed", len(listing["trains"]))
            with DebugClient(key, port) as other:
                assert other.session == client.session
    for with_port, bad_key in ((False, key), (True, None), (True, b"bad")):
        with game(args, bad_key, port if with_port else None) as (proc, work):
            time.sleep(1.5)
            assert proc.poll() is None
            with socket.socket() as sock:
                sock.settimeout(1)
                assert sock.connect_ex(address) != 0
    print("Default off, missing and malformed key passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("game", type=Path)
    parser.add_argument("save", type=Path)
    parser.add_argument("--work", type=Path, default=Path.cwd())
    args = parser.parse_args()
    args.game = args.game.resolve(strict=True)
    args.save = args.save.resolve(strict=True)
    exercise(args)
