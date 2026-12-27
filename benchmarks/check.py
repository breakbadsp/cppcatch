"""Offline acceptance tests for scoring, regression tracking and tool failures."""
from copy import deepcopy
from pathlib import Path
from subprocess import CompletedProcess, TimeoutExpired
from unittest.mock import patch
import json
import sys
import unittest

from corpora import Case, fixtures, juliet_target
from run import compare, measure, summary


class Benchmark(unittest.TestCase):
    def test_juliet_variants(self):
        for wide in (False, True):
            self.assertEqual(juliet_target("CWE415_Double_Free_01.cpp", wide), "CC003")
            for variant in ("31", "32", "34", "42"):
                self.assertEqual(juliet_target(f"CWE415_Double_Free_{variant}.cpp", wide),
                                 "CC003" if wide else None)
            self.assertEqual(juliet_target("CWE122_Overflow_01.cpp", wide),
                             "CC009" if wide else None)
            for name in ("CWE122_Overflow_42.cpp", "CWE415_Sample_01.c", "CWE401_Sample_43.cpp",
                         "CWE999_Unknown_01.cpp"):
                self.assertIsNone(juliet_target(name, wide))

    def setUp(self):
        self.case = Case("sample", "test.cpp", Path(__file__), labels=(
            (1, 4, "CC003", "bad"), (5, 8, "ok", "good"), (9, 12, "partial:opaque call", "gap")))
        self.data = dict(parse_error=False, functions=[
            dict(name=name, at=f"{__file__}:{line}:1", status="complete", reasons=[])
            for line, _, _, name in self.case.labels], findings=[])
        self.data["functions"][2].update(status="partial", reasons=["opaque call"])

    def result(self, rules):
        data = deepcopy(self.data)
        data["findings"] = [dict(rule=r, at=f"{__file__}:{n}:2") for n, r in rules]
        return CompletedProcess([], int(bool(rules)), json.dumps(data), "")

    def run_tool(self, *results):
        with patch("run.subprocess.run", side_effect=results):
            return measure("test", self.case, len(results), 1)

    def test_scoring(self):
        old = self.run_tool(self.result([(2, "CC003")]))
        self.assertEqual(summary([old])["precision"], 1)
        self.data["functions"][1].update(status="skipped", reasons=["limit"])
        bad = self.run_tool(self.result([(2, "CC001")]))
        score = summary([bad])
        self.assertEqual(score["counts"]["inconclusive_safe"], 1)
        self.assertEqual(score["counts"]["tn"], 0)
        self.assertEqual(score["recall"], 0)
        self.assertEqual(score["precision"], 0)
        self.assertEqual(score["counts"]["wrong_gap"], 0)
        self.assertEqual(sum(c["regression"] for c in compare({"units": [bad]}, {"units": [old]})), 2)
        bad["revision"] = "changed"
        with self.assertRaises(ValueError):
            compare({"units": [bad]}, {"units": [old]})

    def test_partial_finding(self):
        self.case.labels = ((9, 12, "partial:opaque call+CC001", "gap"),)
        hit = self.run_tool(self.result([(10, "CC001")]))
        self.assertEqual(summary([hit])["rules"]["CC001"]["tp"], 1)
        miss = self.run_tool(self.result([]))
        self.assertEqual(summary([miss])["counts"]["wrong_gap"], 1)
        self.assertEqual(summary([miss])["recall"], 0)

    def test_missing_specialization(self):
        self.data["functions"].append(self.data["functions"][0])
        before = self.run_tool(self.result([]))
        self.data["functions"].pop()
        after = self.run_tool(self.result([]))
        changes = compare({"units": [after]}, {"units": [before]})
        self.assertTrue(changes[0]["regression"])

    def test_unexpected_gap_warning(self):
        before = self.run_tool(self.result([(2, "CC003")]))
        after = self.run_tool(self.result([(2, "CC003"), (10, "CC001")]))
        group = summary([after])
        self.assertEqual(group["counts"].get("wrong_gap", 0), 1)
        self.assertEqual(group["rules"]["CC001"]["fp"], 1)
        self.assertEqual(group["precision"], 0.5)
        changes = compare({"units": [after]}, {"units": [before]})
        self.assertTrue(changes[0]["regression"])

    def test_mixed_specializations(self):
        good = self.data["functions"][1]
        self.data["functions"].insert(0, dict(good, status="partial", reasons=["gap"]))
        before = self.run_tool(self.result([]))
        self.data["functions"][0].update(status="skipped", reasons=["limit"])
        self.data["functions"].append(good)
        after = self.run_tool(self.result([]))
        self.assertEqual(after["labels"][1]["status"], "skipped")
        self.assertEqual(summary([after])["counts"]["tn"], 0)
        changes = compare({"units": [after]}, {"units": [before]})
        self.assertTrue(changes[0]["regression"])

    def test_target_scope(self):
        self.case.target = "CC003"
        row = self.run_tool(self.result([(2, "CC003"), (3, "CC001"), (6, "CC003"), (13, "CC005")]))
        counts = summary([row])["counts"]
        self.assertEqual([counts[k] for k in ("tp", "fp", "unlabelled", "incidental")], [1]*4)

    def test_failures(self):
        for result, reason in [(CompletedProcess([], -6, "", ""), "crash"),
                               (CompletedProcess([], 2, "", ""), "frontend"),
                               (CompletedProcess([], 0, "{}", ""), "malformed"),
                               (TimeoutExpired([], 1), "timeout"),
                               (self.result([(2, "CC003")]), "nondeterministic")]:
            row = self.run_tool(self.result([]), result)
            self.assertEqual(row["error"], reason)
            self.assertEqual(summary([row])["counts"]["tn"], 0)
        self.data["functions"].pop()
        self.assertEqual(self.run_tool(self.result([]))["error"], "missing function")

    def test_analyzer(self):
        for suite in ("fixtures", "bounds", "races"):
            with self.subTest(suite=suite):
                sample, = fixtures(suite)
                row = measure(binary, sample, 2, 30)
                self.assertNotIn("error", row)
                group = summary([row])
                self.assertEqual(group["precision"], 1)
                self.assertEqual(group["recall"], 1)
                self.assertEqual(group["counts"].get("wrong_gap", 0), 0)
                self.assertEqual(group["counts"].get("inconclusive_safe", 0), 0)
                self.assertEqual(group["counts"]["incidental"], 0)
                self.assertEqual(group["counts"]["unlabelled"], 0)
                for finding in row["report"]["findings"]:
                    if finding["rule"] == "CC010":
                        self.assertGreaterEqual(len(finding["notes"]), 2)
                        self.assertIn("conflicting", finding["notes"][0]["message"])


if __name__ == "__main__":
    binary = sys.argv.pop()
    unittest.main()
