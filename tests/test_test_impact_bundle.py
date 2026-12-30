"""Exercise the verified cache with real Git history and an offline producer."""

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch


spec = importlib.util.spec_from_file_location("bundle", sys.argv[1])
bundle = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bundle)
REPO = "DeusData/codebase-memory-mcp"
PLATFORM = "linux-x86_64-clang21"


def record(sha, run_id, **extra):
    return {"id": run_id, "head_sha": sha, "head_branch": "main", "conclusion": "success",
            "status": "completed", "event": "workflow_dispatch", "run_started_at": "2026-12-28T00:00:00Z",
            "repository": {"full_name": REPO}, "head_repository": {"full_name": REPO}, **extra}


def write_artifact(out, sha, revision, *, invalid=None):
    out.mkdir()
    graph = out / ".codebase-memory"
    graph.mkdir()
    payload = b"test compressed bytes"
    (graph / "graph.db.zst").write_bytes(payload)
    (graph / "artifact.json").write_text(json.dumps({"compressed_size": len(payload)}), encoding="utf-8")
    cov = out / "coverage"
    cov.mkdir()
    receipt = {
        "schema": "cbm.test_impact.artifact.v1",
        "commit": sha,
        "platform": PLATFORM,
        **{key: hashlib.sha256(revision.encode()).hexdigest()
           for key in ("graph_sha256", "graph_content_sha256", "graph_topology_sha256")},
        "coverage": {"oldest_observation_at": 1798416000, "compatibility_sha256": "e" * 64},
    }
    for file, key in (("functions.tsv", "functions_sha256"), ("tests.tsv", "tests_sha256"),
                      ("meta.json", "metadata_sha256")):
        data = file.encode()
        receipt["coverage"][key] = hashlib.sha256(data).hexdigest()
        (cov / file).write_bytes(data)
    if invalid == "platform":
        receipt["platform"] = "another-platform"
    if invalid == "corrupt":
        (cov / "tests.tsv").write_bytes(b"corrupt")
    if invalid == "graph":
        (graph / "graph.db.zst").write_bytes(b"?" * len(payload))
    (out / "receipt.json").write_text(json.dumps(receipt), encoding="utf-8")


def test():
    with tempfile.TemporaryDirectory(prefix="cbm-bundle-contract-") as tmp:
        root = Path(tmp).resolve()
        repo = root / "repo with spaces"
        cache = root / "cache with spaces"
        gh = root / "gh.exe"
        gh.touch()
        repo.mkdir()
        command = [bundle.GIT, "-C", repo]
        env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        env.update(GIT_AUTHOR_NAME="Fixture", GIT_AUTHOR_EMAIL="fixture@example.invalid",
                   GIT_COMMITTER_NAME="Fixture", GIT_COMMITTER_EMAIL="fixture@example.invalid")
        subprocess.run([*command, "init", "-q", "-b", "main"], env=env, check=True)
        tree = subprocess.check_output([*command, "mktree"], env=env, input=b"").strip().decode()
        old = subprocess.check_output([*command, "commit-tree", tree, "-m", "old"], env=env).strip().decode()
        new = subprocess.check_output([*command, "commit-tree", tree, "-p", old, "-m", "new"], env=env).strip().decode()
        subprocess.run([*command, "update-ref", "refs/heads/main", new], env=env, check=True)
        subprocess.run([*command, "update-ref", "refs/heads/trusted-main", old], env=env, check=True)
        state = {"rows": [], "invalid": None, "rerun": False, "download": 0, "queries": 0, "sha": old}
        stdout, stderr = io.StringIO(), io.StringIO()
        actual_output, actual_run = subprocess.check_output, subprocess.run

        def api(args, **kwargs):
            if args[0] != gh:
                return actual_output(args, **kwargs)
            state["queries"] += 1
            assert args[1:] == [
                "api", "--hostname", "github.com", "-X", "GET",
                f"repos/{REPO}/actions/workflows/test-impact-artifact.yml/runs", "-f",
                "branch=main", "-f", "status=success", "-f", f'head_sha={state["sha"]}', "-f", "per_page=20",
            ]
            assert kwargs["cwd"] == cache
            return json.dumps({"workflow_runs": state["rows"]}).encode()

        def download(args, **kwargs):
            if args[0] != gh:
                return actual_run(args, **kwargs)
            state["download"] += 1
            assert args[1:3] == ["run", "download"] and args[4:6] == ["--repo", f"github.com/{REPO}"]
            assert args[6:9] == ["--name", f'test-impact-{state["sha"]}', "--dir"]
            assert kwargs["cwd"] == cache and kwargs["check"]
            write_artifact(args[9], state["sha"], args[3], invalid=state["invalid"])
            if state["invalid"] == "interrupted":
                raise subprocess.TimeoutExpired(args, kwargs["timeout"])
            if state["rerun"]:
                state["rows"][-1]["run_attempt"] = 2
            return subprocess.CompletedProcess(args, 0)

        settings = {"CBM_TEST_IMPACT_REPO": str(repo), "CBM_TEST_IMPACT_CACHE": str(cache),
                    "CBM_TEST_IMPACT_PLATFORM": PLATFORM, "GITHUB_REPOSITORY": REPO, "GH": str(gh),
                    "CBM_TEST_IMPACT_BUNDLE": "", "CBM_TEST_IMPACT_RECEIPT_SHA256": ""}
        with (patch.dict(os.environ, settings), patch.object(bundle.shutil, "which", return_value=gh),
              patch.object(bundle.subprocess, "check_output", side_effect=api),
              patch.object(bundle.subprocess, "run", side_effect=download),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            sync = ["--sync", "trusted-main"]
            stale = record(old, 40, conclusion="failure")
            fork = record(old, 41, head_repository={"full_name": "fork/repo"})
            pull = record(old, 42, event="pull_request")
            wrong_base = record(new, 43)
            state["rows"] = [stale, fork, pull, wrong_base]
            assert bundle.main(sync) == 3, stderr.getvalue()
            assert state["download"] == 0 and not list(cache.glob("*.sha256"))

            state["rows"].append(record(old, 14))
            assert bundle.main(sync) == 0, stderr.getvalue()
            pin = cache / f"{old}.sha256"
            first = pin.read_bytes()
            target = cache / first.decode().strip()
            assert first == (hashlib.sha256((target / "receipt.json").read_bytes()).hexdigest() + "\n").encode()
            assert bundle.main(sync) == 0 and state["download"] == 1

            state["rows"].append(record(old, 15))
            for invalid, code in (("interrupted", 1), ("platform", 3), ("corrupt", 3)):
                state["invalid"] = invalid
                assert bundle.main(sync) == code, stderr.getvalue()
                assert pin.read_bytes() == first and not list(cache.glob(".incoming-*"))
            state.update(invalid=None, rerun=True)
            assert bundle.main(sync) == 3 and state["download"] == 5
            assert pin.read_bytes() == first and not list(cache.glob(".incoming-*"))
            state["rerun"] = False
            assert bundle.main(sync) == 0 and state["download"] == 6
            assert bundle.main(sync) == 0 and state["download"] == 6
            updated = pin.read_bytes()
            assert updated != first and target.is_dir()
            current = cache / updated.decode().strip()

            # Same-size damage must trigger a new download even for the same run.
            for name in ("coverage/tests.tsv", bundle.COMPRESSED_GRAPH, bundle.ARTIFACT_METADATA):
                damaged = current / name
                original = damaged.read_bytes()
                before = state["download"]
                damaged.write_bytes(b"x" * len(original))
                if name == bundle.COMPRESSED_GRAPH:
                    state["invalid"] = "graph"
                    assert bundle.main(sync) == 3 and state["download"] == before + 1
                    assert pin.read_bytes() == updated and damaged.read_bytes() == b"x" * len(original)
                    state["invalid"] = None
                    before += 1
                assert bundle.main(sync) == 0, stderr.getvalue()
                assert state["download"] == before + 1 and damaged.read_bytes() == original
                assert pin.read_bytes() == updated
                assert bundle.main(sync) == 0 and state["download"] == before + 1

            stamp = cache / f"{old}.run.json"
            for oversized, limit in ((pin, 65), (stamp, 65536)):
                before = state["download"]
                oversized.write_bytes(b"x" * (limit + 1))
                assert bundle.main(sync) == 0 and state["download"] == before + 1
                assert pin.read_bytes() == updated

            # Never repair through an unexpected file type, or inside an unknown layout.
            damaged = current / "coverage/tests.tsv"
            original = damaged.read_bytes()
            damaged.unlink()
            damaged.mkdir()
            assert bundle.main(sync) == 1 and damaged.is_dir()
            damaged.rmdir()
            extra = current / "unrecognized"
            extra.touch()
            assert bundle.main(sync) == 1 and extra.is_file() and not damaged.exists()
            extra.unlink()
            assert bundle.main(sync) == 0 and damaged.read_bytes() == original
            for folder in ("coverage", ".codebase-memory"):
                directory = current / folder
                directory.rename(root / folder)
                assert bundle.main(sync) == 0 and directory.is_dir()
                assert bundle.bundle_contents(current, old, PLATFORM) == bundle.recorded_digests(
                    stamp, {"run": 15, "attempt": 2})

            source = cache / ".source.json"
            source_bytes = source.read_bytes()
            queries = state["queries"]
            source.write_bytes(b"x" * 65537)
            assert bundle.main(sync) == 1 and state["queries"] == queries
            assert source.stat().st_size == 65537
            source.write_bytes(source_bytes)

            # Refer to a newly advanced local main. The previous base remains readable.
            subprocess.run([*command, "update-ref", "refs/heads/trusted-main", new], env=env, check=True)
            state.update(sha=new, rows=[record(new, 16)])
            before = state["download"]
            assert bundle.main(sync) == 0, stderr.getvalue()
            assert state["download"] == before + 1 and (cache / f"{new}.sha256").exists()
            assert pin.read_bytes() == updated

            queries = state["queries"]
            for name, value in (("CBM_TEST_IMPACT_CACHE", str(repo / "cache")),
                                ("CBM_TEST_IMPACT_CACHE", str(repo.parent)),
                                ("GITHUB_REPOSITORY", "bad/repo/path"),
                                ("GITHUB_REPOSITORY", "fork/repo"),
                                ("CBM_TEST_IMPACT_REPO", "relative")):
                with patch.dict(os.environ, {name: value}):
                    assert bundle.main(sync) == 1, (name, stderr.getvalue())
            for name in ("CBM_TEST_IMPACT_BUNDLE", "CBM_TEST_IMPACT_RECEIPT_SHA256"):
                with patch.dict(os.environ, {name: "fixed"}):
                    for mode in ("--sync", "--watch"):
                        assert bundle.main([mode, "trusted-main"]) == 2, stderr.getvalue()
            assert bundle.main(["--sync", "--help"]) == 1
            with bundle.lock_cache(cache / ".sync.lock"):
                assert bundle.main(sync) == 1, stderr.getvalue()
            assert state["queries"] == queries

            state["rows"] = [record(new, 17)]
            state["invalid"] = "interrupted"
            before = state["download"]
            def tick(delay):
                assert delay == 300
                if state["invalid"] is None:
                    raise KeyboardInterrupt
                state["invalid"] = None
            with patch.object(bundle.time, "sleep", side_effect=tick):
                try:
                    bundle.main(["--watch", "trusted-main"])
                except KeyboardInterrupt:
                    pass
            assert state["download"] == before + 2
        test_replace(root)
    print("test-impact bundle contract passed")


def test_replace(root):
    source, dest = root / "incoming", root / "pointer"
    source.write_bytes(b"new")
    dest.write_bytes(b"old")
    actual_replace = os.replace
    winerrors = iter((5, 32, 33, None))

    def replace(src, dst):
        assert dest.read_bytes() == b"old"
        winerror = next(winerrors)
        if winerror:
            exc = PermissionError("test sharing violation")
            exc.winerror = winerror
            raise exc
        actual_replace(src, dst)

    with patch.object(bundle.os, "replace", side_effect=replace), patch.object(bundle.time, "sleep") as pause:
        bundle.replace_file(source, dest)
        assert pause.call_count == 3
    assert dest.read_bytes() == b"new" and not source.exists()

    source.write_bytes(b"newer")
    exc = PermissionError("test permanent sharing violation")
    exc.winerror = 32
    with patch.object(bundle.os, "replace", side_effect=exc) as attempts, patch.object(bundle.time, "sleep"):
        try:
            bundle.replace_file(source, dest)
        except PermissionError:
            pass
        else:
            raise AssertionError("permanent sharing violation should be reported")
        assert attempts.call_count == 5
    assert dest.read_bytes() == b"new" and source.read_bytes() == b"newer"


test()
