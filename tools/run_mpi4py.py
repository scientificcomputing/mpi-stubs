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

The script also records the reason of every skipped test. mpi4py skips a whole test class when a
feature probe fails, so a regression can turn tests into skips instead of failures. With
--allowed-skips FILE, a skip whose reason is not listed in FILE counts against its module like a
failing test.

The exit status is 0 only when every module ran to the end with no failing tests, no thread
exceptions and no skips outside the allowed reasons.

mpi4py must already be built against the stub, for example with
``MPICC=<prefix>/bin/mpicc python -m pip install --no-binary mpi4py mpi4py``.

Usage:
  python tools/run_mpi4py.py <mpi4py-source-dir> [--out DIR] [--python EXE] [--timeout SECONDS]
                             [--select REGEX] [--mpiexec EXE] [--markdown FILE]
                           [--allowed-skips FILE]
"""

from __future__ import annotations

import argparse
import ast
import json
import os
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
    p.add_argument("--allowed-skips", type=pathlib.Path, default=None,
                   help="file with the skip reasons to accept, one per line; a line that starts "
                        "with '#' is a comment. A skip for any other reason counts against its module")
    return p.parse_args()


def read_allowed_skips(path: pathlib.Path | None) -> set[str] | None:
    """Return the skip reasons listed in path, or None to accept every reason."""
    if path is None:
        return None
    reasons = set()
    for line in path.read_text().splitlines():
        # Only a whole line is a comment, since a reason may contain '#'.
        line = line.strip()
        if line and not line.startswith("#"):
            reasons.add(line)
    return reasons


# unittest -v prints a skip as "skipped " and the repr() of the reason, at the end of the line that
# names the test, or of a later line when the test wrote output first. repr() quotes with ' or ",
# and escapes backslashes and characters that cannot be printed.
SKIP = re.compile(r"""(?:^|\s)skipped ('(?:[^'\\\n]|\\.)*'|"(?:[^"\\\n]|\\.)*")$""", re.M)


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
    skips: dict[str, int] = {}
    for quoted in SKIP.findall(text):
        reason = ast.literal_eval(quoted)
        skips[reason] = skips.get(reason, 0) + 1
    res["skips"] = skips
    # A skip that the pattern missed could hide a reason that is not allowed, so the skips found
    # must add up to the count in unittest's summary line.
    if summary and sum(skips.values()) != res["skipped"]:
        res["skip_mismatch"] = True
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


def unexpected_skips(res: dict, allowed: set[str] | None) -> dict[str, int]:
    """Return the skip reasons of a module that are not allowed, with their counts."""
    if allowed is None:
        return {}
    return {r: n for r, n in res["skips"].items() if r not in allowed}


def module_passed(res: dict, allowed: set[str] | None = None) -> bool:
    return (res["exit"] == 0 and res["failing"] == 0 and res["thread_exc"] == 0
            and not unexpected_skips(res, allowed) and not res.get("skip_mismatch"))


def md_code(text: str) -> str:
    """Return text as a Markdown code span that is safe in a table cell."""
    fence = "`" * (max((len(run) for run in re.findall(r"`+", text)), default=0) + 1)
    pad = " " if text.startswith("`") or text.endswith("`") else ""
    return f"{fence}{pad}{text.replace('|', chr(92) + '|')}{pad}{fence}"


def markdown_report(results: dict, totals: dict, allowed: set[str] | None) -> str:
    """Return the results as Markdown: totals first, then one row for each module that fails,
    then the skip reasons."""
    passed = sum(module_passed(r, allowed) for r in results.values())
    lines = [
        "| Modules passing | Tests run | Failing tests | Skipped | Thread exceptions |",
        "|---|---|---|---|---|",
        f"| {passed} of {len(results)} | {totals['ran']} | {totals['failing']} "
        f"| {totals['skipped']} | {totals['thread_exc']} |",
        "",
    ]
    failed = {m: r for m, r in results.items() if not module_passed(r, allowed)}
    if failed:
        lines += ["| Module | Result | Ran | Failing | Skipped | Last test started |",
                  "|---|---|---|---|---|---|"]
        for m, r in sorted(failed.items(), key=lambda kv: (-kv[1]["failing"], kv[0])):
            parts = []
            if r.get("crash"):
                parts.append(f"crashed ({r['crash']})")
            elif r["exit"] == "timeout":
                parts.append("timed out")
            elif r["failing"] or r["thread_exc"] or r["exit"] != 0:
                parts.append("failed")
            bad = unexpected_skips(r, allowed)
            if bad:
                parts.append("unexpected skips: " + ", ".join(
                    f"{md_code(reason)} ({n})" for reason, n in sorted(bad.items())))
            if r.get("skip_mismatch"):
                parts.append("skips found do not match the skip count")
            result = "; ".join(parts)
            last = md_code(r["last_test"]) if r.get("last_test") else ""
            ran = "" if r["ran"] is None else r["ran"]
            lines.append(f"| {md_code(m)} | {result} | {ran} | {r['failing']} | {r['skipped']} | {last} |")
        lines.append("")
    skips: dict[str, int] = {}
    for r in results.values():
        for reason, n in r["skips"].items():
            skips[reason] = skips.get(reason, 0) + n
    if skips:
        lines += ["| Skip reason | Tests | Allowed |", "|---|---|---|"]
        for reason, n in sorted(skips.items(), key=lambda kv: (-kv[1], kv[0])):
            ok = "yes" if allowed is None or reason in allowed else "**no**"
            lines.append(f"| {md_code(reason)} | {n} | {ok} |")
    return "\n".join(lines) + "\n"


def main() -> int:
    args = parse_args()
    allowed = read_allowed_skips(args.allowed_skips)
    args.source = args.source.resolve()
    # The modules run in the source directory, so a relative path to the interpreter must not
    # be resolved there. abspath keeps symbolic links: a virtual environment's python is one.
    if "/" in args.python or "\\" in args.python:
        args.python = os.path.abspath(args.python)
    if args.mpiexec and ("/" in args.mpiexec or "\\" in args.mpiexec):
        args.mpiexec = os.path.abspath(args.mpiexec)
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
        shown = {k: v for k, v in res.items() if k not in ("failing_tests", "skips")}
        print(f"{module:{width}s}  {json.dumps(shown)}", flush=True)

    (args.out / "summary.json").write_text(json.dumps(results, indent=1) + "\n")
    totals = {k: sum(r[k] for r in results.values() if isinstance(r[k], int)) for k in COUNTS}
    crashed = sorted(m for m, r in results.items() if r.get("crash"))
    timed_out = sorted(m for m, r in results.items() if r["exit"] == "timeout")
    passed = sum(module_passed(r, allowed) for r in results.values())
    skipped_badly = {m: unexpected_skips(r, allowed) for m, r in results.items()
                     if unexpected_skips(r, allowed)}
    print(f"TOTAL {json.dumps(totals)}")
    print(f"modules: {len(modules)} run, {passed} passed, "
          f"{len(crashed)} crashed {crashed}, {len(timed_out)} timed out {timed_out}")
    if skipped_badly:
        print(f"skips not in the allowed reasons: {json.dumps(skipped_badly)}")
    mismatched = sorted(m for m, r in results.items() if r.get("skip_mismatch"))
    if mismatched:
        print(f"skips found do not match unittest's skip count: {mismatched}")
    if args.markdown:
        args.markdown.write_text(markdown_report(results, totals, allowed))
    return 0 if passed == len(modules) else 1


if __name__ == "__main__":
    sys.exit(main())
