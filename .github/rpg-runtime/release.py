#!/usr/bin/env python3
"""Build and verify immutable EKA2L1 WebAssembly release assets for retrom-runtime."""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from pathlib import Path

from candidate_descriptor import ROOT, digest_file

BUILD_TOOLCHAIN = {
    "emsdk": "7.0.2",
}


def git(*args: str) -> str:
    return subprocess.check_output(["git", "-C", str(ROOT), *args], text=True).strip()


def load_fork_config() -> dict:
    return json.loads((ROOT / "retrom-fork.json").read_text(encoding="utf-8"))


def verify(output: Path) -> None:
    fork = load_fork_config()
    expected_all = set(fork["releaseAssets"])
    expected_files = sorted(name for name in expected_all if name != "rpg-runtime-release.json")
    actual = {p.name for p in output.iterdir()}
    if actual != expected_all:
        raise ValueError(f"EKA2L1_RELEASE_FILE_SET_INVALID: expected={sorted(expected_all)} actual={sorted(actual)}")

    metadata = json.loads((output / "rpg-runtime-release.json").read_text(encoding="utf-8"))
    if (
        metadata.get("schemaVersion") != 1
        or metadata.get("repository") != fork["forkRepository"]
        or not re.fullmatch(fork["releaseTagPattern"], metadata.get("tag", ""))
        or metadata.get("adapterAbi") != fork["adapterAbi"]
        or metadata.get("upstreams") != fork["upstreams"]
    ):
        raise ValueError("EKA2L1_RELEASE_IDENTITY_INVALID")

    rows = metadata.get("files", [])
    if len(rows) != len(expected_files) or sorted(r["filename"] for r in rows) != expected_files:
        raise ValueError("EKA2L1_RELEASE_MANIFEST_INVALID")

    for row in rows:
        path = output / row["filename"]
        if path.stat().st_size != row["sizeBytes"] or digest_file(path) != row["sha256"]:
            raise ValueError(f"EKA2L1_RELEASE_HASH_MISMATCH: {row['filename']}")

    print(
        json.dumps(
            {
                "verified": True,
                "tag": metadata["tag"],
                "commit": metadata["commit"],
                "files": len(rows),
            }
        )
    )


def main() -> None:
    output = Path(sys.argv[1]).resolve()
    if sys.argv[2:] == ["--verify"]:
        verify(output)
        return

    tag = sys.argv[2]
    check_only = "--check" in sys.argv[3:]
    fork = load_fork_config()
    baseline = fork["upstreams"][0]["commit"]
    maintenance_branch = fork["defaultBranch"]

    if git("status", "--porcelain"):
        raise ValueError("EKA2L1_CLEAN_SOURCE_REQUIRED")
    if not re.fullmatch(fork["releaseTagPattern"], tag):
        raise ValueError(f"EKA2L1_RELEASE_TAG_INVALID: {tag}")
    subprocess.run(["git", "merge-base", "--is-ancestor", baseline, "HEAD"], cwd=ROOT, check=True)

    if not check_only:
        reference = os.environ.get("RETROM_RELEASE_TAG_REF", f"refs/tags/{tag}")
        if reference not in (f"refs/tags/{tag}", f"refs/retrom-release/{tag}"):
            raise ValueError(f"EKA2L1_RELEASE_TAG_REF_INVALID: {reference}")
        if git("cat-file", "-t", reference) != "tag" or git("rev-list", "-n", "1", reference) != git("rev-parse", "HEAD"):
            raise ValueError("EKA2L1_ANNOTATED_TAG_REQUIRED")
        subprocess.run(["git", "merge-base", "--is-ancestor", "HEAD", maintenance_branch], cwd=ROOT, check=True)

    output.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["bash", str(ROOT / ".github/rpg-runtime/build-candidate.sh"), str(output)],
        cwd=ROOT,
        check=True,
    )
    candidate_path = output / "retrom-core-candidate.json"
    candidate = json.loads(candidate_path.read_text(encoding="utf-8"))
    candidate_path.unlink()

    expected_files = sorted(name for name in fork["releaseAssets"] if name != "rpg-runtime-release.json")
    files = [
        {
            "filename": name,
            "sizeBytes": (output / name).stat().st_size,
            "sha256": digest_file(output / name),
        }
        for name in expected_files
    ]
    metadata = {
        "schemaVersion": 1,
        "repository": fork["forkRepository"],
        "tag": tag,
        "commit": candidate["commit"],
        "adapterAbi": candidate["adapterAbi"],
        "upstreams": fork["upstreams"],
        "sourceTreeSha256": candidate["sourceTreeSha256"],
        "files": files,
        "build": BUILD_TOOLCHAIN,
    }
    (output / "rpg-runtime-release.json").write_text(
        json.dumps(metadata, sort_keys=True, indent=2) + "\n",
        encoding="utf-8",
    )
    verify(output)


if __name__ == "__main__":
    main()
