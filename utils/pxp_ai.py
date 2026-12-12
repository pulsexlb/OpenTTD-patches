#!/usr/bin/env python3
"""Read-only PXP MCP adapter over stdio. No HTTP server or external AI requests."""
import argparse
import json
import os
from pathlib import Path
import sys
import time

from pxp_analyze import analyze_event
from pxp_auto import authorized
from pxp_capture import read_incident, retained_ids
from pxp_debug import DebugClient, read_key


def integer(low=0, high=0xffffffff):
    return {"type": "integer", "minimum": low, "maximum": high}


def tool(description, properties, **extra):
    return {"description": description, "annotations": {"readOnlyHint": True, "openWorldHint": False},
            "inputSchema": {"type": "object", "properties": properties, "additionalProperties": False, **extra}}


COMPANY = integer(1, 255)
TOOLS = {
    "pxp_status": tool("Current authorized multiplayer client and local automatic recording status.", {}),
    "pxp_train": tool("Live train, speed limits, braking and PBS. Supply vehicle_id OR company and unit.",
                      {"vehicle_id": integer(), "company": COMPANY, "unit": integer()},
                      oneOf=[{"required": ["vehicle_id"]}, {"required": ["company", "unit"]}]),
    "pxp_fleet": tool("Live fleet page. Each call gets a new snapshot. Company numbers start at 1.",
                      {"company": COMPANY, "offset": integer(), "limit": integer(1, 50)}),
    "pxp_incidents": tool("Retained incidents and up to four pending previews for the current grant. Findings are provisional.",
                          {"limit": integer(1, 20), "company": COMPANY, "unit": integer(), "vehicle_id": integer()}),
    "pxp_incident": tool("Evidence and up to eight samples from one incident in the current recording.",
                         {"id": integer(1), "offset": integer()}, required=["id"]),
}


def valid(name, args):
    if not isinstance(args, dict):
        return False
    schema = TOOLS[name]["inputSchema"]
    for key, value in args.items():
        spec = schema["properties"].get(key)
        if not spec or type(value) is not int or not spec["minimum"] <= value <= spec["maximum"]:
            return False
    if name == "pxp_train":
        return set(args) in ({"vehicle_id"}, {"company", "unit"})
    return all(key in args for key in schema.get("required", []))


def recording(directory, session):
    # DebugClient validates the server session as 64 lowercase hex digits.
    candidates = (directory / "captures").glob(f"capture-auto-{session}-*/status.json")
    path = max(candidates, key=lambda p: p.stat().st_mtime_ns, default=None)
    if path is None:
        return None, {"state": "not_recording"}
    # Windows may briefly deny opens while the client replaces its status file.
    for attempt in range(5):
        try:
            info = json.loads(path.read_text(encoding="utf-8"))
            break
        except PermissionError:
            if attempt == 4:
                raise
            time.sleep(0.02)
    if info["session"] != session:
        raise ValueError("Wrong recording session")
    return path.parent, info


def event_at(run, info, number):
    event = read_incident(run, info, number)
    if event and event["role"] != "client":
        raise ValueError("Wrong incident identity")
    return event


def page(data, key, offset, limit):
    rows = data[key]
    return {**data, key: rows[offset:offset + limit], "total": len(rows),
            "next": offset + limit if offset + limit < len(rows) else None}


def query(client, directory, name, args):
    status = client.status()
    if not authorized(status):
        raise PermissionError("Debug grant required")
    if name == "pxp_train":
        result = client.train(**args)
    elif name == "pxp_fleet":
        result = page(client.trains(args.get("company")), "trains", args.get("offset", 0), args.get("limit", 20))
    else:
        run, info = recording(directory, client.session)
        summary = {k: v for k, v in info.items() if k not in ("slots", "session")}
        if name == "pxp_status":
            result = {"game": {k: status[k] for k in ("frame", "tick", "role", "mode", "paused", "age_ms")},
                      "capture": summary}
        elif name == "pxp_incidents":
            found = []
            for number in retained_ids(info) if run else ():
                event = event_at(run, info, number)
                if event is None:
                    continue
                if any(event[k] != args[k] for k in ("company", "unit", "vehicle_id") if k in args):
                    continue
                analysis = analyze_event(event)
                found.append({k: analysis[k] for k in ("id", "company", "unit", "vehicle_id", "trigger_frame",
                              "trigger_tick", "state", "peak_speed", "min_speed", "drop_percent", "code", "finding")})
                if len(found) == args.get("limit", 10):
                    break
            result = {"capture": summary, "incidents": found}
        elif name == "pxp_incident":
            event = event_at(run, info, args["id"]) if run and args["id"] <= info["events"] else None
            if event is None:
                return {"found": False, "pending": info.get("pending", 0)}
            result = page({"found": True, "analysis": analyze_event(event), "samples": event["samples"]},
                          "samples", args.get("offset", 0), 8)
        else:
            raise ValueError("Unsupported tool")
    # Never deliver a cached report after the socket has been revoked.
    if not authorized(client.status()):
        raise PermissionError("Debug grant ended")
    return result


def error(req_id, code, message):
    return {"jsonrpc": "2.0", "id": req_id, "error": {"code": code, "message": message}}


class Adapter:
    def __init__(self, connect, directory):
        self.connect = connect
        self.directory = directory
        self.phase = "new"

    def handle(self, req):
        if not isinstance(req, dict) or req.get("jsonrpc") != "2.0" or not isinstance(req.get("method"), str):
            return error(None, -32600, "Invalid request")
        method = req["method"]
        if "id" not in req:
            if method == "notifications/initialized" and self.phase == "initializing":
                self.phase = "ready"
            return None
        ident = req["id"]
        if type(ident) not in (int, str):
            return error(None, -32600, "Invalid request id")
        params = req.get("params", {})
        if not isinstance(params, dict):
            return error(ident, -32602, "Invalid parameters")
        if method == "initialize" and self.phase == "new":
            self.phase = "initializing"
            result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
                      "serverInfo": {"name": "pxp-debug", "version": "1.0"}}
        elif method == "ping":
            result = {}
        elif self.phase != "ready":
            return error(ident, -32002, "Initialize first")
        elif method == "tools/list":
            result = {"tools": [dict(name=k, **v) for k, v in TOOLS.items()]}
        elif method == "tools/call":
            name, args = params.get("name"), params.get("arguments", {})
            if not isinstance(name, str) or name not in TOOLS or not valid(name, args):
                return error(ident, -32602, "Invalid tool or arguments")
            try:
                with self.connect() as client:
                    data = query(client, self.directory, name, args)
                message = json.dumps(data, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
                result = {"content": [{"type": "text", "text": message}], "isError": False}
            except (OSError, ValueError, TypeError, KeyError, BufferError, IndexError):
                result = {"content": [{"type": "text", "text": "No live authorized PXP data. Check debug_access, "
                           "the local API and the capture status."}], "isError": True}
        else:
            return error(ident, -32601, "Method not found")
        return {"jsonrpc": "2.0", "id": ident, "result": result}


def serve(adapter, source, output):
    while True:
        line = source.readline(65537)
        if not line:
            return
        if len(line) > 65536:
            while line and not line.endswith(b"\n"):
                line = source.readline(65537)
            reply = error(None, -32600, "Request too large")
        else:
            try:
                reply = adapter.handle(json.loads(line.decode("utf-8")))
            except (ValueError, RecursionError):
                reply = error(None, -32700, "Parse error")
        if reply is not None:
            output.write((json.dumps(reply, separators=(",", ":")) + "\n").encode("utf-8"))
            output.flush()


if __name__ == "__main__":
    directory = Path(os.environ.get("LOCALAPPDATA", Path.home() / ".config")) / "PXP"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", action="store_true", help="print a local MCP host configuration")
    parser.add_argument("--check", action="store_true", help="test live access and print a status summary")
    parser.add_argument("--key-file", type=Path, default=directory / "debug.key")
    parser.add_argument("--port", type=int, default=3980)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    if args.config:
        command = ["-B", str(Path(__file__).resolve()), "--port", str(args.port)]
        if args.key_file != directory / "debug.key":
            command.extend(["--key-file", str(args.key_file.resolve())])
        print(json.dumps({"mcpServers": {"pxp-debug": {"command": sys.executable, "args": command}}}, indent=2))
        sys.exit(0)
    adapter = Adapter(lambda: DebugClient(read_key(args.key_file, False), args.port), directory)
    if args.check:
        adapter.handle({"jsonrpc": "2.0", "id": 1, "method": "initialize"})
        adapter.handle({"jsonrpc": "2.0", "method": "notifications/initialized"})
        reply = adapter.handle({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                                "params": {"name": "pxp_status"}})["result"]
        print(reply["content"][0]["text"])
        sys.exit(int(reply["isError"]))
    serve(adapter, sys.stdin.buffer, sys.stdout.buffer)
