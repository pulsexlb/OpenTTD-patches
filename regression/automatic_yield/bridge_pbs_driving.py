"""Run native bridge PBS driving and reload tests using an instrumented OpenTTD."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess

CASES = (
    ("alternating", "x", 8),
    ("alternating", "y", 19),
    ("contended", "x", 19),
    ("batch", "x", 8),
    ("chain", "y", 8),
)
STATES = ("idle", "orphan-first", "orphan-last", "live", "live-one-end",
          "approach-first", "approach-last", "attached-first", "attached-last")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--case", choices=[f"{mode}-{axis}" for mode, axis, _ in CASES])
    parser.add_argument("--audit-suffix", action="store_true",
                        help="audit natural live, withdrawal and reload states without injecting reservations")
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    config = Path(__file__).with_name("regression.cfg").resolve()

    def case_run(case):
        mode, axis, length = case
        case_dir = output / f"{mode}-{axis}"
        case_dir.mkdir(exist_ok=True)
        case_config = case_dir / "case.cfg"
        case_config.write_bytes(config.read_bytes())
        env = {key: value for key, value in os.environ.items() if not key.startswith("PXP_")}
        env.update(PXP_BRIDGE_PBS=mode, PXP_BRIDGE_AXIS=axis, PXP_BRIDGE_LENGTH=str(length),
                   PXP_DEMO_OUTPUT=str(case_dir))
        if args.audit_suffix:
            env["PXP_BRIDGE_AUDIT"] = "1"
        options = [driver, "-v", "null:until_exit", "-s", "null", "-m", "null",
                   "-x", "-X", "-c", case_config]

        def run(name, *arguments, expected):
            log = case_dir / f"{name}.log"
            with log.open("wb") as stream:
                result = subprocess.run([*options, *arguments], env=env, cwd=driver.parent,
                                        stdout=stream, stderr=stream, timeout=150,
                                        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            evidence = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
                        if line.startswith(("BRIDGE", "ENTER", "CONTENTION", "RELOAD", "RETRY", "AUDIT", "ORPHAN", "PASS", "FAIL", "ERROR"))]
            return {"case": f"{mode}-{axis}", "run": name, "exit_code": result.returncode,
                    "passed": result.returncode == 0 and any(line.startswith(expected) for line in evidence),
                    "events": evidence}

        rows = [run("traffic", "-e", expected="PASS traffic")]
        for state in (("audit-approach", "audit-live", "audit-tail") if args.audit_suffix else STATES):
            save = case_dir / f"{state}.sav"
            if not save.is_file():
                rows.append({"case": f"{mode}-{axis}", "run": state, "passed": False, "events": ["missing scenario"]})
                continue
            env["PXP_BRIDGE_RELOAD"] = state
            rows.append(run(state, "-g", save, expected="PASS reload"))
        return rows

    cases = [case for case in CASES if not args.case or args.case == f"{case[0]}-{case[1]}"]
    if args.audit_suffix:
        cases = [case for case in cases if case[0] in {"contended", "chain"}]
        if not cases:
            parser.error("--audit-suffix needs the contended-x or chain-y layout")
    with ThreadPoolExecutor(1 if args.audit_suffix else 4) as pool:
        results = [item for group in pool.map(case_run, cases) for item in group]
    destination = output / "results.json"
    destination.write_text(json.dumps(results, indent=2), encoding="utf-8")
    for row in results:
        print(row["case"], row["run"], "PASS" if row["passed"] else "FAIL", *row["events"], sep=" | ")
    print(f"{sum(item['passed'] for item in results)} of {len(results)} runs")
    return not all(item["passed"] for item in results)


if __name__ == "__main__":
    raise SystemExit(main())
