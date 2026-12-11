#!/usr/bin/env python3
"""Run the mpi4py test suite against the stub, one test module per process.

The script runs each mpi4py test module in its own Python process, so a crash or a hang in one
module does not stop the rest. It reads the counts from the summary line that unittest prints at
the end of each run, and writes a log for each module and a ``summary.json`` file.

Counts:
  ran         tests that unittest ran.
  failing     distinct failing tests, counting FAIL and ERROR. A test with several failing
              subtests counts once.
  skipped     tests that unittest skipped.
  thread_exc  exceptions raised in other threads. unittest does not count these, but a test that
              raises one has not passed.
A module that the operating system kills by a signal is reported with the signal name, and a module
that runs past the time limit is reported as a timeout. For both, the script reports the last test
that started.

The exit status is 0 only when every module ran to the end with no failing tests and no thread
exceptions.

mpi4py must already be built against the stub, for example with
``MPICC=<prefix>/bin/mpicc python -m pip install --no-binary mpi4py mpi4py``.

Usage:
  python tools/run_mpi4py.py <mpi4py-source-dir> [--out DIR] [--python EXE] [--timeout SECONDS]
                             [--select REGEX] [--mpiexec EXE] [--markdown FILE]
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import signal
import subprocess
import sys

COUNTS = ("ran", "failing", "skipped", "thread_exc")


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("source", type=pathlib.Path,
                   help="mpi4py source directory, the one that contains test/main.py")
    p.add_argument("--out", type=pathlib.Path, default=pathlib.Path("mpi4py-results"),
                   help="directory for the logs and summary.json (default: mpi4py-results)")
    p.add_argument("--python", default=sys.executable,
                   help="Python interpreter that has mpi4py installed (default: this one)")
    p.add_argument("--timeout", type=float, default=90.0,
                   help="time limit for each module, in seconds (default: 90)")
    p.add_argument("--select", default="",
                   help="only run modules whose name matches this regular expression")
    p.add_argument("--mpiexec", default=None,
                   help="run each module through this mpiexec with -n 1")
    p.add_argument("--markdown", type=pathlib.Path, default=None,
                   help="also write the results as a Markdown report to this file")
    return p.parse_args()


def run_module(args: argparse.Namespace, module: str) -> dict:
    """Run one test module and return its counts."""
    cmd = [args.python, "test/main.py", "-v", "-i", rf"^{module}\.py$"]
    if args.mpiexec:
        cmd = [args.mpiexec, "-n", "1", *cmd]
    try:
        r = subprocess.run(cmd, cwd=args.source, capture_output=True, text=True,
                           timeout=args.timeout)
        text, status = r.stdout + r.stderr, r.returncode
    except subprocess.TimeoutExpired as e:
        out = e.stdout or b""
        err = e.stderr or b""
        if isinstance(out, bytes):
            out = out.decode(errors="replace")
        if isinstance(err, bytes):
            err = err.decode(errors="replace")
        text, status = out + err, "timeout"
    (args.out / f"{module}.log").write_text(text)

    ran = re.search(r"^Ran (\d+) tests?", text, re.M)
    summary = re.search(r"^(OK|FAILED)(?: \((.*)\))?$", text, re.M)
    fields = {}
    if summary and summary.group(2):
        fields = dict(kv.split("=", 1) for kv in summary.group(2).split(", ") if "=" in kv)
    failing = sorted(set(re.findall(r"^(?:FAIL|ERROR): (\S+) \((\S+?)\)", text, re.M)))

    res = {
        "ran": int(ran.group(1)) if ran else None,
        "failing": len(failing),
        "skipped": int(fields.get("skipped", 0)),
        "thread_exc": len(re.findall(r"^Exception in thread", text, re.M)),
        "exit": status,
    }
    if isinstance(status, int) and status < 0:
        res["crash"] = signal.Signals(-status).name
    if res.get("crash") or status == "timeout":
        started = [line for line in text.splitlines() if " ... " in line]
        res["last_test"] = started[-1].split(" ... ")[0] if started else None
    # Python 3.11 and later print the full test id in the parentheses; older versions print only
    # the module and class.
    res["failing_tests"] = sorted({cls if cls.endswith(f".{test}") else f"{cls}.{test}"
                                   for test, cls in failing})
    return res


def module_passed(res: dict) -> bool:
    return res["exit"] == 0 and res["failing"] == 0 and res["thread_exc"] == 0


def markdown_report(results: dict, totals: dict) -> str:
    """Return the results as Markdown: totals first, then one row for each module that fails."""
    passed = sum(module_passed(r) for r in results.values())
    lines = [
        "| Modules passing | Tests run | Failing tests | Skipped | Thread exceptions |",
        "|---|---|---|---|---|",
        f"| {passed} of {len(results)} | {totals['ran']} | {totals['failing']} "
        f"| {totals['skipped']} | {totals['thread_exc']} |",
        "",
    ]
    failed = {m: r for m, r in results.items() if not module_passed(r)}
    if failed:
        lines += ["| Module | Result | Ran | Failing | Skipped | Last test started |",
                  "|---|---|---|---|---|---|"]
        for m, r in sorted(failed.items(), key=lambda kv: (-kv[1]["failing"], kv[0])):
            if r.get("crash"):
                result = f"crashed ({r['crash']})"
            elif r["exit"] == "timeout":
                result = "timed out"
            else:
                result = "failed"
            last = f"`{r['last_test']}`" if r.get("last_test") else ""
            ran = "" if r["ran"] is None else r["ran"]
            lines.append(f"| `{m}` | {result} | {ran} | {r['failing']} | {r['skipped']} | {last} |")
    return "\n".join(lines) + "\n"


def main() -> int:
    args = parse_args()
    args.source = args.source.resolve()
    if not (args.source / "test" / "main.py").is_file():
        sys.exit(f"error: {args.source} has no test/main.py")
    args.out.mkdir(parents=True, exist_ok=True)

    select = re.compile(args.select)
    modules = sorted(p.stem for p in (args.source / "test").glob("test_*.py")
                     if select.search(p.stem))
    if not modules:
        sys.exit("error: no test modules selected")

    results = {}
    width = max(len(m) for m in modules)
    for module in modules:
        res = run_module(args, module)
        results[module] = res
        shown = {k: v for k, v in res.items() if k != "failing_tests"}
        print(f"{module:{width}s}  {json.dumps(shown)}", flush=True)

    (args.out / "summary.json").write_text(json.dumps(results, indent=1) + "\n")
    totals = {k: sum(r[k] for r in results.values() if isinstance(r[k], int)) for k in COUNTS}
    crashed = sorted(m for m, r in results.items() if r.get("crash"))
    timed_out = sorted(m for m, r in results.items() if r["exit"] == "timeout")
    passed = sum(module_passed(r) for r in results.values())
    print(f"TOTAL {json.dumps(totals)}")
    print(f"modules: {len(modules)} run, {passed} passed, "
          f"{len(crashed)} crashed {crashed}, {len(timed_out)} timed out {timed_out}")
    if args.markdown:
        args.markdown.write_text(markdown_report(results, totals))
    return 0 if passed == len(modules) else 1


if __name__ == "__main__":
    sys.exit(main())
