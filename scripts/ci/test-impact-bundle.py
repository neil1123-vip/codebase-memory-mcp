"""Keep the host's exact-base test coverage bundle cache up to date."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time


OID = re.compile(r"[0-9a-f]{40}(?:[0-9a-f]{24})?")
DIGEST = re.compile(r"[0-9a-f]{64}")
GIT = r"C:\Program Files\Git\cmd\git.exe" if os.name == "nt" else "git"
INTERVAL_SECONDS = 300
ARTIFACT_METADATA = ".codebase-memory/artifact.json"
COMPRESSED_GRAPH = ".codebase-memory/graph.db.zst"
COVERAGE_FILES = {
    "coverage/functions.tsv": "functions_sha256",
    "coverage/tests.tsv": "tests_sha256",
    "coverage/meta.json": "metadata_sha256",
}


class NoArtifact(ValueError):
    """No admissible artifact for the current base."""


class OversizedMetadata(ValueError):
    """A regular file exceeds the metadata size limit."""


def repository_name(value):
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9-]*/[a-zA-Z0-9_.-]+", value):
        raise ValueError("GITHUB_REPOSITORY must name a trusted owner/repository")
    if value.split("/")[1] in (".", ".."):
        raise ValueError("invalid repository name")
    return value


def github():
    return os.environ.get("GH") or "gh"


def producer_run(repo, sha, gh, cache=None):
    repo = repository_name(repo)
    if not OID.fullmatch(sha):
        raise ValueError("expected a full commit ID")
    hostname = ["--hostname", "github.com"] if cache is not None else []
    response = subprocess.check_output(
        [gh, "api", *hostname, "-X", "GET", f"repos/{repo}/actions/workflows/test-impact-artifact.yml/runs",
         "-f", "branch=main", "-f", "status=success", "-f", f"head_sha={sha}", "-f", "per_page=20"],
        cwd=cache, timeout=30,
    )
    matches = []
    for row in json.loads(response)["workflow_runs"]:
        if (row["head_sha"] == sha and row["head_branch"] == "main"
                and row["status"] == "completed" and row["conclusion"] == "success"
                and row["repository"]["full_name"].lower() == repo.lower()
                and (row["head_repository"] or {}).get("full_name", "").lower() == repo.lower()
                and row["event"] in ("push", "schedule", "workflow_dispatch")):
            run, attempt = row["id"], row.get("run_attempt", 1)
            if type(run) is not int or run <= 0 or type(attempt) is not int or attempt <= 0:
                raise ValueError("invalid producer run ID or attempt")
            matches.append((row["run_started_at"], run, attempt))
    if not matches:
        raise NoArtifact(f"no successful producer run for {sha}")
    _, run, attempt = max(matches)
    return run, attempt


def absolute_setting(key):
    value = Path(os.environ.get(key, ""))
    if not value.is_absolute():
        raise ValueError(f"{key} must be an absolute path")
    return value


def path_info(path, kind):
    info = path.lstat()
    if not kind(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError(f"unexpected file type at {path}")
    return info


def git_output(repo, *args):
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    return subprocess.check_output(
        [GIT, "--no-replace-objects", "-C", repo, *args], env=env, timeout=30, encoding="utf-8",
    ).rstrip("\r\n")


def merge_base(repo, ref):
    if not ref or ref.startswith("-"):
        raise ValueError("BASE_REF must be a commit or a Git ref")
    if (Path(git_output(repo, "rev-parse", "--show-toplevel")).resolve(strict=True) != repo
            or git_output(repo, "rev-parse", "--is-shallow-repository") != "false"):
        raise ValueError("CBM_TEST_IMPACT_REPO must be a complete Git worktree root")
    sha = git_output(repo, "merge-base", "--all", "HEAD", ref, "--")
    if not OID.fullmatch(sha):
        raise ValueError("expected one merge base")
    return sha


def cache_root(repo):
    path = absolute_setting("CBM_TEST_IMPACT_CACHE")
    resolved = path.resolve()
    if resolved.is_relative_to(repo) or repo.is_relative_to(resolved) or path != resolved:
        raise ValueError("CBM_TEST_IMPACT_CACHE must be separate from the checkout and free of links")
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = path_info(path, stat.S_ISDIR)
    if os.name != "nt" and (info.st_uid != os.getuid() or info.st_mode & 0o022):
        raise ValueError("the host user must own the cache and control writes to it")
    return path


def lock_cache(path):
    if path.exists() or path.is_symlink():
        path_info(path, stat.S_ISREG)
    lock = path.open("a+b")
    try:
        if os.name == "nt":
            import msvcrt
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        lock.close()
        raise
    return lock


def bounded_bytes(path, limit=65536):
    path_info(path, stat.S_ISREG)
    with path.open("rb") as file:
        raw = file.read(limit + 1)
    if len(raw) > limit:
        raise OversizedMetadata(f"oversized metadata at {path}")
    return raw


def file_digest(path):
    path_info(path, stat.S_ISREG)
    digest = hashlib.sha256()
    with path.open("rb") as file:
        for chunk in iter(lambda: file.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def bundle_contents(bundle, sha, platform):
    path_info(bundle, stat.S_ISDIR)
    receipt_bytes = bounded_bytes(bundle / "receipt.json")
    receipt = json.loads(receipt_bytes)
    if (receipt["schema"] != "cbm.test_impact.artifact.v1" or receipt["commit"] != sha
            or receipt["platform"] != platform):
        raise NoArtifact("bundle receipt has the wrong schema, commit or platform")
    for key in ("graph_sha256", "graph_content_sha256", "graph_topology_sha256"):
        if not DIGEST.fullmatch(receipt[key]):
            raise NoArtifact(f"invalid receipt field {key}")
    path_info(bundle / ".codebase-memory", stat.S_ISDIR)
    meta = bounded_bytes(bundle / ARTIFACT_METADATA)
    size = path_info(bundle / COMPRESSED_GRAPH, stat.S_ISREG).st_size
    if not size or json.loads(meta)["compressed_size"] != size:
        raise NoArtifact("incomplete compressed graph")
    coverage = receipt["coverage"]
    if type(coverage["oldest_observation_at"]) is not int or coverage["oldest_observation_at"] <= 0:
        raise NoArtifact("invalid coverage observation time")
    if not DIGEST.fullmatch(coverage["compatibility_sha256"]):
        raise NoArtifact("invalid coverage compatibility digest")
    path_info(bundle / "coverage", stat.S_ISDIR)
    digests = {
        "receipt.json": hashlib.sha256(receipt_bytes).hexdigest(),
        ARTIFACT_METADATA: hashlib.sha256(meta).hexdigest(),
        COMPRESSED_GRAPH: file_digest(bundle / COMPRESSED_GRAPH),
    }
    for name, key in COVERAGE_FILES.items():
        if file_digest(bundle / name) != coverage[key]:
            raise NoArtifact(f"coverage digest mismatch for {name}")
        digests[name] = coverage[key]
    return digests


def read_state(path, parser, limit=65536):
    try:
        return parser(bounded_bytes(path, limit))
    except (FileNotFoundError, UnicodeError, json.JSONDecodeError, OversizedMetadata):
        return None


def recorded_digests(stamp, producer):
    state = read_state(stamp, json.loads)
    if not isinstance(state, dict) or any(state.get(key) != value for key, value in producer.items()):
        return None
    digests = state.get("digests")
    if (isinstance(digests, dict)
            and digests.keys() == {"receipt.json", ARTIFACT_METADATA, COMPRESSED_GRAPH, *COVERAGE_FILES}
            and all(isinstance(value, str) and DIGEST.fullmatch(value) for value in digests.values())):
        return digests
    return None


def cached(cache, sha, platform, pointer, expected):
    pin = read_state(pointer, lambda raw: raw.decode("ascii").removesuffix("\n"), 65)
    if not expected or pin != expected["receipt.json"]:
        return None
    try:
        if bundle_contents(cache / pin, sha, platform) == expected:
            return pin
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return None


def replace_file(source, dest):
    try:
        path_info(dest, stat.S_ISREG)
    except FileNotFoundError:
        pass
    # Windows readers can hold the destination without FILE_SHARE_DELETE.
    for attempt in range(5):
        try:
            os.replace(source, dest)
            return
        except OSError as exc:
            if getattr(exc, "winerror", None) not in (5, 32, 33) or attempt == 4:
                raise
            time.sleep(0.025 * (attempt + 1))


def atomic_write(stage, dest, data):
    tmp = stage / dest.name
    tmp.write_bytes(data)
    replace_file(tmp, dest)


def publish_bundle(stage, download, dest, digests):
    if dest.exists() or dest.is_symlink():
        path_info(dest, stat.S_ISDIR)
        # Inspect the existing layout and every expected file before any repair.
        for folder in (".", "coverage", ".codebase-memory"):
            directory = dest / folder
            try:
                path_info(directory, stat.S_ISDIR)
            except FileNotFoundError:
                continue
            expected = {Path(name).name for name in digests if Path(name).parent == Path(folder)}
            if folder == ".":
                expected.update(("coverage", ".codebase-memory"))
            if any(path.name not in expected for path in directory.iterdir()):
                raise ValueError(f"unrecognized bundle layout at {directory}")
        repairs = []
        for name, digest in digests.items():
            path = dest / name
            try:
                correct = file_digest(path) == digest
            except FileNotFoundError:
                correct = False
            if not correct:
                repairs.append(name)
        for folder in ("coverage", ".codebase-memory"):
            (dest / folder).mkdir(exist_ok=True)
            path_info(dest / folder, stat.S_ISDIR)
        for name in repairs:
            replace_file(download / name, dest / name)
        return
    # Publish only the files consumed by the engine.
    bundle = stage / dest.name
    (bundle / "coverage").mkdir(parents=True)
    (bundle / ".codebase-memory").mkdir()
    for name in digests:
        (download / name).rename(bundle / name)
    bundle.rename(dest)


def sync_cache(cache, repo, sha, platform, gh):
    with lock_cache(cache / ".sync.lock"), tempfile.TemporaryDirectory(prefix=".incoming-", dir=cache) as tmp:
        stage = Path(tmp)
        binding = cache / ".source.json"
        source = {"repository": repo.lower(), "platform": platform}
        if binding.exists() or binding.is_symlink():
            if json.loads(bounded_bytes(binding)) != source:
                raise ValueError("cache already belongs to another repository or platform")
        else:
            atomic_write(stage, binding, json.dumps(source).encode())

        run, attempt = producer_run(repo, sha, gh, cache)
        producer = {"run": run, "attempt": attempt}
        pointer = cache / f"{sha}.sha256"
        stamp = cache / f"{sha}.run.json"
        expected = recorded_digests(stamp, producer)
        pin = cached(cache, sha, platform, pointer, expected)
        if pin:
            print(f"test-impact-bundle: run {run}/{attempt} already cached for {sha}", flush=True)
            return

        download = stage / "bundle"
        subprocess.run(
            [gh, "run", "download", str(run), "--repo", f"github.com/{repo}",
             "--name", f"test-impact-{sha}", "--dir", download],
            cwd=cache, check=True, timeout=300,
        )
        try:
            digests = bundle_contents(download, sha, platform)
        except (OSError, ValueError, KeyError, TypeError) as exc:
            raise NoArtifact(f"bundle validation failed: {exc}") from exc
        if expected and digests != expected:
            raise NoArtifact("the download differs from the verified producer attempt")
        # A rerun can change the producer attempt while the archive is downloading.
        if producer_run(repo, sha, gh, cache) != (run, attempt):
            raise NoArtifact("producer run changed during the download")
        pin = digests["receipt.json"]
        publish_bundle(stage, download, cache / pin, digests)
        atomic_write(stage, stamp, json.dumps({**producer, "digests": digests}).encode())
        atomic_write(stage, pointer, (pin + "\n").encode("ascii"))
        print(f"test-impact-bundle: run {run}/{attempt} published for {sha}", flush=True)


def sync(ref):
    repo = absolute_setting("CBM_TEST_IMPACT_REPO").resolve(strict=True)
    sha = merge_base(repo, ref)
    producer = repository_name(os.environ.get("GITHUB_REPOSITORY", ""))
    platform = os.environ.get("CBM_TEST_IMPACT_PLATFORM", "")
    if not platform or not platform.isprintable() or len(platform.encode()) >= 128:
        raise ValueError("CBM_TEST_IMPACT_PLATFORM must name the coverage toolchain")
    cache = cache_root(repo)
    gh = shutil.which(github())
    if not gh:
        raise ValueError("gh executable is unavailable")
    gh = Path(gh).resolve(strict=True)
    if gh.is_relative_to(repo):
        raise ValueError("the gh executable must be outside the checkout")
    if os.name == "nt" and gh.suffix.lower() != ".exe":
        raise ValueError("the gh executable must be a native .exe on Windows")
    sync_cache(cache, producer, sha, platform, gh)


def main(args):
    if sys.version_info < (3, 9):
        print("test-impact-bundle: Python 3.9 or later is required", file=sys.stderr)
        return 2
    if args and args[0] in ("--sync", "--watch") and any(
        os.environ.get(key) for key in ("CBM_TEST_IMPACT_BUNDLE", "CBM_TEST_IMPACT_RECEIPT_SHA256")
    ):
        print("test-impact-bundle: cache sync cannot use fixed bundle or receipt settings", file=sys.stderr)
        return 2
    while True:
        try:
            if len(args) == 3 and args[0] == "--find-run":
                run, _ = producer_run(args[2], args[1], github())
                print(run)
                return 0
            if len(args) != 2 or args[0] not in ("--sync", "--watch"):
                return 2
            sync(args[1])
            status = 0
        except NoArtifact as exc:
            print(f"test-impact-bundle: {exc}", file=sys.stderr, flush=True)
            status = 3
        except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as exc:
            print(f"test-impact-bundle: {exc}", file=sys.stderr, flush=True)
            status = 1
        if args[0] != "--watch":
            return status
        time.sleep(INTERVAL_SECONDS)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        sys.exit(130)
