"""Run the CppCatch accuracy and coverage benchmark. Requires Python 3.11+."""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile
import time

from corpora import Case, ROOT, compatibility, digest, fixtures, history, juliet, projects

COVERAGE_RANK = {"skipped": 0, "partial": 1, "complete": 2}
TARGETS = {"coverage": 0.80, "precision": 0.95, "recall": 0.90}


def location(item):
    path, line, column = item["at"].rsplit(":", 2)
    return Path(path), int(line), int(column)


def invoke(binary, case, timeout):
    start = time.monotonic_ns()
    try:
        process = subprocess.run([binary, "--json", case.source, *case.companions, *case.flags], capture_output=True,
                                 text=True, errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"error": "timeout"}
    duration = (time.monotonic_ns() - start) / 1e6
    code = process.returncode
    if code not in (0, 1):
        error = "crash" if code < 0 or code >= 128 else "frontend" if code == 2 else "exit"
        return {"error": error, "code": code, "detail": process.stderr[:1200]}
    try:
        data = json.loads(process.stdout)
        if data["parse_error"] is not False or bool(data["findings"]) != bool(code):
            raise ValueError("inconsistent result and exit status")
        if not isinstance(data["functions"], list) or not isinstance(data["findings"], list):
            raise ValueError("invalid report lists")
        for fn in data["functions"]:
            if not isinstance(fn["name"], str) or not all(isinstance(r, str) for r in fn["reasons"]):
                raise ValueError("invalid function")
            location(fn)
            if fn["status"] not in {"complete", "partial", "skipped"} or not isinstance(fn["reasons"], list):
                raise ValueError("invalid coverage")
            if (fn["status"] == "complete") == bool(fn["reasons"]):
                raise ValueError("inconsistent coverage and reasons")
        for row in data.get("race_coverage", []):
            location(row)
            if row["status"] not in {"checked", "unsupported"} or not isinstance(row["reason"], str):
                raise ValueError("invalid race coverage")
            if (row["status"] == "checked") == bool(row["reason"]):
                raise ValueError("inconsistent race coverage")
        for bug in data["findings"]:
            location(bug)
            if not re.fullmatch(r"CC0(?:0[1-9]|10)", bug["rule"]):
                raise ValueError("invalid rule")
    except (ValueError, KeyError, TypeError, AttributeError) as exc:
        return {"error": "malformed", "detail": str(exc)}
    return {"report": data, "ms": duration}


def functions_for(group, report):
    if group != "races":
        return report.get("functions", [])
    return [dict(name=row["name"], at=row["at"],
                 status="complete" if row["status"] == "checked" else "partial",
                 reasons=[row["reason"]] if row["reason"] else [])
            for row in report.get("race_coverage", [])]


def score(case, report):
    """Match by source extent. Never infer accuracy from the absence of output."""
    functions = defaultdict(list)
    for function in functions_for(case.group, report):
        file, line, _ = location(function)
        if file == case.source:
            functions[line].append(function)
    labels = []
    seen = set()
    for start, end, want, name in case.labels:
        # A single source label can cover multiple template specializations.
        matches = functions[start]
        status = min((f["status"] for f in matches), key=COVERAGE_RANK.get, default="missing")
        observed = []
        incidental = []
        for i, bug in enumerate(report["findings"]):
            path, line, _ = location(bug)
            if path == case.source and start <= line <= end:
                seen.add(i)
                if case.target and bug["rule"] != case.target:
                    incidental.append(bug["rule"])
                else:
                    observed.append(bug["rule"])
        label = dict(line=start, name=name, want=want, status=status, observed=observed,
                     incidental=incidental)
        rule = want
        if ":" in want:
            outcome, reason = want.split(":", 1)
            reason, _, rule = reason.partition("+")
            label["gap_ok"] = (bool(matches) and observed == ([rule] if rule else [])
                               and all(f["status"] == outcome and f["reasons"] == [reason]
                                       for f in matches))
        hit = int(rule in observed)
        label.update(tp=hit, fp=len(observed)-hit, fn=int(rule not in ("", "ok"))-hit,
                     tn=int(rule == "ok" and status == "complete" and not observed))
        labels.append(label)
    return labels, len(report["findings"])-len(seen)


def measure(binary, case, repeat, timeout):
    row = dict(group=case.group, name=case.name, revision=case.revision,
               flags=case.flags, sha256=digest(case.source))
    durations = []
    for _ in range(repeat):
        result = invoke(binary, case, timeout)
        if "error" in result:
            row.update(result)
            break
        report = result["report"]
        if durations and report != row["report"]:
            row["error"] = "nondeterministic"
            break
        row["report"] = report
        durations.append(result["ms"])
    if "error" in row:
        row.pop("report", None)
    elif durations:
        row["median_ms"] = round(statistics.median(durations), 2)
    data = row.get("report", {"findings": [], "functions": []})
    row["labels"], row["unlabelled"] = score(case, data)
    if "error" not in row and any(l["status"] == "missing" for l in row["labels"]):
        row["error"] = "missing function"
    if "error" not in row and not data["functions"]:
        row["error"] = "no functions"
    return row


def ratio(numerator, denominator):
    return numerator / denominator if denominator else None


def summary(rows):
    counts = Counter()
    reasons = Counter()
    errors = Counter()
    rules = defaultdict(Counter)
    for row in rows:
        if "error" in row:
            errors[row["error"]] += 1
        report = row.get("report", {})
        for race in report.get("race_coverage", []):
            counts["race_" + race["status"]] += 1
        for function in functions_for(row["group"], report):
            counts[function["status"]] += 1
            reasons.update(set(function["reasons"]))
        counts["findings"] += len(report.get("findings", []))
        counts["unlabelled"] += row["unlabelled"]
        for label in row["labels"]:
            counts["incidental"] += len(label["incidental"])
            if "gap_ok" in label:
                counts["wrong_gap"] += int(not label["gap_ok"])
            for key in ("tp", "fp", "fn", "tn"):
                counts[key] += label[key]
            expected = label["want"]
            if "gap_ok" in label:
                expected = expected.partition("+")[2]
            if expected and expected != "ok":
                rules[expected]["tp" if label["tp"] else "fn"] += 1
            observed = label["observed"].copy()
            if label["tp"]:
                observed.remove(expected)
            for problem in observed:
                rules[problem]["fp"] += 1
            if expected == "ok" and not label["tn"] and not label["fp"]:
                counts["inconclusive_safe"] += 1
    n = sum(counts[k] for k in ("complete", "partial", "skipped"))
    return dict(units=len(rows), functions=n, counts=dict(counts), errors=dict(errors),
                reasons=dict(reasons.most_common()), rules=dict(rules),
                coverage=ratio(counts["complete"], n),
                recall=ratio(counts["tp"], counts["tp"] + counts["fn"]),
                precision=ratio(counts["tp"], counts["tp"] + counts["fp"]))


def compare(current, previous):
    def indexed(report):
        rows = {(r["group"], r["name"]): r for r in report["units"]}
        if len(rows) != len(report["units"]):
            raise ValueError("duplicate corpus entries")
        return rows
    now, old = indexed(current), indexed(previous)
    if not now or now.keys() != old.keys():
        raise ValueError("benchmark corpus changed")
    changes = []
    for key, row in now.items():
        before = old[key]
        if any(row[k] != before[k] for k in ("revision", "sha256", "flags")):
            raise ValueError(f"inputs changed for {key}")
        a, b = before["labels"], row["labels"]

        def identity(labels):
            return [(label["line"], label["want"], label["name"]) for label in labels]

        if identity(a) != identity(b):
            raise ValueError(f"labels changed for {key}")
        for x, y in zip(a, b):
            if x["observed"] != y["observed"] or x.get("gap_ok") != y.get("gap_ok"):
                worse = (y["fp"] > x.get("fp", 0) or y["fn"] > x.get("fn", 0)
                         or (x.get("gap_ok", False) and not y.get("gap_ok")))
                changes.append(dict(unit=key, label=x["name"], before=x["observed"],
                                    after=y["observed"], regression=worse))

        def outcomes(unit):
            values = {}
            for f in functions_for(unit["group"], unit.get("report", {})):
                name = f"{f['name']}@{f['at']}"
                values.setdefault(name, []).append((f["status"], f["reasons"]))
            return values
        a, b = outcomes(before), outcomes(row)
        for name in sorted(a.keys() | b.keys()):
            if a.get(name) != b.get(name):
                counts_before = sorted(COVERAGE_RANK[status] for status, _ in a.get(name, []))
                counts_after = sorted(COVERAGE_RANK[status] for status, _ in b.get(name, []))
                # Additional complete instantiations cannot mask a loss at the low end.
                worse = (len(counts_before) > len(counts_after)
                         or any(x > y for x, y in zip(counts_before, counts_after)))
                changes.append(dict(unit=key, function=name, before=a.get(name), after=b.get(name),
                                    regression=worse))
    return changes


def percent(value):
    return "n/a" if value is None else f"{value:.1%}"


def database_cases(directory):
    entries = json.loads((directory / "compile_commands.json").read_text())
    checksum = digest(directory / "compile_commands.json")
    sources = sorted({(Path(e["directory"]) / e["file"]).resolve() for e in entries})
    for source in sources:
        yield Case("database", str(source), source, ("-p", str(directory)),
                   revision=checksum)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=ROOT / "build/cppcatch")
    parser.add_argument("--output", type=Path, default=ROOT / "build/benchmark.json")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--suite", nargs="+", choices=["fixtures", "extensions", "bounds", "races",
                        "juliet", "juliet-wide", "juliet-linked", "projects", "history", "database", "compatibility"],
                        default=["fixtures"])
    parser.add_argument("--root", type=Path, default=Path.home() / "src")
    parser.add_argument("--juliet", type=Path, default=ROOT / "build/juliet.zip")
    parser.add_argument("--database", type=Path, default=ROOT / "build")
    parser.add_argument("--repeat", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=30)
    parser.add_argument("--jobs", type=int, default=1, help="units measured at once, distorts timings")
    parser.add_argument("--gate", action="store_true", help="require all provisional targets")
    args = parser.parse_args()
    if args.gate and args.repeat < 2:
        parser.error("--gate requires at least two repetitions")
    if args.repeat < 1 or args.timeout < 1 or args.jobs < 1:
        parser.error("repeat, timeout and jobs must be positive")
    if args.baseline and args.baseline.resolve() == args.output.resolve():
        parser.error("use a separate output for comparison")
    binary_hash = digest(args.binary)
    rows = []
    with tempfile.TemporaryDirectory() as work:
        sources = {"fixtures": fixtures, "extensions": lambda: fixtures("extensions"),
                   "bounds": lambda: fixtures("bounds"), "races": lambda: fixtures("races"),
                   "juliet": lambda: juliet(args.juliet, Path(work)/"juliet"),
                   "juliet-wide": lambda: juliet(args.juliet, Path(work)/"juliet-wide", wide=True),
                   "juliet-linked": lambda: juliet(args.juliet, Path(work)/"juliet-linked",
                                                   wide=True, linked=True),
                   "projects": lambda: projects(args.root.resolve()),
                   "compatibility": lambda: compatibility(args.root.resolve()),
                   "history": lambda: history(args.root.resolve(), Path(work)),
                   "database": lambda: database_cases(args.database.resolve())}
        for suite in dict.fromkeys(args.suite):
            start = len(rows)
            with ThreadPoolExecutor(args.jobs) as pool:
                for row in pool.map(lambda case: measure(args.binary.resolve(), case, args.repeat,
                                                         args.timeout), sources[suite]()):
                    # Preserve virtual source names across runs with different temporary roots.
                    rows.append(json.loads(json.dumps(row).replace(work, "<corpus>")))
            if start == len(rows):
                raise ValueError(f"empty corpus: {suite}")
    groups = {group: summary([r for r in rows if r["group"] == group])
              for group in sorted({r["group"] for r in rows})}
    if binary_hash != digest(args.binary):
        raise ValueError("analyzer binary changed while benchmarking")
    report = {"format": 1, "binary": binary_hash, "repeat": args.repeat, "jobs": args.jobs,
              "groups": groups, "units": rows, "targets": TARGETS}
    previous = json.loads(args.baseline.read_text()) if args.baseline else None
    if previous is not None:
        report["changes"] = compare(report, previous)
    regressions = sum(change["regression"] for change in report.get("changes", []))
    failed = bool(regressions)
    if previous:
        print(len(report["changes"]), "changes,", regressions, "regressions")
    for name, group in groups.items():
        group["unmet_targets"] = []
        metrics = []
        for key, minimum in TARGETS.items():
            value = group[key]
            display = percent(value)
            if previous:
                display = percent(previous["groups"][name][key]) + " -> " + display
            metrics.append(f"{key} {display}")
            labelled = name in {"fixtures", "extensions", "bounds", "races", "juliet",
                                "juliet-wide", "juliet-linked", "history"}
            if (key == "coverage" or labelled) and (value is None or value < minimum):
                group["unmet_targets"].append(key)
                failed |= args.gate
        if group["errors"] or group["counts"].get("wrong_gap"):
            failed = True
        print(name, group["functions"], "functions,", ", ".join(metrics))
        print("  gaps", dict(list(group["reasons"].items())[:4]), "errors", group["errors"])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, sort_keys=True, indent=2) + "\n")
    return int(failed)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, subprocess.SubprocessError, KeyError) as exc:
        sys.exit(f"benchmark input error: {exc}")
