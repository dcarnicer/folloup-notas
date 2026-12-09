#!/usr/bin/env python3
"""Read-only check for new commits in the projects this fork draws from.

Every source, branch and reviewed baseline lives in scripts/upstreams.json, so
each run checks the same things. The script fetches the source branches into
remote-tracking refs (adding a missing remote) and never touches the work tree.

Usage: python3 scripts/check_upstreams.py [--no-fetch] [--json] [--all]
  --no-fetch  use the refs already fetched
  --json      machine-readable output
  --all       list every new commit instead of the latest few
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CONFIG = Path(__file__).with_name("upstreams.json")
MAX_SUBJECTS = 8
GIT_ENV = {**os.environ, "LC_ALL": "C"}


def git(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["git", "-C", str(ROOT), *args], text=True,
                          capture_output=True, check=False, env=GIT_ENV)


def check(source: dict, fetch: bool, show_all: bool) -> dict:
    remote, branch = source["remote"], source["branch"]
    ref = f"{remote}/{branch}"
    result = {"id": source["id"], "role": source.get("role", ""), "ref": ref,
              "baseline": source["baseline"], "head": "", "new": 0, "commits": [],
              "error": ""}

    if git("remote", "get-url", remote).returncode != 0:
        added = git("remote", "add", remote, source["url"])
        if added.returncode != 0:
            result["error"] = f"cannot add remote {remote}: {added.stderr.strip()}"
            return result
    if fetch:
        fetched = git("fetch", "--quiet", remote, f"+refs/heads/{branch}:refs/remotes/{ref}")
        if fetched.returncode != 0:
            result["error"] = f"fetch failed: {fetched.stderr.strip()}"
            return result

    head = git("rev-parse", "--short=7", ref)
    if head.returncode != 0:
        result["error"] = f"{ref} not found (run without --no-fetch)"
        return result
    result["head"] = head.stdout.strip()

    if git("cat-file", "-e", f"{source['baseline']}^{{commit}}").returncode != 0:
        result["error"] = f"baseline {source['baseline']} not found; history rewritten?"
        return result
    count = git("rev-list", "--count", f"{source['baseline']}..{ref}")
    result["new"] = int(count.stdout.strip() or 0)
    log_args = ["log", "--format=%h %ad %s", "--date=short", f"{source['baseline']}..{ref}"]
    if not show_all:
        log_args.insert(1, f"-{MAX_SUBJECTS}")
    result["commits"] = [line for line in git(*log_args).stdout.splitlines() if line]
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--no-fetch", action="store_true")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--all", action="store_true")
    args = parser.parse_args()

    sources = json.loads(CONFIG.read_text())["sources"]
    results = [check(s, not args.no_fetch, args.all) for s in sources]

    if args.json:
        json.dump(results, sys.stdout, indent=2)
        print()
        return 0

    for source, result in zip(sources, results):
        status = (f"ERROR: {result['error']}" if result["error"]
                  else f"{result['new']} new" if result["new"] else "up to date")
        print(f"== {result['id']} ({result['role']}) {result['ref']} "
              f"{result['baseline']}..{result['head'] or '?'}: {status}")
        for line in result["commits"]:
            print(f"   {line}")
        if result["new"] > len(result["commits"]):
            print(f"   ... and {result['new'] - len(result['commits'])} more (--all)")
        if result["new"]:
            print(f"   last review: {source.get('reviewed', '')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
