"""Regression checks for offline tool choices, including the observed tag conflict."""

import runpy
import unittest
from pathlib import Path


evaluation = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/eval-skill.py"))
cases = evaluation["read_rows"](evaluation["CASES"], "expect")


class RoutingTest(unittest.TestCase):
    def test_missing_targets_and_conflicting_options(self):
        start_and_poll = {"index_repository": {"repo_path": "/work/demo", "async": True, "status": True}}
        wrong = {
            15: {"query_graph": {}},
            17: {"search_graph": {"name_pattern": "^cbm_gbuf_merge$", "expand": {"direction": "outbound"}}},
            18: {"trace_path": {"direction": "inbound", "depth": 1, "include_tests": True,
                                "include_evidence": True}},
            21: {"get_code_snippet": {"qualified_name": "other", "focus_line": 3456, "context_mode": "block"}},
            26: {"check_index_coverage": {"paths": ["src/pipeline/pass_parallel.c"],
                                          "diagnostics": "summary", "coverage_etags": []}},
            28: {"check_index_coverage": {"paths": ["src/store/store.c"],
                                          "coverage_etags": [], "include_coverage": "full"}},
            30: start_and_poll,
            31: start_and_poll,
            33: {"manage_adr": {"mode": "get"}},
            35: {"ingest_traces": {"project": "demo", "label": "smoke", "runtime_run": {},
                                   "traces": [{"path": ["demo.A", "demo.B"]}]}},
        }
        for key, call in wrong.items():
            with self.subTest(key=key):
                self.assertFalse(evaluation["matches"](cases[key]["expect"][0], call))

    def test_separate_misses_order_options_and_unwanted_calls(self):
        results = {
            1: {"calls": [{"detect_changes": {"since": "HEAD"}}]},
            4: {"calls": [{"detect_changes": {"base_branch": "HEAD", "scope": "tests"}}]},
            5: {"calls": [{"detect_changes": {"scope": "impact"}}]},
            7: {"calls": []},
            26: {"calls": [{"check_index_coverage": {"paths": ["src/pipeline/pass_parallel.c"],
                                                     "diagnostics": "summary"}}]},
            36: {"calls": [{"search_code": {"pattern": "codebase-memory-mcp"}}]},
        }
        subset = {key: cases[key] for key in results}
        report = evaluation["score"](subset, results)
        self.assertEqual(report["correct_with_options"], 2)
        self.assertEqual(report["wrong_options"], [4])
        self.assertEqual(report["wrong_tool_order_or_count"], [5])
        self.assertEqual(report["missed"], [7])
        self.assertEqual(report["false_positives"], [36])
        with self.assertRaises(ValueError):
            evaluation["score"](cases, results)


if __name__ == "__main__":
    unittest.main()
