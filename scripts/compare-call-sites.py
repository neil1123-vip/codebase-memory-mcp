#!/usr/bin/env python3
"""Export complete call-site snapshots and compare unchanged source with bounded RAM.

Requires the complete call_site_files/call_sites schema; legacy and zero-file
baselines fail explicitly. Partial analysis is exported with its completeness
flags. Unlocated sites and changed-source files never count as resolved gains.
Only Python's standard library is used.
"""

import argparse
from collections import Counter
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import sys
import tempfile


FORMAT = "cbm-call-sites"
FORMAT_VERSION = 1
CATEGORIES = (
    "internal_resolved", "external_dependency", "unresolved",
    "dynamic_callable", "unclassified",
)
SITE_COLUMNS = (
    "rel_path", "site_index", "start_byte", "end_byte", "origin",
    "is_reference", "leaf", "caller_qn", "category", "target_qn",
    "reason", "strategy",
)
SUMMARY_COUNTS = (
    "observed_invocations", "call_references", *CATEGORIES,
    "unlocated_invocations", "unlocated_references",
)
SHA256 = re.compile(r"[0-9a-fA-F]{64}\Z")


class SnapshotError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise SnapshotError(message)


def integer(value, name):
    require(type(value) is int and value >= 0, f"{name}: expected nonnegative integer")
    return value


def text(value, name, allow_empty=False):
    require(isinstance(value, str) and (allow_empty or value) and "\x00" not in value,
            f"{name}: expected {'possibly empty ' if allow_empty else ''}text")
    return value


def boolean(value, name):
    require(type(value) is bool or type(value) is int and value in (0, 1),
            f"{name}: expected boolean")
    return bool(value)


def source_hash(value):
    require(isinstance(value, str) and SHA256.fullmatch(value), "invalid raw source SHA-256")
    return value.lower()


def summary_counts(summary):
    require(isinstance(summary, dict), "call_summary must be an object")
    require(type(summary.get("version")) is int and summary["version"] == 1,
            "unsupported call_summary version")
    counts = {key: integer(summary.get(key), f"call_summary.{key}") for key in SUMMARY_COUNTS}
    require(sum(counts[key] for key in CATEGORIES) == counts["observed_invocations"],
            "call_summary invocation categories do not sum to the total")
    boolean(summary.get("counts_complete"), "call_summary.counts_complete")
    boolean(summary.get("analysis_limited"), "call_summary.analysis_limited")
    return counts


def validate_file(record):
    text(record.get("rel_path"), "rel_path")
    record["source_hash"] = source_hash(record.get("source_hash"))
    record["counts_complete"] = boolean(record.get("counts_complete"), "counts_complete")
    record["analysis_limited"] = boolean(record.get("analysis_limited"), "analysis_limited")
    summary = record.get("summary")
    summary_counts(summary)
    require(record["counts_complete"] == bool(summary["counts_complete"]) and
            record["analysis_limited"] == bool(summary["analysis_limited"]),
            f"{record['rel_path']}: file flags disagree with call_summary")
    return record


def validate_site(record):
    text(record.get("rel_path"), "rel_path")
    record["source_hash"] = source_hash(record.get("source_hash"))
    for key in ("site_index", "start_byte", "end_byte", "origin"):
        integer(record.get(key), key)
    require(record["origin"] in (0, 1), "unsupported source origin")
    require(record["end_byte"] >= record["start_byte"], "reversed call-site span")
    record["is_reference"] = boolean(record.get("is_reference"), "is_reference")
    text(record.get("leaf"), "leaf", allow_empty=True)
    for key in ("caller_qn", "target_qn", "reason", "strategy"):
        record[key] = text(record.get(key) or "", key, allow_empty=True)
    category = record.get("category")
    require(category == "call_reference" if record["is_reference"] else category in CATEGORIES,
            "reference/category mismatch")
    if category in ("internal_resolved", "external_dependency"):
        text(record["target_qn"], "resolved target_qn")
    else:
        require(not record["target_qn"], "unknown/reference site has a resolved target")
    return record


def validate_meta(meta):
    require(meta.get("type") == "meta" and meta.get("format") == FORMAT and
            meta.get("format_version") == FORMAT_VERSION, "unsupported snapshot format")
    for key in ("project", "root", "generation", "index_mode"):
        text(meta.get(key), f"meta.{key}")
    integer(meta.get("semantic_version"), "meta.semantic_version")
    require(meta["semantic_version"] > 0, "missing semantic version")
    require(meta.get("recording_status") == "complete", "coverage recording is not complete")
    require(meta.get("hash_records_complete") is True and
            meta.get("unresolved_calls_complete") is True,
            "hash/call-site capture metadata is incomplete")
    require(meta.get("storage_complete") is True, "snapshot storage is incomplete")
    require(isinstance(meta.get("compiler_context"), (dict, type(None))),
            "invalid compiler context")
    require("compiler_context" in meta, "missing compiler context")
    require(integer(meta.get("file_count"), "meta.file_count") > 0,
            "zero-file baselines are unsupported")
    integer(meta.get("site_count"), "meta.site_count")
    boolean(meta.get("counts_complete"), "meta.counts_complete")
    boolean(meta.get("analysis_limited"), "meta.analysis_limited")
    return meta


def dump_line(output, record):
    output.write(json.dumps(record, ensure_ascii=True, separators=(",", ":"), allow_nan=False))
    output.write("\n")


@contextmanager
def atomic_output(destination):
    target = Path(destination).resolve()
    handle = tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", newline="\n", prefix=".tmp-call-sites-",
        dir=target.parent, delete=False,
    )
    temporary = Path(handle.name)
    try:
        with handle:
            yield handle
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, target)
    finally:
        temporary.unlink(missing_ok=True)


def batched(cursor):
    while True:
        rows = cursor.fetchmany(512)
        if not rows:
            return
        yield from rows


def require_tables(connection):
    columns = {
        "projects": ("name", "indexed_at", "root_path"),
        "file_hashes": ("project", "rel_path"),
        "index_coverage_meta": (
            "project", "generation", "index_mode", "recording_status", "coverage_version",
            "hash_records_complete", "unresolved_calls_complete",
        ),
        "index_coverage": ("project", "rel_path", "kind", "detail"),
        "call_site_files": (
            "project", "rel_path", "source_hash", "counts_complete", "analysis_limited",
        ),
        "call_sites": ("project", *SITE_COLUMNS),
    }
    for table, expected in columns.items():
        actual = {row[1] for row in connection.execute(f'PRAGMA table_info("{table}")')}
        require(set(expected) <= actual,
                f"missing complete call-site schema: {table} (reindex with a current binary)")


def file_totals(connection, table, where="", parameters=()):
    return connection.execute(
        f"SELECT COUNT(*),COALESCE(MIN(counts_complete),1),"
        f"COALESCE(MAX(analysis_limited),0) FROM {table} {where}", parameters
    ).fetchone()


def validate_site_counts(connection, file_record, where, parameters):
    counts = summary_counts(file_record["summary"])
    row = connection.execute(
        "SELECT COUNT(*),COALESCE(SUM(is_reference=0),0),"
        "COALESCE(SUM(is_reference=1),0),"
        "COALESCE(SUM(is_reference=0 AND end_byte<=start_byte),0),"
        "COALESCE(SUM(is_reference=1 AND end_byte<=start_byte),0),"
        "MIN(site_index),MAX(site_index),COUNT(DISTINCT site_index) FROM call_sites " + where,
        parameters
    ).fetchone()
    expected = (counts["observed_invocations"], counts["call_references"],
                counts["unlocated_invocations"], counts["unlocated_references"])
    require(tuple(row[1:5]) == expected, f"{file_record['rel_path']}: site/summary count mismatch")
    require(row[0] == row[7] and (row[0] == 0 or row[5] == 0 and row[6] == row[0] - 1),
            f"{file_record['rel_path']}: site_index is not contiguous from zero")
    category_counts = dict(connection.execute(
        "SELECT category,COUNT(*) FROM call_sites " + where +
        " AND is_reference=0 GROUP BY category", parameters
    ))
    require(all(category_counts.get(key, 0) == counts[key] for key in CATEGORIES) and
            all(key in CATEGORIES for key in category_counts),
            f"{file_record['rel_path']}: site/summary category mismatch")
    require(file_record["counts_complete"] ==
            (counts["unlocated_invocations"] + counts["unlocated_references"] == 0),
            f"{file_record['rel_path']}: incomplete-position flag mismatch")


def export_snapshot(database, project, output):
    database = Path(database).resolve()
    require(database != Path(output).resolve(), "output must not overwrite the source database")
    connection = sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)
    connection.row_factory = sqlite3.Row
    try:
        connection.execute("PRAGMA query_only=ON")
        connection.execute("BEGIN")
        require_tables(connection)
        project_row = connection.execute(
            "SELECT indexed_at,root_path FROM projects WHERE name=?", (project,)
        ).fetchone()
        require(project_row is not None, f"project not found: {project}")
        coverage = connection.execute(
            "SELECT * FROM index_coverage_meta WHERE project=?", (project,)
        ).fetchone()
        require(coverage is not None, "missing coverage metadata")
        require(project_row["indexed_at"] == coverage["generation"],
                "project and coverage generations disagree")
        compiler = connection.execute(
            "SELECT detail FROM index_coverage WHERE project=? AND kind='compiler_facts'",
            (project,),
        )
        compiler_row = compiler.fetchone()
        compiler_context = json.loads(compiler_row[0]) if compiler_row else None
        require(compiler.fetchone() is None, "multiple compiler context records")
        missing = connection.execute(
            "SELECT rel_path FROM index_coverage WHERE project=? AND kind='call_summary' "
            "EXCEPT SELECT rel_path FROM call_site_files WHERE project=?", (project, project)
        ).fetchone()
        extra = connection.execute(
            "SELECT rel_path FROM call_site_files WHERE project=? EXCEPT "
            "SELECT rel_path FROM index_coverage WHERE project=? AND kind='call_summary'",
            (project, project),
        ).fetchone()
        require(missing is None and extra is None, "summary and call_site_files sets disagree")
        orphan = connection.execute(
            "SELECT s.rel_path FROM call_sites s LEFT JOIN call_site_files f ON "
            "s.project=f.project AND s.rel_path=f.rel_path "
            "WHERE s.project=? AND f.rel_path IS NULL LIMIT 1", (project,)
        ).fetchone()
        require(orphan is None, "site belongs to an absent call_site_files record")
        missing_hash = connection.execute(
            "SELECT f.rel_path FROM call_site_files f LEFT JOIN file_hashes h ON "
            "h.project=f.project AND h.rel_path=f.rel_path "
            "WHERE f.project=? AND h.rel_path IS NULL LIMIT 1", (project,)
        ).fetchone()
        require(missing_hash is None, "call-site file is absent from the source manifest")
        file_count, complete, limited = file_totals(
            connection, "call_site_files", "WHERE project=?", (project,)
        )
        site_count = connection.execute(
            "SELECT COUNT(*) FROM call_sites WHERE project=?", (project,)
        ).fetchone()[0]
        meta = validate_meta({
            "type": "meta", "format": FORMAT, "format_version": FORMAT_VERSION,
            "project": project, "root": project_row["root_path"],
            "generation": coverage["generation"], "semantic_version": coverage["coverage_version"],
            "index_mode": coverage["index_mode"], "recording_status": coverage["recording_status"],
            "hash_records_complete": boolean(coverage["hash_records_complete"], "hash_records_complete"),
            "unresolved_calls_complete": boolean(
                coverage["unresolved_calls_complete"], "unresolved_calls_complete"
            ),
            "storage_complete": True, "counts_complete": bool(complete),
            "analysis_limited": bool(limited), "compiler_context": compiler_context,
            "file_count": file_count, "site_count": site_count,
        })
        files = connection.execute(
            "SELECT f.*,c.detail FROM call_site_files f JOIN index_coverage c ON "
            "c.project=f.project AND c.rel_path=f.rel_path AND c.kind='call_summary' "
            "WHERE f.project=? ORDER BY f.rel_path", (project,)
        )
        with atomic_output(output) as destination:
            dump_line(destination, meta)
            for row in batched(files):
                file_record = validate_file({
                    "type": "file", "rel_path": row["rel_path"], "source_hash": row["source_hash"],
                    "counts_complete": row["counts_complete"],
                    "analysis_limited": row["analysis_limited"], "summary": json.loads(row["detail"]),
                })
                validate_site_counts(connection, file_record, "WHERE project=? AND rel_path=?",
                                     (project, row["rel_path"]))
                duplicate = connection.execute(
                    "SELECT 1 FROM call_sites WHERE project=? AND rel_path=? GROUP BY "
                    "start_byte,end_byte,origin,is_reference,leaf,"
                    "CASE WHEN end_byte<=start_byte THEN COALESCE(caller_qn,'') ELSE '' END "
                    "HAVING COUNT(*)>1 LIMIT 1", (project, row["rel_path"])
                ).fetchone()
                require(duplicate is None, f"{row['rel_path']}: duplicate site identity")
                dump_line(destination, file_record)
                sites = connection.execute(
                    "SELECT " + ",".join(SITE_COLUMNS) + " FROM call_sites "
                    "WHERE project=? AND rel_path=? ORDER BY site_index", (project, row["rel_path"])
                )
                for site in batched(sites):
                    record = dict(site)
                    record.update(type="site", source_hash=file_record["source_hash"])
                    dump_line(destination, validate_site(record))
        return meta
    finally:
        connection.close()


def create_spool(connection):
    connection.executescript("""
        PRAGMA temp_store=FILE;
        PRAGMA cache_size=-8192;
        CREATE TABLE files (
            side INTEGER, rel_path TEXT, source_hash TEXT, counts_complete INTEGER,
            analysis_limited INTEGER, payload TEXT, PRIMARY KEY(side,rel_path)
        );
        CREATE TABLE call_sites (
            side INTEGER, rel_path TEXT, source_hash TEXT, site_index INTEGER,
            start_byte INTEGER, end_byte INTEGER, origin INTEGER, is_reference INTEGER,
            leaf TEXT, unlocated_caller TEXT, category TEXT, payload TEXT,
            PRIMARY KEY(side,rel_path,site_index),
            UNIQUE(side,rel_path,source_hash,start_byte,end_byte,origin,
                   is_reference,leaf,unlocated_caller)
        );
    """)


def load_snapshot(connection, path, side):
    meta = None
    with open(path, encoding="utf-8") as source:
        for line_number, line in enumerate(source, 1):
            try:
                record = json.loads(line)
                require(isinstance(record, dict), "record must be an object")
                if meta is None:
                    meta = validate_meta(record)
                    continue
                kind = record.get("type")
                if kind == "file":
                    validate_file(record)
                    connection.execute("INSERT INTO files VALUES(?,?,?,?,?,?)", (
                        side, record["rel_path"], record["source_hash"],
                        record["counts_complete"], record["analysis_limited"], json.dumps(record),
                    ))
                elif kind == "site":
                    validate_site(record)
                    connection.execute("INSERT INTO call_sites VALUES(?,?,?,?,?,?,?,?,?,?,?,?)", (
                        side, record["rel_path"], record["source_hash"], record["site_index"],
                        record["start_byte"], record["end_byte"], record["origin"],
                        record["is_reference"], record["leaf"],
                        record["caller_qn"] if record["end_byte"] <= record["start_byte"] else "",
                        record["category"], json.dumps(record),
                    ))
                else:
                    raise SnapshotError("unexpected record type")
            except (ValueError, sqlite3.IntegrityError) as error:
                raise SnapshotError(f"{path}:{line_number}: {error}") from error
    require(meta is not None, f"{path}: empty snapshot")
    count, complete, limited = file_totals(connection, "files", "WHERE side=?", (side,))
    sites = connection.execute("SELECT COUNT(*) FROM call_sites WHERE side=?", (side,)).fetchone()[0]
    require((count, sites, bool(complete), bool(limited)) ==
            (meta["file_count"], meta["site_count"], meta["counts_complete"], meta["analysis_limited"]),
            f"{path}: snapshot totals/flags disagree (possibly truncated)")
    orphan = connection.execute(
        "SELECT s.rel_path FROM call_sites s LEFT JOIN files f ON "
        "s.side=f.side AND s.rel_path=f.rel_path AND s.source_hash=f.source_hash "
        "WHERE s.side=? AND f.rel_path IS NULL LIMIT 1", (side,)
    ).fetchone()
    require(orphan is None, f"{path}: site has no matching file/hash")
    for row in connection.execute("SELECT payload FROM files WHERE side=?", (side,)):
        record = json.loads(row[0])
        validate_site_counts(connection, record, "WHERE side=? AND rel_path=?",
                             (side, record["rel_path"]))
    connection.commit()
    return meta


def site_key(record):
    return (
        record["start_byte"], record["end_byte"], record["origin"],
        record["is_reference"], record["leaf"],
        record["caller_qn"] if record["end_byte"] <= record["start_byte"] else "",
    )


def site_event(before, after):
    site = after or before
    if site["end_byte"] <= site["start_byte"]:
        return "unlocated"
    if site["is_reference"]:
        unchanged = before is not None and after is not None and all(
            before[key] == after[key] for key in
            ("category", "target_qn", "caller_qn", "reason", "strategy")
        )
        return "reference_added" if not before else (
            "reference_removed" if not after else
            "reference_unchanged" if unchanged else "reference_changed"
        )
    if not site["leaf"] and (
        before and before["target_qn"] or after and after["target_qn"]
    ) and (
        before is None or after is None or
        before["category"] != after["category"] or before["target_qn"] != after["target_qn"]
    ):
        return "unnamed_target_candidate"
    if after is None:
        return "internal_removed" if before["category"] == "internal_resolved" else "site_removed"
    category = after["category"]
    previous = before["category"] if before else None
    if category == "internal_resolved":
        if previous != category:
            return "internal_added"
        return "internal_unchanged" if before["target_qn"] == after["target_qn"] else (
            "internal_target_changed"
        )
    if previous == "internal_resolved":
        return "internal_lost"
    if category == "external_dependency":
        if previous != category:
            return "external_identified"
        return "external_unchanged" if before["target_qn"] == after["target_qn"] else (
            "external_target_changed"
        )
    if category == "dynamic_callable":
        return "still_dynamic" if previous == category else "became_dynamic"
    return "still_unknown" if previous in ("unresolved", "unclassified") else "became_unknown"


def merge_sites(connection, rel_path):
    query = ("SELECT payload FROM call_sites WHERE side=? AND rel_path=? "
             "ORDER BY start_byte,end_byte,origin,is_reference,leaf,unlocated_caller")
    before = (json.loads(row[0]) for row in connection.execute(query, (0, rel_path)))
    after = (json.loads(row[0]) for row in connection.execute(query, (1, rel_path)))
    left, right = next(before, None), next(after, None)
    while left is not None or right is not None:
        if right is None or left is not None and site_key(left) < site_key(right):
            yield left, None
            left = next(before, None)
        elif left is None or site_key(right) < site_key(left):
            yield None, right
            right = next(after, None)
        else:
            yield left, right
            left, right = next(before, None), next(after, None)


def write_comparison(connection, before_meta, after_meta, destination):
    dump_line(destination, {
        "type": "comparison_meta", "format": FORMAT, "format_version": FORMAT_VERSION,
        "project": before_meta["project"], "root": before_meta["root"],
        "before": before_meta, "after": after_meta,
        "semantic_version_changed": before_meta["semantic_version"] != after_meta["semantic_version"],
        "compiler_context_changed": before_meta["compiler_context"] != after_meta["compiler_context"],
        "target_changes_are_candidates": True,
    })
    totals = {"files": Counter(), "invocations": Counter(), "references": Counter(),
              "incomparable_before": Counter(), "incomparable_after": Counter()}
    files = connection.execute(
        "SELECT rel_path FROM files GROUP BY rel_path ORDER BY rel_path"
    )
    for path_row in files:
        rel_path = path_row[0]
        pair = [connection.execute(
            "SELECT payload FROM files WHERE side=? AND rel_path=?", (side, rel_path)
        ).fetchone() for side in (0, 1)]
        before, after = [json.loads(row[0]) if row else None for row in pair]
        event = "added" if before is None else "removed" if after is None else (
            "unchanged_source" if before["source_hash"] == after["source_hash"] else "source_changed"
        )
        totals["files"][event] += 1
        comparable = event == "unchanged_source"
        dump_line(destination, {
            "type": "file_comparison", "rel_path": rel_path, "event": event,
            "comparable": comparable, "before": before, "after": after,
        })
        if not comparable:
            for name, record in (("incomparable_before", before), ("incomparable_after", after)):
                if record:
                    totals[name]["invocations"] += record["summary"]["observed_invocations"]
                    totals[name]["references"] += record["summary"]["call_references"]
            continue
        for left, right in merge_sites(connection, rel_path):
            site = right or left
            event = site_event(left, right)
            if event != "unlocated" and (left is None or right is None):
                # A missing spelling cannot identify a replacement among equal-span carriers.
                renamed = connection.execute(
                    "SELECT 1 FROM call_sites WHERE side=? AND rel_path=? AND source_hash=? "
                    "AND start_byte=? AND end_byte=? AND origin=? AND is_reference=? "
                    "AND (leaf='' OR ?='') LIMIT 1",
                    (0 if left is None else 1, rel_path, site["source_hash"],
                     site["start_byte"], site["end_byte"], site["origin"],
                     site["is_reference"], site["leaf"]),
                ).fetchone()
                if renamed is not None:
                    event = "site_identity_changed"
            group = "references" if site["is_reference"] else "invocations"
            totals[group][event] += 1
            dump_line(destination, {
                "type": "site_comparison", "rel_path": rel_path,
                "source_hash": site["source_hash"], "kind": group,
                "event": event, "comparable": event not in ("unlocated", "site_identity_changed"),
                "review_candidate": event in (
                    "internal_target_changed", "unnamed_target_candidate", "site_identity_changed"
                ),
                "analysis_limited": before["analysis_limited"] or after["analysis_limited"],
                "before": left, "after": right,
            })
    dump_line(destination, {"type": "comparison_summary", **{
        name: dict(counts) for name, counts in totals.items()
    }})


def compare_snapshots(before, after, output=None):
    if output:
        require(Path(output).resolve() not in (Path(before).resolve(), Path(after).resolve()),
                "comparison output must not overwrite an input snapshot")
    with tempfile.TemporaryDirectory(prefix=".tmp-call-sites-", dir=Path.cwd()) as temporary:
        connection = sqlite3.connect(Path(temporary) / "spool.sqlite")
        try:
            create_spool(connection)
            before_meta = load_snapshot(connection, before, 0)
            after_meta = load_snapshot(connection, after, 1)
            require(before_meta["project"] == after_meta["project"], "snapshot projects differ")
            require(before_meta["root"] == after_meta["root"], "snapshot roots differ")
            if output:
                with atomic_output(output) as destination:
                    write_comparison(connection, before_meta, after_meta, destination)
            else:
                rendered = Path(temporary) / "comparison.jsonl"
                with rendered.open("w", encoding="utf-8", newline="\n") as destination:
                    write_comparison(connection, before_meta, after_meta, destination)
                with rendered.open(encoding="utf-8") as source:
                    shutil.copyfileobj(source, sys.stdout, length=65536)
        finally:
            connection.close()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="command", required=True)
    export = subcommands.add_parser("export", help="export a validated complete site snapshot")
    export.add_argument("database")
    export.add_argument("--project", required=True)
    export.add_argument("--output", required=True)
    compare = subcommands.add_parser("compare", help="compare two exported JSONL snapshots")
    compare.add_argument("before")
    compare.add_argument("after")
    compare.add_argument("--output")
    arguments = parser.parse_args(argv)
    try:
        if arguments.command == "export":
            export_snapshot(arguments.database, arguments.project, arguments.output)
        else:
            compare_snapshots(arguments.before, arguments.after, arguments.output)
    except (SnapshotError, sqlite3.Error, OSError, ValueError) as error:
        parser.exit(1, f"error: {error}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
