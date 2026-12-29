#!/usr/bin/env python3
"""Self-contained unit and CLI tests for tools/evidence_diff.py."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "evidence_diff.py"
sys.path.insert(0, str(ROOT / "tools"))

import evidence_diff  # noqa: E402

ARGS_SHA_A = "a" * 64
ARGS_SHA_B = "b" * 64
OLD_FILE_SHA = "1" * 64


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_fn(
    name: str,
    file_path: Path | str,
    line: int = 10,
    col: int = 1,
    *,
    status: str = "complete",
    reasons: list[str] | None = None,
    paths: list[dict[str, Any]] | None = None,
    truncated: bool = False,
    observations: list[dict[str, Any]] | None = None,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    obj: dict[str, Any] = {
        "at": f"{file_path}:{line}:{col}",
        "name": name,
        "status": status,
        "reasons": list(reasons or []),
        "paths": list(paths or []),
        "truncated": truncated,
        "observations": list(observations or []),
    }
    if extra:
        obj.update(extra)
    return obj


def make_race(
    name: str,
    file_path: Path | str,
    line: int = 20,
    col: int = 1,
    *,
    status: str = "checked",
    reason: str = "",
    workers: int = 1,
    intervals: list[dict[str, Any]] | None = None,
    accesses: list[dict[str, Any]] | None = None,
    truncated: bool = False,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    obj: dict[str, Any] = {
        "name": name,
        "at": f"{file_path}:{line}:{col}",
        "status": status,
        "reason": reason,
        "workers": workers,
        "intervals": list(intervals or []),
        "accesses": list(accesses or []),
        "truncated": truncated,
    }
    if extra:
        obj.update(extra)
    return obj


def make_finding(
    rule: str,
    file_path: Path | str,
    line: int = 15,
    col: int = 3,
    *,
    message: str = "use after release",
    notes: list[dict[str, Any]] | None = None,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    obj: dict[str, Any] = {
        "rule": rule,
        "at": f"{file_path}:{line}:{col}",
        "message": message,
        "notes": list(notes if notes is not None else [{"at": f"{file_path}:12:3", "message": "released"}]),
    }
    if extra:
        obj.update(extra)
    return obj


def make_evidence(
    files: list[tuple[Path | str, str]],
    *,
    focus: str = "",
    parse_error: bool = False,
    arguments_sha256: str = ARGS_SHA_A,
    provenance_incomplete: bool = False,
    functions: list[dict[str, Any]] | None = None,
    race_coverage: list[dict[str, Any]] | None = None,
    findings: list[dict[str, Any]] | None = None,
    limits: list[str] | None = None,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    doc: dict[str, Any] = {
        "schema": "cppcatch.evidence.v1",
        "focus": focus,
        "parse_error": parse_error,
        "provenance": {
            "files": [{"path": str(p), "sha256": h} for p, h in files],
            "arguments_sha256": arguments_sha256,
            "incomplete": provenance_incomplete,
        },
        "functions": list(functions or []),
        "race_coverage": list(race_coverage or []),
        "findings": list(findings or []),
        "limits": list(limits or []),
    }
    if extra:
        doc.update(extra)
    return doc


def incomplete_kinds(report: dict[str, Any]) -> set[str]:
    return {item["kind"] for item in report["incomplete_reasons"]}


class EvidenceDiffTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name).resolve()
        self.src_a = self.dir / "a.cpp"
        self.src_b = self.dir / "b.cpp"
        self.sha_a = self._write_src(self.src_a, "int Foo() { return 1; }\n")
        self.sha_b = self._write_src(self.src_b, "int Bar() { return 2; }\n")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _write_src(self, path: Path, text: str) -> str:
        data = text.encode("utf-8")
        path.write_bytes(data)
        return sha256_bytes(data)

    def _run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(TOOL), *args],
            text=True,
            capture_output=True,
            timeout=15,
        )

    def _write_json(self, name: str, data: Any) -> Path:
        path = self.dir / name
        path.write_text(json.dumps(data), encoding="utf-8")
        return path

    def test_unchanged_with_historic_before_hash_and_line_shift(self) -> None:
        p1 = {"guards": [{"cond": "x>0"}], "events": [{"kind": "alloc", "at": "a.cpp:2:1"}], "truncated": False}
        p2 = {"guards": [{"cond": "x<=0"}], "events": [{"kind": "ret", "at": "a.cpp:4:1"}], "truncated": False}
        o1 = {"kind": "capture", "var": "x", "at": "a.cpp:3:5"}
        o2 = {"kind": "borrow", "var": "y", "at": "a.cpp:4:5"}

        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("ns::Foo", self.src_a, line=10, paths=[p1, p2], observations=[o1, o2])],
            race_coverage=[
                make_race(
                    "ns::Foo",
                    self.src_a,
                    line=10,
                    workers=2,
                    intervals=[{"id": 1}, {"id": 2}],
                    accesses=[{"loc": "a.cpp:5:1", "write": True}, {"loc": "a.cpp:6:1", "write": False}],
                )
            ],
            extra={"producer": "cppcatch-test"},
        )
        # Reordered paths/observations/intervals/accesses, shifted function line, uppercase sha256.
        after = make_evidence(
            [(self.src_a, self.sha_a.upper())],
            functions=[make_fn("ns::Foo", self.src_a, line=42, paths=[p2, p1], observations=[o2, o1])],
            race_coverage=[
                make_race(
                    "ns::Foo",
                    self.src_a,
                    line=42,
                    workers=2,
                    intervals=[{"id": 2}, {"id": 1}],
                    accesses=[{"loc": "a.cpp:6:1", "write": False}, {"loc": "a.cpp:5:1", "write": True}],
                )
            ],
            extra={"producer": "cppcatch-test-2"},
        )

        res = evidence_diff.diff_evidence(before, after)
        self.assertEqual(res["schema"], "cppcatch.evidence_diff.v1")
        self.assertEqual(res["status"], "unchanged")
        self.assertTrue(res["complete"])
        self.assertFalse(res["changed"])
        self.assertEqual(res["incomplete_reasons"], [])
        self.assertFalse(res["scope"]["changed"])
        self.assertEqual(res["scope"]["files"]["modified"], [str(self.src_a)])
        self.assertEqual(res["functions"]["unchanged_count"], 1)
        self.assertEqual(res["race_coverage"]["unchanged_count"], 1)
        # No safety or pass claims anywhere in top-level status/keys.
        serialized = json.dumps(res).lower()
        for forbidden in ('"safe"', '"pass"', '"clean"', '"fixed"'):
            self.assertNotIn(forbidden, serialized)

    def test_ownership_paths_and_observations_minimal_diff(self) -> None:
        keep_path = {"guards": [], "events": [{"kind": "alloc", "at": "a.cpp:1:1"}], "truncated": False}
        old_path = {
            "guards": [],
            "events": [{"kind": "alloc", "at": "a.cpp:2:1"}, {"kind": "free", "at": "a.cpp:3:1"}],
            "truncated": False,
        }
        # Reordered events inside path MUST be detected as a change!
        new_path = {
            "guards": [],
            "events": [{"kind": "free", "at": "a.cpp:3:1"}, {"kind": "alloc", "at": "a.cpp:2:1"}],
            "truncated": False,
        }
        keep_obs = {"kind": "capture", "var": "a", "at": "a.cpp:1:1"}
        new_obs = {"kind": "capture", "var": "b", "by": "ref", "at": "a.cpp:2:2"}

        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Foo", self.src_a, paths=[keep_path, old_path], observations=[keep_obs])],
        )
        after = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a, paths=[keep_path, new_path], observations=[keep_obs, new_obs])],
        )

        res = evidence_diff.diff_evidence(before, after)
        self.assertEqual(res["status"], "changed")
        self.assertTrue(res["complete"])
        self.assertTrue(res["changed"])
        self.assertEqual(len(res["functions"]["changed"]), 1)
        fn_delta = res["functions"]["changed"][0]
        self.assertEqual(fn_delta["reasons"], ["paths_changed", "observations_changed"])
        # Minimal diff: keep_path and keep_obs omitted.
        self.assertEqual(fn_delta["paths"], {"removed": [old_path], "added": [new_path]})
        self.assertEqual(fn_delta["observations"], {"removed": [], "added": [new_obs]})

    def test_literal_abbreviated_at_comparison_in_nested_objects(self) -> None:
        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[
                make_fn(
                    "Foo",
                    self.src_a,
                    paths=[{"guards": [{"at": "@0:4:1", "when": "c"}], "events": [{"at": "@0:5:2", "op": "alloc"}], "truncated": False}],
                    observations=[{"kind": "capture", "mode": "scalar_copy", "at": "a.cpp:5:2"}],
                )
            ],
        )
        after = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[
                make_fn(
                    "Foo",
                    self.src_a,
                    paths=[{"guards": [{"at": "@0:4:1", "when": "c"}], "events": [{"at": "@1:5:2", "op": "alloc"}], "truncated": False}],
                    observations=[{"kind": "capture", "mode": "scalar_copy", "at": "a.cpp:6:2"}],
                )
            ],
        )
        res = evidence_diff.diff_evidence(before, after)
        self.assertEqual(res["status"], "changed")
        self.assertTrue(res["complete"])
        self.assertEqual(res["functions"]["changed"][0]["reasons"], ["paths_changed", "observations_changed"])

    def test_unknown_obligation_vs_capture_observation(self) -> None:
        # Capture observation WITHOUT unknown or WITH empty unknown string must stay complete.
        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[
                make_fn(
                    "Foo",
                    self.src_a,
                    observations=[{"kind": "capture", "var": "x"}, {"kind": "borrow", "unknown": ""}],
                )
            ],
        )
        after_ok = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[
                make_fn(
                    "Foo",
                    self.src_a,
                    observations=[{"kind": "capture", "var": "x"}, {"kind": "borrow", "unknown": ""}],
                )
            ],
        )
        res_ok = evidence_diff.diff_evidence(before, after_ok)
        self.assertEqual(res_ok["status"], "unchanged")
        self.assertTrue(res_ok["complete"])

        # Observation WITH non-empty unknown string MUST fail closed.
        after_unk = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[
                make_fn(
                    "Foo",
                    self.src_a,
                    observations=[
                        {"kind": "capture", "var": "x"},
                        {"kind": "call", "unknown": "opaque callback ownership"},
                    ],
                )
            ],
        )
        res_unk = evidence_diff.diff_evidence(before, after_unk)
        self.assertEqual(res_unk["status"], "incomplete")
        self.assertFalse(res_unk["complete"])
        self.assertIn("unknown_obligation", incomplete_kinds(res_unk))

    def test_coverage_missing_definition_degradation_and_improvement(self) -> None:
        before_complete = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Foo", self.src_a, status="complete", reasons=[])],
        )
        after_partial = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a, status="partial", reasons=["missing_definition"])],
        )
        res_deg = evidence_diff.diff_evidence(before_complete, after_partial)
        self.assertEqual(res_deg["status"], "incomplete")
        self.assertFalse(res_deg["complete"])
        self.assertIn("function_incomplete", incomplete_kinds(res_deg))
        fn_d = res_deg["functions"]["changed"][0]
        self.assertEqual(fn_d["reasons"], ["status_changed", "coverage_degraded", "reasons_changed"])
        self.assertEqual(fn_d["coverage_reasons"], {"removed": [], "added": ["missing_definition"]})

        # Improvement: before partial -> after complete should be changed & complete.
        before_partial = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Foo", self.src_a, status="partial", reasons=["missing_definition"])],
        )
        after_complete = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a, status="complete", reasons=[])],
        )
        res_imp = evidence_diff.diff_evidence(before_partial, after_complete)
        self.assertEqual(res_imp["status"], "changed")
        self.assertTrue(res_imp["complete"])
        self.assertEqual(res_imp["functions"]["changed"][0]["reasons"], ["status_changed", "reasons_changed"])

    def test_truncation_function_path_and_race_fail_closed(self) -> None:
        base_before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Foo", self.src_a)],
            race_coverage=[make_race("Foo", self.src_a)],
        )
        # Function truncated
        after_fn_trunc = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a, truncated=True)],
            race_coverage=[make_race("Foo", self.src_a)],
        )
        r1 = evidence_diff.diff_evidence(base_before, after_fn_trunc)
        self.assertEqual(r1["status"], "incomplete")
        self.assertIn("function_truncated", incomplete_kinds(r1))

        # Path truncated (fn.truncated still False)
        after_path_trunc = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[
                make_fn("Foo", self.src_a, paths=[{"guards": [], "events": [], "truncated": True}])
            ],
            race_coverage=[make_race("Foo", self.src_a)],
        )
        r2 = evidence_diff.diff_evidence(base_before, after_path_trunc)
        self.assertEqual(r2["status"], "incomplete")
        self.assertIn("path_truncated", incomplete_kinds(r2))

        # Race truncated
        after_race_trunc = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a)],
            race_coverage=[make_race("Foo", self.src_a, truncated=True)],
        )
        r3 = evidence_diff.diff_evidence(base_before, after_race_trunc)
        self.assertEqual(r3["status"], "incomplete")
        self.assertIn("race_truncated", incomplete_kinds(r3))

    def test_race_workers_accesses_unsupported_and_removed(self) -> None:
        a1 = {"var": "g", "op": "read", "at": "a.cpp:22:3"}
        a2 = {"var": "g", "op": "write", "at": "a.cpp:25:3"}
        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Run", self.src_a)],
            race_coverage=[make_race("Run", self.src_a, workers=1, accesses=[a1])],
        )
        after_changed = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Run", self.src_a)],
            race_coverage=[make_race("Run", self.src_a, workers=2, accesses=[a1, a2])],
        )
        r_chg = evidence_diff.diff_evidence(before, after_changed)
        self.assertEqual(r_chg["status"], "changed")
        self.assertTrue(r_chg["complete"])
        rc_d = r_chg["race_coverage"]["changed"][0]
        self.assertEqual(rc_d["reasons"], ["workers_changed", "accesses_changed"])
        self.assertEqual(rc_d["workers"], {"before": 1, "after": 2})
        self.assertEqual(rc_d["accesses"], {"removed": [], "added": [a2]})

        # Unsupported race fails closed.
        after_unsup = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Run", self.src_a)],
            race_coverage=[make_race("Run", self.src_a, status="unsupported", reason="dynamic_thread")],
        )
        r_unsup = evidence_diff.diff_evidence(before, after_unsup)
        self.assertEqual(r_unsup["status"], "incomplete")
        self.assertIn("race_unsupported", incomplete_kinds(r_unsup))
        self.assertIn("coverage_degraded", r_unsup["race_coverage"]["changed"][0]["reasons"])

        # Removed race entry fails closed.
        after_lost = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Run", self.src_a)],
            race_coverage=[],
        )
        r_lost = evidence_diff.diff_evidence(before, after_lost)
        self.assertEqual(r_lost["status"], "incomplete")
        self.assertIn("lost_race_coverage", incomplete_kinds(r_lost))
        self.assertEqual(len(r_lost["race_coverage"]["removed"]), 1)

    def test_function_and_race_ambiguity_conservative_and_cross_file_unique(self) -> None:
        # Same name in different files is NOT ambiguous.
        before_two_files = make_evidence(
            [(self.src_a, OLD_FILE_SHA), (self.src_b, OLD_FILE_SHA)],
            functions=[make_fn("Helper", self.src_a), make_fn("Helper", self.src_b)],
        )
        after_two_files = make_evidence(
            [(self.src_a, self.sha_a), (self.src_b, self.sha_b)],
            functions=[make_fn("Helper", self.src_a), make_fn("Helper", self.src_b)],
        )
        r_ok = evidence_diff.diff_evidence(before_two_files, after_two_files)
        self.assertEqual(r_ok["status"], "unchanged")
        self.assertTrue(r_ok["complete"])
        self.assertEqual(r_ok["functions"]["unchanged_count"], 2)

        # Duplicate (name, file) overloads in same file -> conservative fail closed!
        before_overloads = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Over", self.src_a, line=1), make_fn("Over", self.src_a, line=5)],
            race_coverage=[make_race("Over", self.src_a, line=1), make_race("Over", self.src_a, line=5)],
        )
        after_overloads = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Over", self.src_a, line=1), make_fn("Over", self.src_a, line=5)],
            race_coverage=[make_race("Over", self.src_a, line=1), make_race("Over", self.src_a, line=5)],
        )
        r_amb = evidence_diff.diff_evidence(before_overloads, after_overloads)
        self.assertEqual(r_amb["status"], "incomplete")
        self.assertFalse(r_amb["complete"])
        self.assertIn("ambiguous_function", incomplete_kinds(r_amb))
        self.assertIn("ambiguous_race", incomplete_kinds(r_amb))
        self.assertEqual(len(r_amb["functions"]["ambiguous"]), 1)
        self.assertEqual(len(r_amb["race_coverage"]["ambiguous"]), 1)

    def test_findings_added_changed_vanished_and_unverified(self) -> None:
        f_old = make_finding("CC001", self.src_a, line=15, message="use after release")
        f_shifted = make_finding(
            "CC001",
            self.src_a,
            line=18,
            message="use after release",
            notes=[{"at": f"{self.src_a}:14:3", "message": "released"}],
        )
        f_new = make_finding("CC010", self.src_a, line=30, message="data race")

        # 1. Shifted location/notes -> findings.changed (not vanished)
        r_shift = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)], findings=[f_old]),
            make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_a)], findings=[f_shifted, f_new]),
        )
        self.assertEqual(r_shift["status"], "changed")
        self.assertTrue(r_shift["complete"])
        self.assertEqual(len(r_shift["findings"]["changed"]), 1)
        self.assertEqual(r_shift["findings"]["changed"][0]["reasons"], ["location_changed", "notes_changed"])
        self.assertEqual(r_shift["findings"]["added"], [f_new])
        self.assertEqual(r_shift["findings"]["removed"], [])
        self.assertFalse(r_shift["findings"]["vanished_unverified"])

        # 2. Vanished finding with complete evidence -> removed with unverified=False, status=changed
        r_rem_ok = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)], findings=[f_old]),
            make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_a)], findings=[]),
        )
        self.assertEqual(r_rem_ok["status"], "changed")
        self.assertTrue(r_rem_ok["complete"])
        self.assertEqual(len(r_rem_ok["findings"]["removed"]), 1)
        self.assertFalse(r_rem_ok["findings"]["removed"][0]["unverified"])
        self.assertFalse(r_rem_ok["findings"]["vanished_unverified"])

        # 3. Vanished finding with INCOMPLETE evidence (partial function) -> unverified=True!
        r_rem_inc = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)], findings=[f_old]),
            make_evidence(
                [(self.src_a, self.sha_a)],
                functions=[make_fn("Foo", self.src_a, status="partial", reasons=["missing_definition"])],
                findings=[],
            ),
        )
        self.assertEqual(r_rem_inc["status"], "incomplete")
        self.assertFalse(r_rem_inc["complete"])
        self.assertTrue(r_rem_inc["findings"]["vanished_unverified"])
        self.assertTrue(r_rem_inc["findings"]["removed"][0]["unverified"])

    def test_stale_and_missing_current_files_fail_closed(self) -> None:
        before = make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)])
        after = make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_a)])

        # Modify on-disk file AFTER after.json was recorded -> stale!
        self._write_src(self.src_a, "int Foo() { return 999; }\n")
        r_stale = evidence_diff.diff_evidence(before, after)
        self.assertEqual(r_stale["status"], "incomplete")
        self.assertIn("stale_current_file", incomplete_kinds(r_stale))

        # Delete on-disk file -> missing!
        self.src_a.unlink()
        r_missing = evidence_diff.diff_evidence(before, after)
        self.assertEqual(r_missing["status"], "incomplete")
        self.assertIn("missing_current_file", incomplete_kinds(r_missing))

    def test_scope_config_focus_and_limits(self) -> None:
        # 1. Relative focus empty match fails closed even when both before and after match nothing!
        before_rel = make_evidence([(self.src_a, OLD_FILE_SHA)], focus="rel/a.cpp", functions=[])
        after_rel = make_evidence([(self.src_a, self.sha_a)], focus="rel/a.cpp", functions=[])
        r_rel = evidence_diff.diff_evidence(before_rel, after_rel)
        self.assertEqual(r_rel["status"], "incomplete")
        self.assertIn("focus_empty_match", incomplete_kinds(r_rel))

        # 2. Focus narrowed from all ("") to "Foo" fails closed.
        before_all = make_evidence([(self.src_a, OLD_FILE_SHA)], focus="", functions=[make_fn("Foo", self.src_a)])
        after_nar = make_evidence([(self.src_a, self.sha_a)], focus="Foo", functions=[make_fn("Foo", self.src_a)])
        r_nar = evidence_diff.diff_evidence(before_all, after_nar)
        self.assertEqual(r_nar["status"], "incomplete")
        self.assertIn("scope_narrowed_or_shifted", incomplete_kinds(r_nar))
        self.assertIn("focus_changed", r_nar["scope"]["reasons"])
        self.assertEqual(r_nar["scope"]["focus"], {"before": "", "after": "Foo"})

        # 3. Focus widened from "Foo" to all ("") -> explicit scope change, complete if nothing lost.
        r_wide = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], focus="Foo", functions=[make_fn("Foo", self.src_a)]),
            make_evidence(
                [(self.src_a, self.sha_a)],
                focus="",
                functions=[make_fn("Foo", self.src_a), make_fn("Bar", self.src_a, line=30)],
            ),
        )
        self.assertEqual(r_wide["status"], "changed")
        self.assertTrue(r_wide["complete"])
        self.assertIn("focus_changed", r_wide["scope"]["reasons"])

        # 4. Arguments changed -> explicit config change.
        r_args = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], arguments_sha256=ARGS_SHA_A, functions=[make_fn("Foo", self.src_a)]),
            make_evidence([(self.src_a, self.sha_a)], arguments_sha256=ARGS_SHA_B, functions=[make_fn("Foo", self.src_a)]),
        )
        self.assertEqual(r_args["status"], "changed")
        self.assertTrue(r_args["complete"])
        self.assertIn("arguments_changed", r_args["scope"]["reasons"])
        self.assertEqual(r_args["scope"]["arguments_sha256"], {"before": ARGS_SHA_A, "after": ARGS_SHA_B})

        # 5. Lost provenance file fails closed.
        r_lost_file = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA), (self.src_b, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)]),
            make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_a)]),
        )
        self.assertEqual(r_lost_file["status"], "incomplete")
        self.assertIn("lost_provenance_files", incomplete_kinds(r_lost_file))
        self.assertEqual(r_lost_file["scope"]["files"]["removed"], [str(self.src_b)])

        # 6. Parse error and after limits fail closed.
        r_parse = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)]),
            make_evidence([(self.src_a, self.sha_a)], parse_error=True, functions=[make_fn("Foo", self.src_a)]),
        )
        self.assertEqual(r_parse["status"], "incomplete")
        self.assertIn("parse_error", incomplete_kinds(r_parse))

        r_lim = evidence_diff.diff_evidence(
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)]),
            make_evidence([(self.src_a, self.sha_a)], limits=["budget_exceeded"], functions=[make_fn("Foo", self.src_a)]),
        )
        self.assertEqual(r_lim["status"], "incomplete")
        self.assertIn("after_limits", incomplete_kinds(r_lim))
        self.assertIn("limits_changed", r_lim["scope"]["reasons"])

    def test_malformed_current_evidence_fails_closed(self) -> None:
        valid_before = make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)])

        # Empty provenance.files
        r_empty = evidence_diff.diff_evidence(valid_before, make_evidence([], functions=[]))
        self.assertEqual(r_empty["status"], "incomplete")
        self.assertIn("no_provenance_files", incomplete_kinds(r_empty))

        # Relative provenance path & bad sha256
        bad_prov = make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_a)])
        bad_prov["provenance"]["files"] = [{"path": "relative.cpp", "sha256": "xyz"}]
        r_prov = evidence_diff.diff_evidence(valid_before, bad_prov)
        self.assertEqual(r_prov["status"], "incomplete")
        self.assertIn("malformed_evidence", incomplete_kinds(r_prov))

        # Untracked function file
        untracked = make_evidence([(self.src_a, self.sha_a)], functions=[make_fn("Foo", self.src_b)])
        r_untr = evidence_diff.diff_evidence(valid_before, untracked)
        self.assertEqual(r_untr["status"], "incomplete")
        self.assertIn("untracked_current_file", incomplete_kinds(r_untr))

        # Unknown function status / bad at / bool workers
        bad_entries = make_evidence([(self.src_a, self.sha_a)])
        bad_entries["functions"] = [make_fn("Foo", self.src_a, status="bogus")]
        bad_entries["race_coverage"] = [make_race("Foo", self.src_a, workers=True)]  # type: ignore[arg-type]
        bad_entries["findings"] = [{"rule": "", "at": "", "message": 123, "notes": "bad"}]
        r_bad = evidence_diff.diff_evidence(valid_before, bad_entries)
        self.assertEqual(r_bad["status"], "incomplete")
        self.assertIn("malformed_evidence", incomplete_kinds(r_bad))

        # provenance.incomplete = True
        inc_prov = make_evidence([(self.src_a, self.sha_a)], provenance_incomplete=True, functions=[make_fn("Foo", self.src_a)])
        r_inc = evidence_diff.diff_evidence(valid_before, inc_prov)
        self.assertEqual(r_inc["status"], "incomplete")
        self.assertIn("provenance_incomplete", incomplete_kinds(r_inc))

    def test_extra_keys_changed_handles_bool_vs_int(self) -> None:
        before = make_evidence(
            [(self.src_a, OLD_FILE_SHA)],
            functions=[make_fn("Foo", self.src_a, extra={"flag": True})],
        )
        after = make_evidence(
            [(self.src_a, self.sha_a)],
            functions=[make_fn("Foo", self.src_a, extra={"flag": 1})],
        )
        res = evidence_diff.diff_evidence(before, after)
        self.assertEqual(res["status"], "changed")
        self.assertEqual(res["functions"]["changed"][0]["reasons"], ["extra_changed"])
        self.assertEqual(res["functions"]["changed"][0]["extra"], {"before": {"flag": True}, "after": {"flag": 1}})

    def test_cli_exit_codes_and_compact_output(self) -> None:
        before_path = self._write_json(
            "before.json",
            make_evidence([(self.src_a, OLD_FILE_SHA)], functions=[make_fn("Foo", self.src_a)]),
        )
        after_path = self._write_json(
            "after.json",
            make_evidence(
                [(self.src_a, self.sha_a)],
                functions=[make_fn("Foo", self.src_a)],
                findings=[make_finding("CC001", self.src_a)],
            ),
        )

        # Valid changed report (even with new finding!) exits 0 and emits single-line compact JSON.
        ok = self._run_cli(str(before_path), str(after_path))
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertEqual(len(ok.stdout.strip().splitlines()), 1)
        payload = json.loads(ok.stdout)
        self.assertEqual(payload["status"], "changed")
        self.assertEqual(len(payload["findings"]["added"]), 1)

        # --pretty emits multi-line JSON and exits 0.
        pretty = self._run_cli("--pretty", str(before_path), str(after_path))
        self.assertEqual(pretty.returncode, 0, pretty.stderr)
        self.assertGreater(len(pretty.stdout.strip().splitlines()), 5)
        self.assertEqual(json.loads(pretty.stdout), payload)

        # Missing file -> exit 2.
        missing = self._run_cli(str(self.dir / "nope.json"), str(after_path))
        self.assertEqual(missing.returncode, 2)
        self.assertTrue(missing.stderr.strip())

        # Invalid JSON -> exit 2.
        bad_json = self.dir / "bad.json"
        bad_json.write_text("{not json", encoding="utf-8")
        r_bad = self._run_cli(str(bad_json), str(after_path))
        self.assertEqual(r_bad.returncode, 2)

        # NaN constant in JSON -> exit 2.
        nan_json = self.dir / "nan.json"
        nan_json.write_text('{"schema":"cppcatch.evidence.v1","x":NaN}', encoding="utf-8")
        r_nan = self._run_cli(str(nan_json), str(after_path))
        self.assertEqual(r_nan.returncode, 2)

        # Wrong schema -> exit 2.
        wrong_schema = self._write_json("wrong_schema.json", {"schema": "cppcatch.evidence.v99"})
        r_ws = self._run_cli(str(wrong_schema), str(after_path))
        self.assertEqual(r_ws.returncode, 2)

        # Non-object root -> exit 2.
        arr_json = self._write_json("arr.json", [])
        r_arr = self._run_cli(str(arr_json), str(after_path))
        self.assertEqual(r_arr.returncode, 2)

        # Wrong top-level key type (parse_error int instead of bool) -> exit 2.
        bad_type = make_evidence([(self.src_a, self.sha_a)])
        bad_type["parse_error"] = 1
        bad_type_path = self._write_json("bad_type.json", bad_type)
        r_bt = self._run_cli(str(before_path), str(bad_type_path))
        self.assertEqual(r_bt.returncode, 2)

        # Wrong arg count -> exit 2.
        r_args = self._run_cli(str(before_path))
        self.assertEqual(r_args.returncode, 2)


if __name__ == "__main__":
    unittest.main()
