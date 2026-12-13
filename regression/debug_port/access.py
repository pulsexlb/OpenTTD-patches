#!/usr/bin/env python3
"""Exercise Debug authorization on isolated local games via their normal console scripts."""
from pathlib import Path
import argparse
import hashlib
import os
import re
import secrets
import socket
import subprocess
import sys
import tempfile
import time

from smoke import free_port, DebugClient


def run(game, save, work):
    base = Path(tempfile.mkdtemp(dir=work, prefix="debug-access-")).resolve()
    print("Isolated run", base, flush=True)
    server, client = base / "server", base / "client"
    for folder in (server, client):
        (folder / "scripts").mkdir(parents=True)
    ports = set()
    while len(ports) < 3:
        ports.add(free_port())
    game_port, host_port, port = ports
    original = hashlib.sha256(save.read_bytes()).digest()
    key = secrets.token_bytes(32)
    password, replacement, wrong = [secrets.token_hex(20) for _ in range(3)]
    processes, logs, sockets = [], [], []
    sequence = 0

    def launch(folder, debug_port, args):
        cfg = folder / "game.cfg"
        cfg.write_text("[gui]\nprefer_sprite_font = true\nautosave_interval = 0\nautosave_on_exit = false\n"
                       "autosave_on_network_disconnect = false\n[misc]\nlanguage = english.lng\n"
                       f"[network]\nserver_name = Debug Access QA\nclient_name = Access {folder.name}\n"
                       f"server_game_type = local\nserver_port = {game_port}\nmin_active_clients = 0\n"
                       "pause_on_join = false\nmax_join_time = 32000\nmax_lag_time = 12000\n")
        env = dict(os.environ, TEMP=str(folder), TMP=str(folder), PXP_DEBUG_PORT=str(debug_port), PXP_DEBUG_KEY=key.hex())
        log = (folder / "runtime.log").open("wb")
        logs.append(log)
        proc = subprocess.Popen([str(game), "-x", "-X", "-Q", "-s", "null", "-m", "null",
                                 "-d", "net=3,console=8", "-c", str(cfg), *args],
                                cwd=folder, env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        processes.append(proc)
        return proc

    def wait(predicate, label, seconds=12):
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            for proc in processes:
                assert proc.poll() is None, (label, proc.returncode)
            result = predicate()
            if result:
                return result
            time.sleep(0.04)
        raise AssertionError("Timed out: " + label)

    def script(folder, text):
        temp = folder / "scripts" / "day.tmp"
        temp.write_text(text, encoding="ascii")
        temp.replace(folder / "scripts" / "on_newday.scr")

    def cmd(folder, command):
        nonlocal sequence
        sequence += 1
        path = folder / f"cmd-{sequence}.log"
        script(folder, f"script\nscript {path.name}\n{command}\nscript\nscript replies.log\n")
        wait(lambda: path.exists() and b"Console log file closed" in path.read_bytes(), f"command {sequence}")
        script(folder, "script\nscript replies.log\n")
        return path.read_text(encoding="utf8", errors="replace")

    def connect(debug_port):
        try:
            api = DebugClient(key, debug_port, timeout=1)
            sockets.append(api)
            return api
        except (ConnectionRefusedError, socket.timeout):
            return None

    def closed():
        with socket.socket() as sock:
            sock.settimeout(0.07)
            try:
                return sock.connect_ex(("127.0.0.1", port)) != 0
            except socket.timeout:
                return True

    def revoked(api):
        time.sleep(0.3)
        try:
            api.status()
        except (OSError, ConnectionError):
            pass
        else:
            raise AssertionError("Old session still active")
        assert closed()
        assert host.status()["role"] == "server"

    def grant(secret):
        assert "Debug access requested" in cmd(client, "debug_access " + secret)
        api = wait(lambda: connect(port), "grant")
        assert api.status()["role"] == "client"
        assert len(api.scan()["trains"]) > 0
        return api

    try:
        (server / "scripts" / "game_start.scr").write_text("unpause\n")
        launch(server, host_port, [f"-D127.0.0.1:{game_port}", "-g", str(save)])
        host = wait(lambda: connect(host_port), "server startup", 25)
        wait(lambda: host.status()["role"] == "server", "game")
        launch(client, port, ["-v", "null:until_exit", "-n", f"127.0.0.1:{game_port}#255"])
        # The first day can occur while the client is catching up.
        script(client, "script\nscript ready.log\ndebug_status\nscript\nscript replies.log\n")
        wait(lambda: (client / "ready.log").exists() and b"Debug access inactive" in
             (client / "ready.log").read_bytes(), "client join", 28)
        assert closed()
        cmd(client, "debug_access " + wrong)
        msg = cmd(server, "debug_status")
        assert "Debug access off" in msg and closed()
        assert "Debug access enabled" in cmd(server, "settings_debug " + password)
        cmd(client, "debug_access " + wrong)
        assert "Authorized clients: 0" in cmd(server, "debug_clients") and closed()
        print("PASS default off and wrong password", flush=True)
        first = grant(password)
        ids = re.findall(r"Debug client #([0-9]+)", cmd(server, "debug_clients"))
        assert len(ids) == 1
        cmd(client, "debug_status")
        cmd(client, "debug_logout")
        revoked(first)
        second = grant(password)
        assert first.session != second.session
        assert "Debug access revoked for client" in cmd(server, "debug_kick " + ids[0])
        revoked(second)
        cmd(client, "debug_access " + password)
        assert "Authorized clients: 0" in cmd(server, "debug_clients") and closed()
        print("PASS logout, re-authentication, kick and session block", flush=True)
        cmd(server, "settings_debug " + replacement)
        cmd(client, "debug_access " + password)
        assert "Authorized clients: 0" in cmd(server, "debug_clients") and closed()
        third = grant(replacement)
        cmd(server, "settings_debug " + password)
        revoked(third)
        fourth = grant(password)
        cmd(server, "settings_debug off")
        revoked(fourth)
        assert "Debug access off" in cmd(server, "debug_status")
        print("PASS password rotation, old password rejection, service shutdown", flush=True)
        replies = (client / "replies.log").read_text(encoding="utf8", errors="replace")
        for expected in ("disabled on server", "denied", "granted (read-only)", "Debug server frame=",
                         "logged out", "revoked"):
            assert expected in replies, expected
        assert all(p.poll() is None for p in processes)
    finally:
        for api in sockets:
            api.close()
        for proc in reversed(processes):
            if proc.poll() is None:
                proc.terminate()
            proc.wait(timeout=10)
        for log in logs:
            log.close()
        for folder in (server, client):
            script(folder, "")
        assert hashlib.sha256(save.read_bytes()).digest() == original
        for path in base.rglob("*"):
            if path.is_file() and path.suffix in (".log", ".cfg", ".scr"):
                contents = path.read_bytes()
                for text in (password, replacement, wrong, key.hex()):
                    assert text.encode() not in contents, f"Unexpected credential in {path.name}"
    print("PASS read-only API lifecycle, console redaction and unchanged fixture")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("game", type=Path)
    parser.add_argument("save", type=Path)
    parser.add_argument("--work", type=Path, default=Path.cwd())
    args = parser.parse_args()
    run(args.game.resolve(strict=True), args.save.resolve(strict=True), args.work.resolve())
