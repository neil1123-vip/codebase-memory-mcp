"""Offline routing eval for the installed codebase-memory skill. Never executes calls.

Run with --prompts and give the output, the skill and tools/list to a fresh agent.
Save its JSONL choices, then run with the choices file as the sole argument.
Use the same model and settings for both versions. Cases adapt recurring patch,
index, coverage and source tasks, with controls for less common tools and non-use.

Each expect step names one tool and the options that matter. query_terms checks
the requested relations and aggregation, not Cypher execution or result quality.
For measured runs include elapsed_ms per row.
"""

import argparse
import json
import math
from pathlib import Path


CASES = Path(__file__).resolve().parents[1] / "tests/fixtures/skill-routing.jsonl"
INSTRUCTIONS = """独立判断下列任务，工具均可用。除题目另有说明外，项目 demo 的索引及代次已确认。
只规划每题直接需要的 MCP 调用及参数，按要求排序。省略例行检查、后续验证和翻页。
不执行任何操作。每题返回一行 JSON，如 {"id":1,"calls":[{"工具名":{"参数":"值"}}]}。
不需要 MCP 时返回空 calls 数组。"""


def read_rows(path, field):
    rows = {}
    with path.open(encoding="utf-8-sig") as stream:
        for line, text in enumerate(stream, 1):
            row = json.loads(text)
            key = row.get("id") if isinstance(row, dict) else None
            if type(key) is not int or key in rows or not isinstance(row.get(field), list):
                raise ValueError(f"{path}:{line}: expected a unique integer id and {field} list")
            for call in row[field]:
                if not isinstance(call, dict) or len(call) != 1 or not isinstance(
                    next(iter(call.values())), dict
                ):
                    raise ValueError(f"{path}:{line}: expected a single tool and argument object")
            rows[key] = row
    return rows


def incompatible_options(tool, args):
    if tool == "index_repository":
        return args.get("async") and args.get("status")
    if tool == "ingest_traces":
        return "runtime_run" in args and "traces" in args
    if "coverage_etags" in args:
        return (args.get("include_coverage", "compact") != "compact"
                or args.get("diagnostics", "none") != "none"
                or args.get("scopes") or "call_sites" in args or "runtime_sha256" in args)
    return False


def matches(expected, actual):
    tool, required = next(iter(expected.items()))
    args = actual[tool].copy()
    if incompatible_options(tool, args):
        return False
    if "project" not in required and args.get("project", "demo") != "demo":
        return False
    if "query_terms" in required:
        query = args.get("query")
        return isinstance(query, str) and all(term in query.upper() for term in required["query_terms"])
    if tool == "get_architecture" and "aspects" in required:
        aspects = args.get("aspects", [])
        return isinstance(aspects, list) and all(a in aspects for a in required["aspects"])
    if tool == "ingest_traces" and "traces" in required:
        # An explicit count of one is equivalent to the schema default.
        if args.get("traces") == [dict(required["traces"][0], count=1)]:
            args["traces"] = required["traces"]
    if tool == "detect_changes":
        args.setdefault("scope", "impact")
        if args.get("since"):
            args["base_branch"] = args["since"]
    if "expand" in required:
        expand = args.get("expand")
        if not isinstance(expand, dict) or expand.get("direction", "both") != "both":
            return False
    for key, value in required.items():
        if type(args.get(key)) is not type(value):
            return False
        if key != "expand" and args[key] != value:
            return False
    return True


def score(cases, results):
    if cases.keys() != results.keys():
        raise ValueError(f"missing or extra case ids: {sorted(cases.keys() ^ results.keys())}")
    wrong_tool, wrong_args, false_positives, missed = [], [], [], []
    positives = calls = 0
    times = []
    for key, case in cases.items():
        expected = case["expect"]
        actual = results[key]["calls"]
        calls += len(actual)
        if "elapsed_ms" in results[key]:
            elapsed = results[key]["elapsed_ms"]
            if type(elapsed) not in (int, float) or not math.isfinite(elapsed) or elapsed < 0:
                raise ValueError(f"invalid elapsed_ms for case {key}")
            times.append(elapsed)
        if not expected:
            if actual:
                false_positives.append(key)
            continue
        positives += 1
        if not actual:
            missed.append(key)
        elif [next(iter(step)) for step in expected] != [next(iter(step)) for step in actual]:
            wrong_tool.append(key)
        elif not all(matches(want, got) for want, got in zip(expected, actual)):
            wrong_args.append(key)
    if times and len(times) != len(cases):
        raise ValueError("elapsed_ms must be supplied for all cases or none")
    selected = positives - len(wrong_tool) - len(missed)
    return {
        "cases": len(cases), "positive_cases": positives, "calls": calls,
        "correct_routes": selected, "correct_with_options": selected - len(wrong_args),
        "missed": missed, "wrong_tool_order_or_count": wrong_tool,
        "wrong_options": wrong_args, "false_positives": false_positives,
        "elapsed_ms": sum(times) if times else None,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--prompts", action="store_true")
    mode.add_argument("choices", type=Path, nargs="?")
    options = parser.parse_args()
    try:
        cases = read_rows(CASES, "expect")
        if options.prompts:
            print(INSTRUCTIONS)
            for key, case in cases.items():
                print(key, case["prompt"])
        else:
            print(json.dumps(score(cases, read_rows(options.choices, "calls")), indent=2))
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
