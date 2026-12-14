#!/usr/bin/env python3
"""Print the release tag or check a supplied tag against this checkout."""
import re
import sys
import tomllib

from build import GODOT, ROOT


def release_tag():
    with (ROOT / "Cargo.toml").open("rb") as manifest:
        version = tomllib.load(manifest)["package"]["version"]
    match = re.fullmatch(r"godot-(\d+)\.(\d+)(?:\.(\d+))?-stable\.tar\.gz", GODOT.name)
    if not match:
        raise ValueError(f"Unknown Godot archive name: {GODOT.name}")
    major, minor, patch = match.groups(default="0")
    return f"v{version}-{major}{minor}{patch}"


if __name__ == "__main__":
    expected = release_tag()
    if len(sys.argv) > 1 and sys.argv[1] != expected:
        sys.exit(f"Expected release tag {expected}, got {sys.argv[1]}")
    print(expected)
