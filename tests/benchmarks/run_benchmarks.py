"""Compare archived metadata and tree construction with reproducible fixtures."""

import argparse
import json
import math
from pathlib import Path
import platform
import random
import statistics
import subprocess
import tempfile
import time
import zipfile


def create_archive(path, entry_count, bytes_per_entry):
    block_size = min(bytes_per_entry, 4 * 1024 * 1024)
    block = random.Random(1729).randbytes(block_size)
    with zipfile.ZipFile(path, "w", allowZip64=False) as archive:
        archive.comment = b"Archiver benchmark"
        for i in range(entry_count):
            name = f"data/{i:05d}.bin"
            with archive.open(zipfile.ZipInfo(name), "w") as member:
                remaining = bytes_per_entry
                while remaining:
                    take = min(block_size, remaining)
                    member.write(block[:take])
                    remaining -= take
    with zipfile.ZipFile(path) as archive:
        return [(i.filename, i.file_size, f"{i.CRC:08x}") for i in archive.infolist()]


def run_checked(command, work_dir):
    return subprocess.run(
        command, cwd=work_dir, capture_output=True, check=True, timeout=60
    ).stdout


def run_sample(command, work_dir, native, expected):
    start = time.perf_counter_ns()
    output = run_checked(command, work_dir)
    elapsed = time.perf_counter_ns() - start
    if native:
        elapsed, count, checksum = map(int, output.split())
        if count != expected:
            raise ValueError(f"Expected {expected} entries, received {count}")
        return elapsed, (count, checksum)
    parsed = json.loads(output)
    info = [(e["name"], e["size"], e["crc32"]) for e in parsed["entries"]]
    if not parsed["ok"] or parsed["count"] != len(expected) or info != expected:
        raise ValueError("CLI listing disagrees with the fixture metadata")
    return elapsed, output


def benchmark(executables, command, work_dir, native, expected, warmups, samples):
    times = {label: [] for label in executables}
    reference = None
    for i in range(warmups + samples):
        order = list(executables)
        if i % 2:
            order.reverse()
        for label in order:
            elapsed, output = run_sample(
                [executables[label], *command], work_dir, native, expected
            )
            if reference is None:
                reference = output
            elif output != reference:
                raise ValueError(f"Output mismatch for {label} {command}")
            if i >= warmups:
                times[label].append(elapsed / 1e6)
    result = {}
    for label, values in times.items():
        result[label] = {
            "samples_ms": values,
            "median_ms": statistics.median(values),
            "p95_ms": sorted(values)[math.ceil(0.95 * len(values)) - 1],
        }
    if "candidate" in result:
        result["median_speedup"] = result["baseline"]["median_ms"] / result["candidate"]["median_ms"]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline-rarc", type=Path, required=True)
    parser.add_argument("--baseline-native", type=Path, required=True)
    parser.add_argument("--candidate-rarc", type=Path)
    parser.add_argument("--candidate-native", type=Path)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--warmups", type=int, default=2)
    parser.add_argument("--samples", type=int, default=7)
    args = parser.parse_args()
    if args.samples < 1 or args.warmups < 0:
        parser.error("need at least one sample and a nonnegative warm-up count")
    if bool(args.candidate_rarc) != bool(args.candidate_native):
        parser.error("supply both candidate executables")
    cli = {"baseline": args.baseline_rarc.resolve(strict=True)}
    native = {"baseline": args.baseline_native.resolve(strict=True)}
    if args.candidate_rarc:
        cli["candidate"] = args.candidate_rarc.resolve(strict=True)
        native["candidate"] = args.candidate_native.resolve(strict=True)
    cases = {}
    with tempfile.TemporaryDirectory(prefix="archiver-bench-", dir=args.work_dir.resolve(strict=True)) as temp:
        work_dir = Path(temp)
        for label, count, size in [
            ("small", 192, 2048),
            ("medium", 4, 32 * 1024**2),
            ("large", 6, 256 * 1024**2),
        ]:
            fixture = work_dir / f"{label}.zip"
            expected = create_archive(fixture, count, size)
            try:
                for metric, executables, command, expectation in [
                    ("cli", cli, ["--json", "l", fixture.name], expected),
                    ("native", native, ["zip", fixture.name], count),
                ]:
                    cases[f"zip-list-{label}-{metric}"] = benchmark(
                        executables, command, work_dir, metric == "native", expectation,
                        args.warmups, args.samples,
                    )
            finally:
                fixture.unlink()
        for count in [1000, 10000, 60000]:
            cases[f"folder-tree-{count}"] = benchmark(
                native, ["tree", str(count)], work_dir, True, count, args.warmups, args.samples,
            )
        cases["folder-tree-deep"] = benchmark(
            native, ["deep-tree", "10000"], work_dir, True, 128, args.warmups, args.samples,
        )
    report = {
        "platform": platform.platform(),
        "processor": platform.processor(),
        "warmups": args.warmups,
        "samples_per_binary": args.samples,
        "executables": {
            label: {"rarc": str(cli[label]), "native": str(native[label])} for label in cli
        },
        "cases": cases,
    }
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for name, result in cases.items():
        baseline = result["baseline"]["median_ms"]
        if "candidate" in result:
            candidate = result["candidate"]["median_ms"]
            print(f"{name:<24} {baseline:10.3f} -> {candidate:10.3f} ms  {baseline/candidate:8.2f}x")
        else:
            print(f"{name:<24} {baseline:10.3f} ms")


if __name__ == "__main__":
    main()
