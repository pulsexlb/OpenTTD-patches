"""Drive the station entrance tests with and without aspect-limited realistic braking.

Pass the native driving-test executable, a self-contained config with working
multi-aspect signals, and a separate results directory. The driver loads game
resources relative to its own directory.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from itertools import product
import json
import os
from pathlib import Path
import re
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", required=True, type=Path)
    parser.add_argument("--config", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    template = args.config.read_text(encoding="utf-8-sig")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)

    def run_case(case):
        expert, layout, occupied, traffic = case
        mode = f"approach-lanes-{layout}-{occupied}-{traffic}"
        folder = output / f"{mode}-{expert}"
        folder.mkdir(exist_ok=True)
        cfg, count = re.subn(r"(?m)^realistic_braking_aspect_limited\s*=.*$",
                             f"realistic_braking_aspect_limited = {expert}", template)
        if count != 1:
            raise ValueError("A single realistic_braking_aspect_limited setting is required")
        config = folder / "case.cfg"
        config.write_text(cfg, encoding="utf-8")
        results = []
        for reload in (False, True):
            env = {k: v for k, v in os.environ.items() if not k.startswith("PXP_")}
            env.update(PXP_STRICT=mode, PXP_DEMO_OUTPUT=str(folder), PXP_EXPECT_ASPECT_LIMITED=str(expert))
            options = ["-e"]
            if reload:
                env["PXP_STRICT_RELOAD"] = "1"
                options = ["-g", folder / "strict-waiting.sav"]
            trace = folder / ("reload-strict.log" if reload else "run.log")
            if trace.exists():
                trace.unlink()
            with (folder / f"{int(reload)}.stderr").open("wb") as err:
                rc = subprocess.run([driver, "-v", "null:until_exit", "-s", "null", "-m", "null",
                                     "-x", "-X", "-c", config, *options], cwd=driver.parent, env=env,
                                    stdout=err, stderr=err, timeout=90,
                                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).returncode
            lines = trace.read_text(encoding="utf-8").splitlines() if trace.exists() else []
            events = [s for s in lines if s.startswith(("WAIT", "PBS", "STRICT PASS"))]
            results.append([*case, reload, rc, events, lines[-1:]])
            if rc or not lines or not lines[-1].startswith("STRICT PASS"):
                break
        return results

    cases = product((0, 1), ("platform", "signals"), ("main", "side"), ("one", "full"))
    with ThreadPoolExecutor(4) as pool:
        rows = [row for case in pool.map(run_case, cases) for row in case]
    (output / "results.json").write_text(json.dumps(rows, indent=1), encoding="utf-8")
    passes = sum(1 for row in rows if not row[5] and row[7] and row[7][0].startswith("STRICT PASS"))
    print(f"{passes} of 32 runs")
    return passes != 32


if __name__ == "__main__":
    raise SystemExit(main())
