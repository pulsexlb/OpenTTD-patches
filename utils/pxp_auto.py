"""Supervise the launched game's local read-only recorder. No second game client."""
import argparse
import subprocess
import sys
from pathlib import Path

from pxp_capture import add_commands, capture


def authorized(status):
    return (status.get("authorized") is True and status.get("role") == "client"
            and status.get("mode") == "game")


def capture_args(directory, port):
    # Share incident thresholds, output location and bounds with manual capture.
    parser = argparse.ArgumentParser()
    add_commands(parser.add_subparsers(), Path(directory))
    args = parser.parse_args(["capture", "--interval-ms", "500"])
    args.port = port
    return args


def monitor(process, key, port, directory, connect):
    """A fresh socket and capture directory for each grant or restart."""
    args = capture_args(directory, port)
    finished = None
    last_session = None
    attempts = 0
    print("Waiting for debug_access in the launched client.", flush=True)
    while process.poll() is None:
        active = False
        try:
            with connect(key, port, timeout=2) as client:
                status = client.status()
                if (authorized(status) and status.get("pid") == process.pid
                        and process.poll() is None and client.session != finished):
                    active = True
                    if last_session != client.session:
                        attempts = 0
                        last_session = client.session
                    attempts += 1
                    client.timeout = 5
                    capture(client, args, automatic=True)
                    # A normal return means the game left the authorized timeline.
                    finished = client.session
        except (OSError, ValueError, KeyError, BufferError) as exc:
            if active:
                if isinstance(exc, ConnectionError):
                    print("Local API disconnected. Waiting for a new grant.", flush=True)
                else:
                    print("Capture stopped:", type(exc).__name__, file=sys.stderr, flush=True)
                if attempts >= 3 or isinstance(exc, PermissionError):
                    finished = last_session
                    print("Restart the local API to retry.", file=sys.stderr, flush=True)
        try:
            return process.wait(timeout=1)
        except subprocess.TimeoutExpired:
            pass
    return process.returncode
