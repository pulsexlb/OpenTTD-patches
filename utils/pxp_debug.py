#!/usr/bin/env python3
"""Read-only PXP Debug Port v1 client (Python 3.9+, standard library only)."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import sys
import time
from collections import deque


def encode(message):
    data = json.dumps(message, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    if not 0 < len(data) <= 4096:
        raise ValueError("Debug message exceeds 4096 bytes")
    return struct.pack("!I", len(data)) + data


def receive(sock, deadline):
    def read(size):
        data = bytearray()
        while len(data) < size:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Debug Port response timed out")
            sock.settimeout(remaining)
            part = sock.recv(size - len(data))
            if not part:
                raise ConnectionError("Debug Port closed the connection (check key and client limit)")
            data.extend(part)
        return data

    length, = struct.unpack("!I", read(4))
    if not 0 < length <= 4096:
        raise ValueError("Invalid message length")
    msg = json.loads(read(length).decode("utf-8"))
    if not isinstance(msg, dict) or msg.get("v") != 1:
        raise ValueError("Unsupported Debug Port version")
    return msg


class DebugClient:
    """One authenticated connection. Consume requests and events from one thread."""

    def __init__(self, key, port=3980, timeout=5):
        if len(key) != 32:
            raise ValueError("Expected 32 key bytes")
        self.timeout = timeout
        self.request_id = 0
        self.events = deque(maxlen=64)
        self.sock = socket.create_connection(("127.0.0.1", port), timeout)
        try:
            hello = receive(self.sock, time.monotonic() + timeout)
            if hello.get("event") != "hello":
                raise ValueError("Missing challenge")
            self.session = hello["session"]
            nonce = hello["nonce"]
            for value in (self.session, nonce):
                if len(value) != 64 or any(c not in "0123456789abcdef" for c in value):
                    raise ValueError("Invalid server challenge")
            message = f"PXP-Debug/1\n{self.session}\n{nonce}".encode("ascii")
            proof = hashlib.blake2b(message, key=key, digest_size=32).hexdigest()
            self.capabilities = self.request("auth", proof=proof)
        except BaseException:
            self.close()
            raise

    def _read(self, deadline):
        msg = receive(self.sock, deadline)
        if msg.get("session") != self.session:
            raise ValueError("Session changed")
        return msg

    def request(self, method, **params):
        self.request_id += 1
        self.sock.settimeout(self.timeout)
        self.sock.sendall(encode(dict(v=1, id=self.request_id, method=method, params=params)))
        deadline = time.monotonic() + self.timeout
        while True:
            msg = self._read(deadline)
            if "event" in msg:
                if len(self.events) == self.events.maxlen:
                    raise BufferError("Consume pending events before sending more requests")
                self.events.append(msg)
                continue
            if msg.get("id") != self.request_id:
                raise ValueError("Unexpected reply ID")
            if "error" in msg:
                raise ValueError(msg["error"])
            return msg["result"]

    def status(self):
        return self.request("status")

    def subscribe(self, interval_ms=250):
        return self.request("subscribe", topic="game.tick", interval_ms=interval_ms)

    def train(self, **selector):
        return self.request("train.get", **selector)

    def trains(self, company=None):
        """Return all pages from one snapshot. Do not interleave another enumeration."""
        params = {} if company is None else {"company": company}
        page = self.request("train.list", **params)
        result = dict(page)
        rows = result["trains"]
        while page["next"] is not None:
            cursor = page["next"]
            page = self.request("train.list", snapshot=result["snapshot"], cursor=cursor)
            if page["snapshot"] != result["snapshot"] or (page["next"] is not None and page["next"] <= cursor):
                raise ValueError("Invalid train list cursor")
            rows.extend(page["trains"])
        del result["next"]
        return result

    def scan(self, company=None, *, aligned=False):
        """Consume one train.scan reply stream. Never merge different frames."""
        params = {} if company is None else {"company": company}
        data = self.request("train.sync" if aligned else "train.scan", **params)
        cursor = data.pop("next")
        while cursor is not None:
            msg = self._read(time.monotonic() + self.timeout)
            if msg.get("id") != self.request_id or "result" not in msg:
                raise ValueError("Unexpected scan reply")
            page = msg["result"]
            if any(page[k] != data[k] for k in ("snapshot", "tick", "frame", "role", "mode", "paused")):
                raise ValueError("Mixed train snapshots")
            if page["next"] is not None and page["next"] <= cursor:
                raise ValueError("Invalid train scan cursor")
            data["trains"].extend(page["trains"])
            cursor = page["next"]
        return data

    def subscribe_train(self, interval_ms=250, **selector):
        return self.request("subscribe", topic="train.state", interval_ms=interval_ms, **selector)

    def unsubscribe(self):
        result = self.request("unsubscribe")
        self.events.clear()
        return result

    def event(self, timeout=65):
        if self.events:
            return self.events.popleft()
        msg = self._read(time.monotonic() + timeout)
        if "event" not in msg:
            raise ValueError("Unexpected response")
        return msg

    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


def read_key(path, create):
    env = os.environ.get("PXP_DEBUG_KEY")
    if env is None:
        if create:
            path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
            try:
                fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
            except FileExistsError:
                pass
            else:
                with os.fdopen(fd, "w", encoding="ascii") as f:
                    f.write(secrets.token_hex(32))
        if os.name != "nt" and path.stat().st_mode & 0o077:
            raise PermissionError("Key must not be accessible by group or others")
        env = path.read_text(encoding="ascii").strip()
    key = bytes.fromhex(env)
    if len(key) != 32:
        raise ValueError("Expected 64 hexadecimal digits")
    return key


def main():
    directory = Path(os.environ.get("LOCALAPPDATA", Path.home() / ".config")) / "PXP"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=3980)
    parser.add_argument("--key-file", type=Path, default=directory / "debug.key")
    sub = parser.add_subparsers(dest="command", required=True)
    start = sub.add_parser("launch", help="start a debug-enabled game with a private key")
    start.add_argument("--auto", action="store_true", help="monitor the launched client after debug_access")
    start.add_argument("game", type=Path)
    start.add_argument("args", nargs=argparse.REMAINDER)
    sub.add_parser("status")
    sub.add_parser("ping")
    watch = sub.add_parser("watch")
    watch.add_argument("--interval-ms", type=int, default=250)
    watch.add_argument("--count", type=int, default=0, help="0 streams until Ctrl+C")
    trains = sub.add_parser("trains", help="enumerate a single fleet snapshot")
    trains.add_argument("--company", type=int)
    for name in ("train", "watch-train"):
        command = sub.add_parser(name)
        group = command.add_mutually_exclusive_group(required=True)
        group.add_argument("--vehicle-id", type=int)
        group.add_argument("--company", type=int)
        command.add_argument("--unit", type=int)
        if name == "watch-train":
            command.add_argument("--interval-ms", type=int, default=250)
            command.add_argument("--count", type=int, default=0)
    from pxp_capture import add_commands, capture, history
    from pxp_analyze import add_command, run_analysis
    from pxp_sync import add_commands as add_sync, compare_command, record_command
    add_sync(sub, directory)
    add_commands(sub, directory)
    add_command(sub, directory)
    args = parser.parse_args()
    if args.command == "compare":
        return compare_command(args)
    if args.command == "analyze":
        return run_analysis(args)
    if args.command == "history":
        return history(args)
    if args.command == "capture":
        if args.unit is not None and args.company is None:
            parser.error("--unit requires --company")
        if args.vehicle_id is not None and args.company is not None:
            parser.error("choose a vehicle ID or a company")
    if args.command in ("train", "watch-train"):
        if (args.company is None) != (args.unit is None):
            parser.error("specify --vehicle-id or both --company and --unit")
        selector = {"company": args.company, "unit": args.unit} if args.company is not None else {"vehicle_id": args.vehicle_id}
    if not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    key = read_key(args.key_file, args.command == "launch")
    if args.command == "sync":
        return record_command(args, key, DebugClient)
    if args.command == "launch":
        program = args.game.resolve(strict=True)
        env = dict(os.environ, PXP_DEBUG_PORT=str(args.port), PXP_DEBUG_KEY=key.hex())
        cmd = [str(program), *args.args]
        if args.auto:
            from pxp_auto import monitor
            process = subprocess.Popen(cmd, cwd=program.parent, env=env)
            return monitor(process, key, args.port, directory, DebugClient)
        return subprocess.call(cmd, cwd=program.parent, env=env)
    with DebugClient(key, args.port) as client:
        if args.command == "capture":
            return capture(client, args)
        if args.command in ("watch", "watch-train"):
            if args.count < 0:
                parser.error("count must be nonnegative")
            if args.command == "watch-train":
                client.subscribe_train(args.interval_ms, **selector)
            else:
                client.subscribe(args.interval_ms)
            count = 0
            while not args.count or count < args.count:
                print(json.dumps(client.event()), flush=True)
                count += 1
            client.unsubscribe()
        elif args.command in ("train", "trains"):
            data = client.train(**selector) if args.command == "train" else client.trains(args.company)
            print(json.dumps({"session": client.session, "result": data}))
        else:
            print(json.dumps({"session": client.session, "result": client.request(args.command)}))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, BufferError) as error:
        sys.exit(f"Debug Port: {error}")
