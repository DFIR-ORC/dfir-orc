"""Which ORC build made a collection: its version, and its commit when that can be told.

Read from the run's own documents - the Outline ('dfir-orc.outline.version' / '.commit') first,
then the Outcome ('dfir-orc.outcome.wolf_launcher.version' / '.commit'). The 'commit' field is
recent; before it, the version string is ORC's 'git describe' ('v10.4.0-22-g6a7715c63-x64'),
whose '-g<hash>' is the abbreviated commit, so an older collection still names its build.
"""
import glob
import json
import os
import re
from typing import NamedTuple

# 'git describe' output: <tag>-<distance>-g<abbreviated hash>, then ORC's '-<compatibility>'.
_DESCRIBE_HASH = re.compile(r"-\d+-g([0-9a-f]{7,40})(?:-|$)")


class OrcVersion(NamedTuple):
    version: str
    commit: str            # full when the document carries one, abbreviated from the version

    def __str__(self) -> str:
        if not self.commit:
            return self.version
        return f"{self.version} (commit {self.commit})"


def describe_commit(version: str) -> str:
    """The abbreviated commit a 'git describe' version carries, or '' (a build on a tag)."""
    match = _DESCRIBE_HASH.search(version or "")
    return match.group(1) if match else ""


def make(version: str, commit: str = "") -> OrcVersion | None:
    """None when neither is known: a document with no version says nothing about the build."""
    version = (version or "").strip()
    commit = (commit or "").strip() or describe_commit(version)
    if not version and not commit:
        return None
    return OrcVersion(version or "unknown version", commit)


def from_document(data: dict) -> OrcVersion | None:
    """The build an Outline or an Outcome document names, or None."""
    root = data.get("dfir-orc") if isinstance(data, dict) else None
    if not isinstance(root, dict):
        return None

    outline = root.get("outline")
    if isinstance(outline, dict):
        return make(str(outline.get("version") or ""), str(outline.get("commit") or ""))

    outcome = root.get("outcome")
    launcher = outcome.get("wolf_launcher") if isinstance(outcome, dict) else None
    if isinstance(launcher, dict):
        return make(str(launcher.get("version") or ""), str(launcher.get("commit") or ""))
    return None


def from_file(path: str) -> OrcVersion | None:
    try:
        with open(path, encoding="utf-8-sig") as f:
            return from_document(json.load(f))
    except (OSError, ValueError):
        return None


def from_files(paths) -> OrcVersion | None:
    """The first build any of 'paths' names. Outlines first: they are written at the start of a
    run, so one exists even when the run was cut short before its Outcome."""
    ordered = sorted((p for p in paths if p), key=lambda p: "outline" not in
                     os.path.basename(p).lower())
    for path in ordered:
        found = from_file(path)
        if found is not None:
            return found
    return None


def from_directory(directory: str) -> OrcVersion | None:
    """The build named by a JSON document directly in 'directory': a dataset, which holds its
    collection's Outcome and Outlines, or a collection whose sidecars are in the clear."""
    if not directory or not os.path.isdir(directory):
        return None
    return from_files(glob.glob(os.path.join(directory, "*.json")))


def from_collection(collection) -> OrcVersion | None:
    """The build of an ingest.Collection, from its own Outlines and Outcome."""
    return from_files(list(collection.outlines) + [collection.outcome_path])


def describe(found: OrcVersion | None) -> str:
    """For a progress line: 'ORC <version> (commit <hash>)', or that it is not known."""
    return f"ORC {found}" if found is not None else "ORC version unknown"
