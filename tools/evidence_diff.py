#!/usr/bin/env python3
"""Diff two cppcatch.evidence.v1 JSON reports into a compact LLM-ready delta.

Fails closed (status="incomplete", exit 0) on lost scope/coverage, unsupported
race analysis, truncation, unknown obligations, ambiguity, parse errors, or
malformed/stale current evidence. Exits 2 only on invalid CLI/input files.
"""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import os
from pathlib import Path
import re
import sys
from typing import Any

SCHEMA = "cppcatch.evidence.v1"
DIFF_SCHEMA = "cppcatch.evidence_diff.v1"

FUNCTION_STATUSES = {"complete": 2, "partial": 1, "skipped": 0}
RACE_STATUSES = {"checked": 1, "unsupported": 0}

_TOP_LEVEL_TYPES: dict[str, type] = {
    "focus": str,
    "parse_error": bool,
    "provenance": dict,
    "functions": list,
    "race_coverage": list,
    "findings": list,
    "limits": list,
}

_FUNCTION_KNOWN_KEYS = frozenset(
    {"at", "name", "status", "reasons", "paths", "truncated", "observations"}
)
_RACE_KNOWN_KEYS = frozenset(
    {"name", "at", "status", "reason", "workers", "intervals", "accesses", "truncated"}
)
_HEX64_RE = re.compile(r"^[0-9a-fA-F]{64}$")


class InputError(Exception):
    """Raised for invalid CLI inputs, unreadable files, bad JSON, or wrong top-level schema."""


def _is_bool(value: Any) -> bool:
    return isinstance(value, bool)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_hex64(value: Any) -> bool:
    return isinstance(value, str) and bool(_HEX64_RE.fullmatch(value))


def _canonical_json(value: Any) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def _reject_json_constant(token: str) -> Any:
    raise ValueError(f"invalid JSON constant: {token}")


def _multiset_diff(before_items: list[Any], after_items: list[Any]) -> tuple[list[Any], list[Any]]:
    before_keys = [_canonical_json(item) for item in before_items]
    after_keys = [_canonical_json(item) for item in after_items]
    after_counts = Counter(after_keys)
    removed: list[Any] = []
    for item, key in zip(before_items, before_keys):
        if after_counts[key] > 0:
            after_counts[key] -= 1
        else:
            removed.append(item)
    before_counts = Counter(before_keys)
    added: list[Any] = []
    for item, key in zip(after_items, after_keys):
        if before_counts[key] > 0:
            before_counts[key] -= 1
        else:
            added.append(item)
    return removed, added


def _parse_abs_location(at: Any) -> tuple[str, int, int] | None:
    if not isinstance(at, str) or not at:
        return None
    parts = at.rsplit(":", 2)
    if len(parts) != 3:
        return None
    file_path, line_s, col_s = parts
    if not file_path or not os.path.isabs(file_path):
        return None
    if len(line_s) > 10 or len(col_s) > 10 or not (line_s.isascii() and line_s.isdigit() and col_s.isascii() and col_s.isdigit()):
        return None
    return file_path, int(line_s), int(col_s)


def validate_top_level(doc: Any, label: str) -> dict[str, Any]:
    if not isinstance(doc, dict):
        raise InputError(f"{label}: top-level JSON must be an object")
    if doc.get("schema") != SCHEMA:
        raise InputError(f"{label}: expected schema {SCHEMA!r}, got {doc.get('schema')!r}")
    for key, expected_type in _TOP_LEVEL_TYPES.items():
        if key not in doc:
            raise InputError(f"{label}: missing required top-level key {key!r}")
        value = doc[key]
        if expected_type is bool:
            valid = _is_bool(value)
        else:
            valid = isinstance(value, expected_type)
        if not valid:
            raise InputError(
                f"{label}: top-level key {key!r} must be {expected_type.__name__}"
            )
    if not all(isinstance(item, str) for item in doc["limits"]):
        raise InputError(f"{label}: top-level key 'limits' must be a list of strings")
    return doc


def load_evidence(path: Path, label: str) -> dict[str, Any]:
    try:
        raw = path.read_text(encoding="utf-8")
    except (OSError, UnicodeError) as exc:
        raise InputError(f"{label}: cannot read {path}: {exc}") from exc
    try:
        doc = json.loads(raw, parse_constant=_reject_json_constant)
    except (ValueError, RecursionError) as exc:
        raise InputError(f"{label}: invalid JSON in {path}: {exc}") from exc
    return validate_top_level(doc, label)


def _check_provenance(doc, side, verify_disk, incomplete_reasons):
    prov = doc["provenance"]
    files = {}
    args = prov.get("arguments_sha256")

    def malformed(detail):
        incomplete_reasons.append({"kind": "malformed_evidence", "side": side, "detail": detail})

    if not _is_bool(prov.get("incomplete")):
        malformed("provenance.incomplete must be bool")
    elif prov["incomplete"]:
        incomplete_reasons.append({"kind": "provenance_incomplete", "side": side})
    if not _is_hex64(args):
        malformed("invalid arguments_sha256")
        args = None
    entries = prov.get("files")
    if not isinstance(entries, list):
        malformed("provenance.files must be list")
        entries = []
    if not entries:
        incomplete_reasons.append({"kind": "no_provenance_files", "side": side})
    for index, entry in enumerate(entries):
        path = entry.get("path") if isinstance(entry, dict) else None
        if (not isinstance(path, str) or not os.path.isabs(path) or "\x00" in path
                or not _is_hex64(entry.get("sha256")) or path in files):
            malformed(f"invalid or duplicate provenance.files[{index}]")
            continue
        files[path] = entry["sha256"].lower()
    if verify_disk:
        for path, expected in files.items():
            try:
                if not Path(path).is_file():
                    raise OSError
                with open(path, "rb") as handle:
                    actual = hashlib.file_digest(handle, "sha256").hexdigest()
            except OSError:
                incomplete_reasons.append({"kind": "missing_current_file", "path": path})
                continue
            if actual != expected:
                incomplete_reasons.append({"kind": "stale_current_file", "path": path,
                                           "expected_sha256": expected, "actual_sha256": actual})
    return {"files": files, "arguments_sha256": args.lower() if args else None}


def _objects(items):
    return isinstance(items, list) and all(isinstance(item, dict) for item in items)


def _valid_root(row, race):
    if not isinstance(row, dict) or not _parse_abs_location(row.get("at")):
        return False
    if not isinstance(row.get("name"), str) or not row["name"] or not _is_bool(row.get("truncated")):
        return False
    status = row.get("status")
    if not isinstance(status, str):
        return False
    if race:
        return (status in RACE_STATUSES and isinstance(row.get("reason"), str)
                and _is_int(row.get("workers")) and row["workers"] >= 0
                and _objects(row.get("intervals")) and _objects(row.get("accesses")))
    return (status in FUNCTION_STATUSES and isinstance(row.get("reasons"), list)
            and all(isinstance(reason, str) for reason in row["reasons"])
            and _objects(row.get("observations"))
            and all(isinstance(obs.get("unknown", ""), str) for obs in row["observations"])
            and _objects(row.get("paths"))
            and all(_objects(path.get("events")) and _objects(path.get("guards"))
                    and _is_bool(path.get("truncated")) for path in row["paths"]))


def _index(rows, side, race, files, gaps):
    index = defaultdict(list)
    kind = "race" if race else "function"
    for i, row in enumerate(rows):
        if not _valid_root(row, race):
            gaps.append({"kind": "malformed_evidence", "side": side, "detail": f"{kind}[{i}]"})
            continue
        file = row["at"].rsplit(":", 2)[0]
        index[row["name"], file].append(row)
        if side != "after":
            continue
        origin = {"name": row["name"], "file": file}
        if files is not None and file not in files:
            gaps.append({"kind": "untracked_current_file", "path": file})
        if row["truncated"]:
            gaps.append({"kind": kind + "_truncated", **origin})
        if race:
            if row["status"] != "checked" or row["reason"]:
                gaps.append({"kind": "race_unsupported", **origin, "reason": row["reason"]})
            continue
        if row["status"] != "complete" or row["reasons"]:
            gaps.append({"kind": "function_incomplete", **origin, "status": row["status"],
                         "reasons": row["reasons"]})
        if any(path["truncated"] for path in row["paths"]):
            gaps.append({"kind": "path_truncated", **origin})
        unknowns = {obs["unknown"] for obs in row["observations"] if obs.get("unknown")}
        if unknowns:
            gaps.append({"kind": "unknown_obligation", **origin, "unknowns": sorted(unknowns)})
    return index


def _root_changes(old, new, race):
    statuses = RACE_STATUSES if race else FUNCTION_STATUSES
    known = _RACE_KNOWN_KEYS if race else _FUNCTION_KNOWN_KEYS
    fields = (("status", "reason", "workers", "truncated", "intervals", "accesses") if race
              else ("status", "reasons", "truncated", "paths", "observations"))
    changes = {}
    reasons = []
    for field in fields:
        left, right = old[field], new[field]
        if isinstance(left, list):
            removed, added = _multiset_diff(left, right)
            if not removed and not added:
                continue
            key = "coverage_reasons" if field == "reasons" else field
            changes[key] = {"removed": removed, "added": added}
        elif left != right:
            changes[field] = {"before": left, "after": right}
        else:
            continue
        reasons.append(field + "_changed")
        if field == "status" and statuses[left] > statuses[right]:
            reasons.append("coverage_degraded")
    extra = [{k: v for k, v in row.items() if k not in known} for row in (old, new)]
    if _canonical_json(extra[0]) != _canonical_json(extra[1]):
        reasons.append("extra_changed")
        changes["extra"] = {"before": extra[0], "after": extra[1]}
    if changes:
        changes["at"] = new["at"]
        changes["reasons"] = reasons
        if old["at"] != new["at"]:
            changes["before_at"] = old["at"]
    return changes


def _roots(before, after, files, gaps, *, race=False):
    key = "race_coverage" if race else "functions"
    kind = "race" if race else "function"
    left = _index(before[key], "before", race, None, gaps)
    right = _index(after[key], "after", race, files, gaps)
    result = {"before_count": len(before[key]), "after_count": len(after[key]),
              "unchanged_count": 0, "added": [], "removed": [], "changed": [], "ambiguous": []}
    for name, file in sorted(left.keys() | right.keys()):
        old, new = left[name, file], right[name, file]
        origin = {"name": name, "file": file}
        if not new:
            gaps.append({"kind": f"lost_{kind}_coverage", **origin})
        if len(old) > 1 or len(new) > 1:
            # Identical instantiations at one template definition need no pairing.
            if (len({r["at"] for r in old + new}) == 1
                    and Counter(map(_canonical_json, old)) == Counter(map(_canonical_json, new))):
                result["unchanged_count"] += len(old)
                continue
            gaps.append({"kind": "ambiguous_" + kind, **origin})
            result["ambiguous"].append({**origin, "before": [r["at"] for r in old],
                                         "after": [r["at"] for r in new]})
        elif not old:
            result["added"].append(new[0])
        elif not new:
            result["removed"].append({**origin, "at": old[0]["at"]})
        elif changes := _root_changes(old[0], new[0], race):
            result["changed"].append({**origin, **changes})
        else:
            result["unchanged_count"] += 1
    return result


def _validate_findings(doc, side, gaps):
    valid = []
    for i, row in enumerate(doc["findings"]):
        if (not isinstance(row, dict) or not isinstance(row.get("rule"), str) or not row["rule"]
                or not _objects(row.get("notes"))
                or not all(isinstance(item.get("message"), str) and isinstance(item.get("at"), str)
                           and item["at"] for item in [row, *row["notes"]])):
            gaps.append({"kind": "malformed_evidence", "side": side, "detail": f"findings[{i}]"})
        else:
            valid.append(row)
    return valid


def _diff_findings(before, after, complete):
    removed, added = _multiset_diff(before, after)

    def group(rows):
        index = defaultdict(list)
        for i, row in enumerate(rows):
            at = _parse_abs_location(row["at"])
            if at:
                index[row["rule"], at[0], row["message"]].append(i)
        return index

    left, right = group(removed), group(added)
    changed = []
    for key in sorted(left.keys() & right.keys()):
        if len(left[key]) != 1 or len(right[key]) != 1:
            continue
        i, j = left[key][0], right[key][0]
        old, new = removed[i], added[j]
        reasons = []
        if old["at"] != new["at"]:
            reasons.append("location_changed")
        if old["notes"] != new["notes"]:
            reasons.append("notes_changed")
        extras = [{k: v for k, v in row.items() if k not in {"at", "rule", "message", "notes"}}
                  for row in (old, new)]
        if _canonical_json(extras[0]) != _canonical_json(extras[1]):
            reasons.append("extra_changed")
        changed.append({"before": old, "after": new, "reasons": reasons,
                        "match": "candidate_by_rule_file_message"})
        removed[i] = added[j] = None

    vanished = [{**row, "unverified": not complete} for row in removed if row]
    return {"before_count": len(before), "after_count": len(after),
            "unchanged_count": len(before) - len(removed),
            "removed": vanished, "added": [row for row in added if row], "changed": changed,
            "vanished_unverified": bool(vanished) and not complete}


def _diff_scope(
    before: dict[str, Any],
    after: dict[str, Any],
    before_prov: dict[str, Any],
    after_prov: dict[str, Any],
    incomplete_reasons: list[dict[str, Any]],
) -> dict[str, Any]:
    reasons: list[str] = []
    scope: dict[str, Any] = {"changed": False, "reasons": reasons}

    if before["focus"] != after["focus"]:
        reasons.append("focus_changed")
        scope["focus"] = {"before": before["focus"], "after": after["focus"]}
        if after["focus"] != "":
            incomplete_reasons.append(
                {
                    "kind": "scope_narrowed_or_shifted",
                    "before_focus": before["focus"],
                    "after_focus": after["focus"],
                }
            )

    if before_prov["arguments_sha256"] != after_prov["arguments_sha256"]:
        reasons.append("arguments_changed")
        scope["arguments_sha256"] = {
            "before": before_prov["arguments_sha256"],
            "after": after_prov["arguments_sha256"],
        }

    b_files: dict[str, str] = before_prov["files"]
    a_files: dict[str, str] = after_prov["files"]
    added_files = sorted(set(a_files) - set(b_files))
    removed_files = sorted(set(b_files) - set(a_files))
    modified_files = sorted(p for p in set(b_files) & set(a_files) if b_files[p] != a_files[p])

    if added_files:
        reasons.append("files_added")
    if removed_files:
        reasons.append("files_removed")
        incomplete_reasons.append({"kind": "lost_provenance_files", "paths": removed_files})

    files_info: dict[str, list[str]] = {}
    if added_files:
        files_info["added"] = added_files
    if removed_files:
        files_info["removed"] = removed_files
    if modified_files:
        files_info["modified"] = modified_files
    if files_info:
        scope["files"] = files_info

    rem_limits, add_limits = _multiset_diff(sorted(before["limits"]), sorted(after["limits"]))
    if rem_limits or add_limits:
        reasons.append("limits_changed")
        scope["limits"] = {"before": list(before["limits"]), "after": list(after["limits"])}

    scope["changed"] = bool(reasons)
    return scope


def diff_evidence(before_doc: Any, after_doc: Any) -> dict[str, Any]:
    before = validate_top_level(before_doc, "before")
    after = validate_top_level(after_doc, "after")

    incomplete_reasons: list[dict[str, Any]] = []

    if before["parse_error"]:
        incomplete_reasons.append({"kind": "parse_error", "side": "before"})
    if after["parse_error"]:
        incomplete_reasons.append({"kind": "parse_error", "side": "after"})

    before_prov = _check_provenance(before, "before", verify_disk=False, incomplete_reasons=incomplete_reasons)
    after_prov = _check_provenance(after, "after", verify_disk=True, incomplete_reasons=incomplete_reasons)

    if after["limits"]:
        incomplete_reasons.append({"kind": "after_limits", "limits": list(after["limits"])})

    if before["focus"] != "" and len(before["functions"]) == 0:
        incomplete_reasons.append(
            {"kind": "focus_empty_match", "side": "before", "focus": before["focus"]}
        )
    if after["focus"] != "" and len(after["functions"]) == 0:
        incomplete_reasons.append(
            {"kind": "focus_empty_match", "side": "after", "focus": after["focus"]}
        )

    files = set(after_prov["files"])
    functions_diff = _roots(before, after, files, incomplete_reasons)
    races_diff = _roots(before, after, files, incomplete_reasons, race=True)

    scope_diff = _diff_scope(before, after, before_prov, after_prov, incomplete_reasons)

    before_findings = _validate_findings(before, "before", incomplete_reasons)
    after_findings = _validate_findings(after, "after", incomplete_reasons)

    if "arguments_changed" in scope_diff["reasons"] and before_findings:
        incomplete_reasons.append({"kind": "finding_configuration_changed"})
    complete = len(incomplete_reasons) == 0
    findings_diff = _diff_findings(before_findings, after_findings, complete)
    changed = scope_diff["changed"] or any(
        section.get(key) for section in (functions_diff, races_diff, findings_diff)
        for key in ("added", "removed", "changed", "ambiguous"))
    if changed:
        scope_diff["site_files"] = {"before": list(before_prov["files"]),
                                    "after": list(after_prov["files"])}

    status = "incomplete" if not complete else ("changed" if changed else "unchanged")

    return {
        "schema": DIFF_SCHEMA,
        "status": status,
        "complete": complete,
        "changed": changed,
        "incomplete_reasons": incomplete_reasons,
        "scope": scope_diff,
        "findings": findings_diff,
        "functions": functions_diff,
        "race_coverage": races_diff,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Emit a compact JSON delta between two cppcatch.evidence.v1 reports.",
        epilog="Run cppcatch --evidence with the same files and flags before and after editing. "
               "Only compare trusted reports. Current file paths are read to verify hashes. "
               "Exit 0 includes incomplete comparisons. Inspect status and incomplete_reasons. "
               "Invalid input exits 2.",
    )
    parser.add_argument("before", type=Path, help="Baseline cppcatch.evidence.v1 JSON file")
    parser.add_argument("after", type=Path, help="Current cppcatch.evidence.v1 JSON file")
    parser.add_argument("--pretty", action="store_true", help="Pretty-print JSON output")
    args = parser.parse_args(argv)

    try:
        before = load_evidence(args.before, "before")
        after = load_evidence(args.after, "after")
        result = diff_evidence(before, after)
    except InputError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if args.pretty:
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        print(json.dumps(result, separators=(",", ":"), ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
