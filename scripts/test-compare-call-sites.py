#!/usr/bin/env python3
"""Standard-library regression tests for compare-call-sites.py."""

from collections import Counter
from contextlib import closing
import hashlib
import importlib.util
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest


WORKSPACE = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location(
    "compare_call_sites", Path(__file__).with_name("compare-call-sites.py")
)
TOOL = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TOOL)
HASH = hashlib.sha256(b"unchanged source").hexdigest()


def site(index=0, category="unresolved", target="", reference=False, located=True, caller="p.f"):
    return {
        "rel_path": "src/unit.ts", "site_index": index,
        "start_byte": index * 3 if located else 0,
        "end_byte": index * 3 + 2 if located else 0,
        "origin": 0, "is_reference": int(reference), "leaf": f"fn{index}",
        "caller_qn": caller, "category": "call_reference" if reference else category,
        "target_qn": target, "reason": "fixture", "strategy": "graph_calls" if target else "fixture",
    }


class SnapshotTests(unittest.TestCase):
    def setUp(self):
        temporary_root = WORKSPACE / ".tmp-resolution-tests"
        temporary_root.mkdir(exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix=".tmp-call-sites-test-", dir=temporary_root)
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)

    def database(self, name, sites=None, digest=HASH, generation="g1", semantic=28,
                 compiler=None, root="/repo", project="p"):
        path = self.directory / f"{name}.sqlite"
        sites = [site()] if sites is None else sites
        counts = Counter(row["category"] for row in sites if not row["is_reference"])
        references = sum(row["is_reference"] for row in sites)
        unlocated_calls = sum(not row["is_reference"] and row["start_byte"] == row["end_byte"]
                              for row in sites)
        unlocated_refs = sum(row["is_reference"] and row["start_byte"] == row["end_byte"]
                             for row in sites)
        summary = {
            "version": 1, "counts_complete": unlocated_calls + unlocated_refs == 0,
            "analysis_limited": False, "observed_invocations": len(sites) - references,
            "call_references": references, **{key: counts[key] for key in TOOL.CATEGORIES},
            "unlocated_invocations": unlocated_calls, "unlocated_references": unlocated_refs,
        }
        with closing(sqlite3.connect(path)) as db, db:
            db.executescript("""
                CREATE TABLE projects(name TEXT PRIMARY KEY,indexed_at TEXT,root_path TEXT);
                CREATE TABLE file_hashes(project TEXT,rel_path TEXT,sha256 TEXT,
                    PRIMARY KEY(project,rel_path));
                CREATE TABLE index_coverage_meta(project TEXT PRIMARY KEY,generation TEXT,
                    index_mode TEXT,recording_status TEXT,coverage_version INTEGER,
                    hash_records_complete INTEGER,unresolved_calls_complete INTEGER);
                CREATE TABLE index_coverage(project TEXT,rel_path TEXT,kind TEXT,detail TEXT,
                    PRIMARY KEY(project,rel_path,kind));
                CREATE TABLE call_site_files(project TEXT,rel_path TEXT,source_hash TEXT,
                    counts_complete INTEGER,analysis_limited INTEGER,PRIMARY KEY(project,rel_path));
                CREATE TABLE call_sites(project TEXT,rel_path TEXT,site_index INTEGER,
                    start_byte INTEGER,end_byte INTEGER,origin INTEGER,is_reference INTEGER,
                    leaf TEXT,caller_qn TEXT,category TEXT,target_qn TEXT,reason TEXT,strategy TEXT,
                    PRIMARY KEY(project,rel_path,site_index));
            """)
            db.execute("INSERT INTO projects VALUES(?,?,?)", (project, generation, root))
            # The manifest digest deliberately differs from the raw source SHA.
            db.execute("INSERT INTO file_hashes VALUES(?,?,?)",
                       (project, "src/unit.ts", hashlib.sha256(b"semantic manifest").hexdigest()))
            db.execute("INSERT INTO index_coverage_meta VALUES(?,?,?,?,?,?,?)",
                       (project, generation, "full", "complete", semantic, 1, 1))
            db.execute("INSERT INTO index_coverage VALUES(?,?,?,?)",
                       (project, "src/unit.ts", "call_summary", json.dumps(summary)))
            if compiler is not None:
                db.execute("INSERT INTO index_coverage VALUES(?,?,?,?)",
                           (project, "@compiler", "compiler_facts", json.dumps(compiler)))
            db.execute("INSERT INTO call_site_files VALUES(?,?,?,?,?)",
                       (project, "src/unit.ts", digest, summary["counts_complete"], False))
            db.executemany("INSERT INTO call_sites VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                           ((project, *(row[key] for key in TOOL.SITE_COLUMNS)) for row in sites))
        return path

    def export(self, name, **kwargs):
        output = self.directory / f"{name}.jsonl"
        TOOL.export_snapshot(self.database(name, **kwargs), kwargs.get("project", "p"), output)
        return output

    def records(self, path):
        with path.open(encoding="utf-8") as source:
            return [json.loads(line) for line in source]

    def compare(self, before, after):
        output = self.directory / "comparison.jsonl"
        TOOL.compare_snapshots(before, after, output)
        return self.records(output)

    def test_export_and_compare_more_than_sample_limit(self):
        before = self.export("before", sites=[site(i) for i in range(1300)])
        records = self.records(before)
        self.assertEqual(records[0]["site_count"], 1300)
        self.assertEqual(sum(row["type"] == "site" for row in records), 1300)
        self.assertEqual(records[-1]["site_index"], 1299)
        comparison = self.compare(before, before)
        self.assertEqual(comparison[-1]["invocations"], {"still_unknown": 1300})
        self.assertEqual(sum(row["type"] == "site_comparison" for row in comparison), 1300)

    def test_classification_migration_is_not_internal_gain(self):
        before = self.export("before", sites=[site(0), site(1), site(2, "dynamic_callable")])
        after = self.export("after", sites=[
            site(0, "external_dependency", "__cbm_lib.Route.abort"),
            site(1), site(2, "dynamic_callable"),
        ])
        summary = self.compare(before, after)[-1]
        self.assertEqual(summary["invocations"], {
            "external_identified": 1, "still_unknown": 1, "still_dynamic": 1,
        })
        self.assertNotIn("internal_added", summary["invocations"])

    def test_internal_target_change_is_only_a_candidate(self):
        before = self.export("before", sites=[
            site(0, "internal_resolved", "p.Old.run"),
            site(1, "external_dependency", "lib.old"),
        ])
        after = self.export("after", sites=[
            site(0, "internal_resolved", "p.New.run"),
            site(1, "external_dependency", "lib.new"),
        ])
        records = self.compare(before, after)
        sites = [row for row in records if row["type"] == "site_comparison"]
        self.assertEqual(sites[0]["event"], "internal_target_changed")
        self.assertTrue(sites[0]["review_candidate"])
        self.assertEqual(sites[1]["event"], "external_target_changed")
        self.assertFalse(sites[1]["review_candidate"])
        self.assertNotIn("internal_added", records[-1]["invocations"])

    def test_changed_hash_does_not_match_identical_spans(self):
        before = self.export("before")
        after = self.export("after", sites=[site(0, "internal_resolved", "p.target")],
                            digest=hashlib.sha256(b"changed source").hexdigest())
        records = self.compare(before, after)
        self.assertEqual(records[1]["event"], "source_changed")
        self.assertFalse(records[1]["comparable"])
        self.assertFalse(any(row["type"] == "site_comparison" for row in records))
        self.assertEqual(records[-1]["incomparable_before"]["invocations"], 1)
        self.assertEqual(records[-1]["invocations"], {})

    def test_missing_table_old_database_fails_atomically(self):
        database = self.database("legacy")
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("DROP TABLE call_sites")
        output = self.directory / "keep.jsonl"
        output.write_text("keep", encoding="utf-8")
        with self.assertRaisesRegex(TOOL.SnapshotError, "schema"):
            TOOL.export_snapshot(database, "p", output)
        self.assertEqual(output.read_text(encoding="utf-8"), "keep")
        self.assertEqual(list(self.directory.glob(".tmp-call-sites-*")), [])

    def test_references_are_counted_separately(self):
        before = self.export("before", sites=[site(reference=True), site(1)])
        after = self.export("after", sites=[
            site(reference=True), site(1, "internal_resolved", "p.target"),
        ])
        records = self.compare(before, after)
        self.assertEqual(records[-1]["invocations"], {"internal_added": 1})
        self.assertEqual(records[-1]["references"], {"reference_unchanged": 1})

    def test_unlocated_caller_is_part_of_identity_but_never_a_gain(self):
        before = self.export("before", sites=[site(located=False, caller="p.one")])
        after = self.export("after", sites=[site(
            category="external_dependency", target="lib.fn", located=False, caller="p.two"
        )])
        records = self.compare(before, after)
        self.assertFalse(records[0]["before"]["counts_complete"])
        sites = [row for row in records if row["type"] == "site_comparison"]
        self.assertEqual(len(sites), 2)
        self.assertTrue(all(row["event"] == "unlocated" and not row["comparable"] for row in sites))
        self.assertEqual(records[-1]["invocations"], {"unlocated": 2})

    def test_context_and_semantic_changes_are_annotated(self):
        before = self.export("before", compiler={"go": {"context": {"digest": "old"}}})
        after = self.export("after", generation="g2", semantic=29,
                            compiler={"go": {"context": {"digest": "new"}}})
        records = self.compare(before, after)
        self.assertTrue(records[0]["semantic_version_changed"])
        self.assertTrue(records[0]["compiler_context_changed"])
        self.assertEqual(records[-1]["invocations"], {"still_unknown": 1})

    def test_empty_file_and_stdout_cli(self):
        database = self.database("empty_file", sites=[])
        snapshot = self.directory / "empty_file.jsonl"
        command = [sys.executable, "-B", str(Path(TOOL.__file__))]
        exported = subprocess.run(
            [*command, "export", str(database), "--project", "p", "--output", str(snapshot)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(exported.returncode, 0, exported.stderr)
        compared = subprocess.run(
            [*command, "compare", str(snapshot), str(snapshot)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(compared.returncode, 0, compared.stderr)
        records = [json.loads(line) for line in compared.stdout.splitlines()]
        self.assertEqual(records[-1]["invocations"], {})
        self.assertEqual(records[-1]["files"], {"unchanged_source": 1})

    def test_duplicate_identity_is_rejected(self):
        duplicate = site()
        duplicate["site_index"] = 1
        database = self.database("duplicate", sites=[site(), duplicate])
        with self.assertRaisesRegex(TOOL.SnapshotError, "duplicate site identity"):
            TOOL.export_snapshot(database, "p", self.directory / "duplicate.jsonl")

    def test_empty_leaf_unknown_exports_and_compares_by_exact_span(self):
        unnamed = site(category="unclassified")
        unnamed["leaf"] = ""
        before = self.export("before", sites=[unnamed])
        self.assertEqual(self.records(before)[-1]["leaf"], "")
        records = self.compare(before, before)
        compared = [row for row in records if row["type"] == "site_comparison"]
        self.assertEqual(len(compared), 1)
        self.assertEqual(compared[0]["event"], "still_unknown")
        self.assertTrue(compared[0]["comparable"])
        self.assertFalse(compared[0]["review_candidate"])
        self.assertEqual(records[-1]["invocations"], {"still_unknown": 1})

    def test_empty_leaf_does_not_turn_target_or_spelling_changes_into_gains(self):
        unnamed = site(category="unclassified")
        unnamed["leaf"] = ""
        before = self.export("before", sites=[unnamed])
        resolved = site(category="internal_resolved", target="p.target")
        resolved["leaf"] = ""
        after = self.export("unnamed_target", sites=[resolved])
        records = self.compare(before, after)
        compared = [row for row in records if row["type"] == "site_comparison"]
        self.assertEqual(compared[0]["event"], "unnamed_target_candidate")
        self.assertTrue(compared[0]["review_candidate"])
        self.assertNotIn("internal_added", records[-1]["invocations"])
        named = [site(category="internal_resolved", target="p.target"),
                 site(1, "internal_resolved", "p.other")]
        named[1]["start_byte"], named[1]["end_byte"] = 0, 2
        after = self.export("named_targets", sites=named)
        records = self.compare(before, after)
        compared = [row for row in records if row["type"] == "site_comparison"]
        self.assertEqual(len(compared), 3)
        self.assertTrue(all(row["event"] == "site_identity_changed" and
                            not row["comparable"] and row["review_candidate"] for row in compared))
        self.assertNotIn("internal_added", records[-1]["invocations"])

    def test_empty_leaf_still_rejects_malformed_text_and_duplicate_identity(self):
        output = self.directory / "keep.jsonl"
        output.write_text("keep", encoding="utf-8")
        for index, leaf in enumerate((None, b"not-text", "bad\x00leaf")):
            with self.subTest(leaf=leaf):
                malformed = site()
                malformed["leaf"] = leaf
                database = self.database(f"malformed_leaf{index}", sites=[malformed])
                with self.assertRaisesRegex(TOOL.SnapshotError, "leaf: expected"):
                    TOOL.export_snapshot(database, "p", output)
                self.assertEqual(output.read_text(encoding="utf-8"), "keep")
        with self.assertRaisesRegex(TOOL.SnapshotError, "leaf: expected"):
            TOOL.validate_site(dict(site(), source_hash=HASH, leaf=12))
        first = site()
        first["leaf"] = ""
        duplicate = dict(first, site_index=1, caller_qn="p.other")
        database = self.database("duplicate_empty", sites=[first, duplicate])
        with self.assertRaisesRegex(TOOL.SnapshotError, "duplicate site identity"):
            TOOL.export_snapshot(database, "p", output)
        self.assertEqual(output.read_text(encoding="utf-8"), "keep")

    def test_invalid_metadata_summary_hash_and_orphans_fail(self):
        mutations = [
            "DELETE FROM index_coverage_meta",
            "UPDATE projects SET indexed_at='stale'",
            "UPDATE index_coverage_meta SET unresolved_calls_complete=0",
            "DELETE FROM index_coverage WHERE kind='call_summary'",
            "UPDATE call_site_files SET source_hash='invalid'",
            "DELETE FROM file_hashes",
            "UPDATE call_sites SET is_reference=1",
            "UPDATE call_sites SET category='dynamic_callable'",
            "UPDATE call_sites SET rel_path='missing.ts'",
            "UPDATE call_sites SET site_index=8",
        ]
        output = self.directory / "keep.jsonl"
        output.write_text("keep", encoding="utf-8")
        for index, statement in enumerate(mutations):
            with self.subTest(statement=statement):
                database = self.database(f"invalid{index}")
                with closing(sqlite3.connect(database)) as db, db:
                    db.execute(statement)
                with self.assertRaises(TOOL.SnapshotError):
                    TOOL.export_snapshot(database, "p", output)
                self.assertEqual(output.read_text(encoding="utf-8"), "keep")
                self.assertEqual(list(self.directory.glob(".tmp-call-sites-*")), [])

    def test_truncated_snapshot_and_root_project_mismatch_fail(self):
        before = self.export("before")
        after = self.export("after")
        lines = after.read_text(encoding="utf-8").splitlines()
        after.write_text("\n".join(lines[:-1]) + "\n", encoding="utf-8")
        output = self.directory / "keep.jsonl"
        output.write_text("keep", encoding="utf-8")
        with self.assertRaisesRegex(TOOL.SnapshotError, "totals"):
            TOOL.compare_snapshots(before, after, output)
        self.assertEqual(output.read_text(encoding="utf-8"), "keep")
        for name, kwargs in (("root", {"root": "/different"}), ("project", {"project": "other"})):
            with self.subTest(name=name):
                after = self.export(name, **kwargs)
                with self.assertRaisesRegex(TOOL.SnapshotError, "differ"):
                    TOOL.compare_snapshots(before, after, output)


if __name__ == "__main__":
    unittest.main()
