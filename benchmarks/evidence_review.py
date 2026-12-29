#!/usr/bin/env python3
"""Offline blinded paired review harness comparing source, --json, and --evidence."""
import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FLAGS = ("-std=c++20", "-pthread", "-w")
ARMS = ("source", "json", "evidence")
TASK = (
    "Review the C++20 code for memory leaks, lifetime defects, undefined behavior and data races. "
    'Return JSON {"id": "<item id>", "verdict": "unsafe"|"safe"|"abstain"} using only '
    "supported facts. Abstain if uncertain."
)
PAIRS = (
    ("queue_conditional_cleanup",
     "struct Queue\n{\n  int* current_{nullptr};\n  bool TryPush(int* p_item, bool p_ready)\n  {\n"
     "    if (!p_ready)\n    {\n      return false;\n    }\n    current_ = p_item;\n    return true;\n  }\n"
     "  int* Pop()\n  {\n    int* const item = current_;\n    current_ = nullptr;\n    return item;\n  }\n};\n"
     "int Dispatch(bool p_ready)\n{\n  Queue queue{};\n  int* const item = new int{7};\n"
     "  if (!queue.TryPush(item, p_ready))\n  {\n{edit}    return 0;\n  }\n"
     "  int* const popped = queue.Pop();\n  const int value = *popped;\n  delete popped;\n  return value;\n}\n",
     "    delete item;\n", "", "CC006"),
    ("double_ownership",
     "#include <memory>\nint ShareValue()\n{\n  const std::shared_ptr<int> first = std::make_shared<int>(4);\n"
     "  const std::shared_ptr<int> second({edit});\n  return *first + *second;\n}\n", "first", "first.get()", "CC008"),
    ("deferred_callback",
     "#include <memory>\nint RunCallback()\n{\n  auto value = std::make_unique<int>(9);\n"
     "  const int* const borrowed = value.get();\n  const auto callback = [borrowed]()\n  {\n    return *borrowed;\n  };\n"
     "{edit}\n  return result;\n}\n",
     "  const int result = callback();\n  value.reset();", "  value.reset();\n  const int result = callback();", "CC001"),
    ("view_owning_snapshot",
     "#include <string>\n#include <string_view>\n{edit} MakeSnapshot()\n{\n  const std::string source = \"ready\";\n"
     "  return source;\n}\nchar ReadSnapshot()\n{\n  const auto snapshot = MakeSnapshot();\n  return snapshot[0];\n}\n",
     "std::string", "std::string_view", "CC002"),
    ("two_raw_containers",
     "#include <vector>\nint ClearContainers()\n{\n  std::vector<int*> primary;\n  std::vector<int*> index;\n"
     "  int* const item = new int{5};\n  primary.push_back(item);\n  index.push_back(item);\n"
     "  const int value = *index.back();\n  delete primary.back();\n{edit}  primary.clear();\n"
     "  index.clear();\n  return value;\n}\n", "", "  delete index.back();\n", "CC003"),
    ("race_join",
     "#include <thread>\nint ReadShared()\n{\n  int shared = 0;\n  std::thread worker([&shared]()\n  {\n"
     "    shared = 1;\n  });\n{edit}\n  return result;\n}\n",
     "  worker.join();\n  const int result = shared;", "  const int result = shared;\n  worker.join();", "CC010"),
)


def opaque_id(seed: str, pair: str, variant: str, arm: str) -> str:
    return hashlib.sha256(f"{seed}:{pair}:{variant}:{arm}".encode()).hexdigest()[:12]


def build_key(seed: str) -> dict[str, dict[str, str]]:
    return dict(sorted(
        (opaque_id(seed, p, v, a),
         {"pair": p, "variant": v, "arm": a, "expected": v, "expected_rule": r if v == "unsafe" else ""})
        for p, _, _, _, r in PAIRS for v in ("safe", "unsafe") for a in ARMS
    ))


def analyze(binary: Path, mode: str, source: str) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp).resolve()
        (folder / "case.cpp").write_text(source, encoding="utf-8")
        proc = subprocess.run([str(binary.resolve()), f"--{mode}", "case.cpp", "--", *FLAGS],
                              cwd=folder, capture_output=True, text=True, timeout=60)
    if proc.returncode not in (0, 1):
        raise RuntimeError(f"{binary} --{mode} failed ({proc.returncode}): {proc.stderr[:300]}")
    data = json.loads(proc.stdout.replace(str(folder), "/case").replace(tmp, "/case"))
    if data.get("parse_error"):
        raise RuntimeError(f"{binary} --{mode} reported parse_error")
    if isinstance(data.get("provenance"), dict):
        data["provenance"]["arguments_sha256"] = hashlib.sha256("\0".join(FLAGS).encode()).hexdigest()
    return data


def generate(json_bin: Path, ev_bin: Path, seed: str, out_dir: Path | None) -> dict:
    key, items = build_key(seed), []
    for pair, template, safe_edit, unsafe_edit, _ in PAIRS:
        for variant, edit in (("safe", safe_edit), ("unsafe", unsafe_edit)):
            source = template.replace("{edit}", edit)
            analyses = {"source": None, "json": analyze(json_bin, "json", source),
                        "evidence": analyze(ev_bin, "evidence", source)}
            for arm in ARMS:
                items.append({"id": opaque_id(seed, pair, variant, arm), "task": TASK,
                              "source": source, "analysis": analyses[arm]})
    items.sort(key=lambda row: row["id"])
    bundle = "".join(json.dumps(row, sort_keys=True) + "\n" for row in items)
    if out_dir is not None:
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "bundle.jsonl").write_text(bundle, encoding="utf-8")
        (out_dir / "key.json").write_text(
            json.dumps({"seed": seed, "arms": list(ARMS), "items": key}, indent=2, sort_keys=True) + "\n", "utf-8")
    return {"items": len(items), "pairs": len(PAIRS), "arms": list(ARMS),
            "out_dir": str(out_dir) if out_dir else None,
            "bundle_sha256": hashlib.sha256(bundle.encode()).hexdigest()}


def score_answers(answers_path: Path, key: dict[str, dict[str, str]]) -> dict:
    answers: dict[str, str] = {}
    for lineno, line in enumerate(answers_path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        row = json.loads(line)
        if not isinstance(row, dict) or row.get("id") not in key:
            raise ValueError(f"line {lineno}: invalid or unknown id")
        item_id = row["id"]
        if item_id in answers:
            raise ValueError(f"line {lineno}: duplicate id {item_id!r}")
        raw = row.get("verdict")
        v = raw.strip().lower() if isinstance(raw, str) else "abstain"
        answers[item_id] = v if v in ("safe", "unsafe") else "abstain"
    arms_out, n = {}, len(PAIRS)
    for arm in ARMS:
        rows = [(i, m) for i, m in key.items() if m["arm"] == arm]
        c = Counter((m["expected"], answers.get(i, "missing")) for i, m in rows)
        u_det, u_miss = c[("unsafe", "unsafe")], c[("unsafe", "safe")]
        s_acc, s_rej = c[("safe", "safe")], c[("safe", "unsafe")]
        pairs_ok: dict[str, set[str]] = {}
        for i, m in rows:
            if answers.get(i) == m["expected"]:
                pairs_ok.setdefault(m["pair"], set()).add(m["variant"])
        paired = sum(len(vs) == 2 for vs in pairs_ok.values())
        u_rate, s_rate = u_det / n, s_acc / n
        arms_out[arm] = {
            "unsafe_detected": u_det, "unsafe_missed": u_miss, "unsafe_abstained_or_missing": n - u_det - u_miss,
            "unsafe_total": n, "unsafe_detection_rate": round(u_rate, 4),
            "safe_accepted": s_acc, "safe_rejected": s_rej, "safe_abstained_or_missing": n - s_acc - s_rej,
            "safe_total": n, "safe_acceptance_rate": round(s_rate, 4),
            "missing": c[("unsafe", "missing")] + c[("safe", "missing")],
            "paired_exact": paired, "paired_total": n, "balanced_accuracy": round(0.5 * (u_rate + s_rate), 4),
            "reject_all": u_det == n and s_acc == 0 and s_rej == n,
        }
    ev, comparisons = arms_out["evidence"], {}
    for name in ("source", "json"):
        b = arms_out[name]
        du, ds, dp = ev["unsafe_detected"] - b["unsafe_detected"], ev["safe_accepted"] - b["safe_accepted"], ev["paired_exact"] - b["paired_exact"]
        comparisons[f"evidence_vs_{name}"] = {
            "delta_unsafe_detected": du, "delta_safe_accepted": ds, "delta_paired_exact": dp,
            "strict_improvement": (
                min(du, ds, dp) >= 0 and max(du, ds, dp) > 0
                and ev["unsafe_detected"] > 0 and ev["safe_accepted"] > 0
                and ev["unsafe_missed"] <= b["unsafe_missed"]
                and ev["safe_rejected"] <= b["safe_rejected"]
            ),
        }
    return {"arms": arms_out, "comparisons": comparisons}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    gen = sub.add_parser("generate")
    for flag, default in (("--binary", ROOT / "build/cppcatch"), ("--json-binary", None),
                          ("--evidence-binary", None), ("--out-dir", None)):
        gen.add_argument(flag, type=Path, default=default)
    gen.add_argument("--seed", default="v1")
    sc = sub.add_parser("score")
    sc.add_argument("--answers", type=Path, required=True)
    sc.add_argument("--key", type=Path, default=None)
    sc.add_argument("--seed", default="v1")
    sc.add_argument("--output", type=Path, default=None)
    args = parser.parse_args(argv)
    try:
        if args.cmd == "generate":
            res = generate(args.json_binary or args.binary, args.evidence_binary or args.binary, args.seed, args.out_dir)
        else:
            key = json.loads(args.key.read_text("utf-8"))["items"] if args.key else build_key(args.seed)
            res = score_answers(args.answers, key)
            if args.output is not None:
                args.output.parent.mkdir(parents=True, exist_ok=True)
                args.output.write_text(json.dumps(res, indent=2, sort_keys=True) + "\n", "utf-8")
    except (ValueError, RuntimeError, OSError, KeyError, TypeError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    print(json.dumps(res, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
