#!/usr/bin/env python3
"""Where one ninja build's time went, from the lines it added to .ninja_log.

    build_record.py --step NAME --record TSV --wall-ms MS --jobs N --nproc N
                    --loads FILE [--configure-s S] [--build-dir DIR] < NEW_LOG_LINES

NEW_LOG_LINES are the .ninja_log lines (start ms, end ms, mtime, output, command
hash; the times relative to ninja's start) this build appended. Each edge (the
outputs sharing one start, end and hash) is a compile (an object file: compiled,
or fetched from the compiler cache), a link (a static or shared library or an
executable) or other (code generation, external projects, stamps). Over ninja's
wall time each instant is counted once, as the first of: compiling (a compile
running), linking (a link running), other, and idle (nothing running: ninja
loading the manifest and checking what is dirty, before the first edge, after
the last, or between them). It also gives the parallelism the edges reached
(their summed time over the time something ran) against the jobs ninja was
allowed, and the time it ran at full width.

FILE holds the host's one-minute load average, one sample per line (the first
taken as ninja started). Prints one summary line and appends a row to TSV,
writing its header first when TSV is empty or missing.
"""

from __future__ import annotations

import argparse
import os
import sys

COLUMNS = (
    "step",
    "configure_s",
    "ninja_s",
    "compile_s",
    "link_s",
    "other_s",
    "idle_s",
    "edges",
    "parallelism",
    "full_width_s",
    "jobs",
    "nproc",
    "load_start",
    "load_mean",
    "load_max",
)
_LIBRARY_SUFFIXES = (".a", ".so")
_OBJECT_SUFFIXES = (".o", ".obj")


def _edges(lines: list[str]) -> list[tuple[int, int, str]]:
    """(start ms, end ms, output) of each edge, one output standing for the edge's others."""
    seen: dict[tuple[str, str, str], tuple[int, int, str]] = {}
    for line in lines:
        fields = line.rstrip("\n").split("\t")
        if len(fields) != 5 or line.startswith("#") or not fields[0].isdigit() or not fields[1].isdigit():
            continue
        key = (fields[0], fields[1], fields[4])
        seen.setdefault(key, (int(fields[0]), int(fields[1]), fields[3]))
    return list(seen.values())


def _kind(output: str, build_dir: str) -> str:
    if output.endswith(_OBJECT_SUFFIXES):
        return "compile"
    if output.endswith(_LIBRARY_SUFFIXES) or ".so." in os.path.basename(output):
        return "link"
    path = os.path.join(build_dir, output)
    if "." not in os.path.basename(output) and os.path.isfile(path) and os.access(path, os.X_OK):
        return "link"
    return "other"


def phases(lines: list[str], wall_ms: int, jobs: int, build_dir: str) -> dict[str, float]:
    """Seconds compiling, linking, other and idle over WALL_MS, the edges, parallelism and full-width time."""
    edges = [(start, end, _kind(output, build_dir)) for start, end, output in _edges(lines)]
    events: list[tuple[int, int, str]] = []
    for start, end, kind in edges:
        events.append((start, 1, kind))
        events.append((end, -1, kind))
    events.sort(key=lambda e: (e[0], e[1]))
    running = {"compile": 0, "link": 0, "other": 0}
    spent = {"compile": 0, "link": 0, "other": 0}
    full_width = 0
    previous = 0
    for at, delta, kind in events:
        span = at - previous
        if span > 0:
            busy = next((k for k in ("compile", "link", "other") if running[k] > 0), None)
            if busy:
                spent[busy] += span
            if sum(running.values()) >= jobs:
                full_width += span
        running[kind] += delta
        previous = max(previous, at)
    busy_ms = sum(spent.values())
    wall = max(wall_ms, previous)
    summed = sum(end - start for start, end, _ in edges)
    return {
        "compile_s": spent["compile"] / 1000,
        "link_s": spent["link"] / 1000,
        "other_s": spent["other"] / 1000,
        "idle_s": (wall - busy_ms) / 1000,
        "edges": len(edges),
        "parallelism": summed / busy_ms if busy_ms else 0.0,
        "full_width_s": full_width / 1000,
    }


def _loads(path: str) -> tuple[str, str, str]:
    """(first, mean, max) of the samples in PATH, '-' each when it has none."""
    samples: list[float] = []
    try:
        with open(path) as f:
            for line in f:
                try:
                    samples.append(float(line.split()[0]))
                except (IndexError, ValueError):
                    continue
    except OSError:
        pass
    if not samples:
        return "-", "-", "-"
    return f"{samples[0]:.1f}", f"{sum(samples) / len(samples):.1f}", f"{max(samples):.1f}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--step", required=True)
    parser.add_argument("--record", required=True)
    parser.add_argument("--wall-ms", type=int, required=True)
    parser.add_argument("--jobs", type=int, required=True)
    parser.add_argument("--nproc", type=int, required=True)
    parser.add_argument("--loads", required=True)
    parser.add_argument("--configure-s", default="-")
    parser.add_argument("--build-dir", default=".")
    args = parser.parse_args()

    p = phases(sys.stdin.readlines(), args.wall_ms, args.jobs, args.build_dir)
    load_start, load_mean, load_max = _loads(args.loads)
    row = {
        "step": args.step,
        "configure_s": args.configure_s,
        "ninja_s": f"{args.wall_ms / 1000:.1f}",
        **{k: f"{p[k]:.1f}" for k in ("compile_s", "link_s", "other_s", "idle_s", "parallelism", "full_width_s")},
        "edges": str(p["edges"]),
        "jobs": str(args.jobs),
        "nproc": str(args.nproc),
        "load_start": load_start,
        "load_mean": load_mean,
        "load_max": load_max,
    }
    print(
        f"build: phases: configure {row['configure_s']} s, ninja {row['ninja_s']} s (compiling {row['compile_s']} s,"
        f" linking {row['link_s']} s, other {row['other_s']} s, nothing running {row['idle_s']} s);"
        f" {row['edges']} edges at parallelism {row['parallelism']} of {row['jobs']} jobs,"
        f" {row['full_width_s']} s at full width; load {load_start} at the start, mean {load_mean},"
        f" max {load_max}, nproc {row['nproc']}"
    )
    new = not os.path.exists(args.record) or os.path.getsize(args.record) == 0
    with open(args.record, "a") as f:
        if new:
            f.write("\t".join(COLUMNS) + "\n")
        f.write("\t".join(row[c] for c in COLUMNS) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
