"""Time rarc workloads (create/test/list/extract/hash) for two builds and check that
their outputs agree.

Fixtures are generated from fixed seeds. Archives that the read-side cases consume are
made once with the baseline build, so both builds read the same bytes. Every sample runs
both builds, alternating which goes first. Outputs are compared after every sample:

* JSON output of l/t/h must be byte-identical;
* extracted trees must be identical to each other and to the source tree;
* .gz/.bz2/.zst outputs must be byte-identical;
* ZIP outputs must be byte-identical apart from the DOS time/date fields;
* TAR outputs (after decompression) must be identical apart from header mtimes.
"""

import argparse
import bz2
import filecmp
import gzip
import json
import math
import platform
import random
import re
import shutil
import statistics
import struct
import subprocess
import time
from pathlib import Path


def text_block(rng, size):
    words = ["".join(rng.choice("abcdefghijklmnopqrstuvwxyz") for _ in range(rng.randint(2, 10)))
             for _ in range(2000)]
    out = bytearray()
    while len(out) < size:
        out += (" ".join(rng.choice(words) for _ in range(rng.randint(4, 14))) + "\n").encode()
    return bytes(out[:size])


def make_fixtures(root, big_mib):
    rng = random.Random(20261211)
    many = root / "src" / "many"
    if not many.exists():
        pool = text_block(rng, 8 * 1024 * 1024)
        for i in range(10000):
            d = many / f"d{i // 100:03d}"
            d.mkdir(parents=True, exist_ok=True)
            size = rng.randint(200, 8000)
            off = rng.randint(0, len(pool) - size)
            (d / f"f{i:05d}.txt").write_bytes(pool[off:off + size])
    big = root / "src" / "big" / "big.bin"
    mid = root / "src" / "mid" / "mid.bin"
    if not big.exists():
        big.parent.mkdir(parents=True, exist_ok=True)
        mid.parent.mkdir(parents=True, exist_ok=True)
        text = text_block(rng, 12 * 1024 * 1024)
        noise = random.Random(7).randbytes(4 * 1024 * 1024)
        unit = text + noise  # 16 MiB: three quarters text, one quarter incompressible
        with open(big, "wb") as f:
            for _ in range(big_mib // 16):
                f.write(unit)
        with open(mid, "wb") as f:
            for _ in range(4):
                f.write(unit)


def zip_without_times(path):
    b = bytearray(Path(path).read_bytes())
    eocd = b.rfind(b"PK\x05\x06")
    count, _, pos = struct.unpack_from("<HII", b, eocd + 10)
    for _ in range(count):
        nl, el, cl = struct.unpack_from("<HHH", b, pos + 28)
        local = struct.unpack_from("<I", b, pos + 42)[0]
        b[pos + 12:pos + 16] = bytes(4)
        b[local + 10:local + 14] = bytes(4)
        pos += 46 + nl + el + cl
    return bytes(b)


def tar_without_times(path):
    b = Path(path).read_bytes()
    if path.suffix == ".gz":
        b = gzip.decompress(b)
    elif path.suffix == ".bz2":
        b = bz2.decompress(b)
    b = bytearray(b)
    pos = 0
    while pos + 512 <= len(b) and any(b[pos:pos + 512]):
        size = int(bytes(b[pos + 124:pos + 136]).rstrip(b"\0 ") or b"0", 8)
        b[pos + 136:pos + 156] = bytes(20)  # mtime and checksum
        if b[pos + 156] == ord("x"):
            body = bytes(b[pos + 512:pos + 512 + size])
            kept = b"".join(l for l in body.splitlines(True) if b" mtime=" not in l)
            b[pos + 512:pos + 512 + size] = kept.ljust(size, b"\0")
        pos += 512 + (size + 511) // 512 * 512
    return bytes(b)


def same_tree(a, b):
    cmp = filecmp.dircmp(a, b)
    if cmp.left_only or cmp.right_only or cmp.funny_files:
        return False
    _, mismatch, errors = filecmp.cmpfiles(a, b, cmp.common_files, shallow=False)
    if mismatch or errors:
        return False
    return all(same_tree(Path(a) / d, Path(b) / d) for d in cmp.common_dirs)


# name, command template, output kind, source tree for extract checks.
# {w} is the work directory, {out} a per-run output path.
CASES = [
    ("list-many-zip", "--json l {w}/arc/many.zip", "stdout", None),
    ("test-many-zip", "--json t {w}/arc/many.zip", "stdout", None),
    ("extract-many-zip", "x {w}/arc/many.zip -o {out} --overwrite replace", "tree", "src/many"),
    ("create-many-zip", "c {out}.zip {w}/src/many", "zip", None),
    ("test-big-zip", "--json t {w}/arc/big.zip", "stdout", None),
    ("extract-big-zip", "x {w}/arc/big.zip -o {out} --overwrite replace", "tree", "src/big"),
    ("create-big-zip", "c {out}.zip {w}/src/big", "zip", None),
    ("test-enc-zip", "--json t {w}/arc/enc.zip -p bench-secret", "stdout", None),
    ("create-enc-many-zip", "c {out}.zip {w}/src/many/d000 {w}/src/many/d001 -p bench-secret", "none", None),
    ("list-many-tgz", "--json l {w}/arc/many.tar.gz", "stdout", None),
    ("test-big-tgz", "--json t {w}/arc/big.tar.gz", "stdout", None),
    ("list-big-tgz", "--json l {w}/arc/big.tar.gz", "stdout", None),
    ("extract-many-tgz", "x {w}/arc/many.tar.gz -o {out} --overwrite replace", "tree", "src/many"),
    ("create-big-tgz", "c {out}.tar.gz {w}/src/big", "tar", None),
    ("create-many-tar", "c {out}.tar {w}/src/many", "tar", None),
    ("list-big-tar", "--json l {w}/arc/big.tar", "stdout", None),
    ("test-big-tzst", "--json t {w}/arc/big.tar.zst", "stdout", None),
    ("create-big-tzst", "c {out}.tar.zst {w}/src/big", "none", None),
    ("test-mid-tbz2", "--json t {w}/arc/mid.tar.bz2", "stdout", None),
    ("test-many-tbz2", "--json t {w}/arc/many.tar.bz2", "stdout", None),
    ("create-mid-bz2", "c {out}.bz2 {w}/src/mid/mid.bin", "bytes", None),
    ("test-mid-bz2", "--json t {w}/arc/mid.bz2", "stdout", None),
    ("create-mid-gz", "c {out}.gz {w}/src/mid/mid.bin", "bytes", None),
    ("test-mid-gz", "--json t {w}/arc/mid.gz", "stdout", None),
    ("hash-many-crc32", "--json h {w}/src/many --algo crc32", "stdout", None),
    ("hash-many-sha256", "--json h {w}/src/many --algo sha256", "stdout", None),
    ("hash-big-crc32", "--json h {w}/src/big --algo crc32", "stdout", None),
    ("hash-big-sha1", "--json h {w}/src/big --algo sha1", "stdout", None),
    ("hash-big-sha256", "--json h {w}/src/big --algo sha256", "stdout", None),
]

SETUP = [
    "c {w}/arc/many.zip {w}/src/many",
    "c {w}/arc/big.zip {w}/src/big",
    "c {w}/arc/enc.zip {w}/src/mid -p bench-secret",
    "c {w}/arc/many.tar.gz {w}/src/many",
    "c {w}/arc/big.tar.gz {w}/src/big",
    "c {w}/arc/big.tar {w}/src/big",
    "c {w}/arc/big.tar.zst {w}/src/big",
    "c {w}/arc/mid.tar.bz2 {w}/src/mid",
    "c {w}/arc/many.tar.bz2 {w}/src/many",
    "c {w}/arc/mid.bz2 {w}/src/mid/mid.bin",
    "c {w}/arc/mid.gz {w}/src/mid/mid.bin",
]


def run(exe, template, work, out, timeout):
    args = template.format(w=work.as_posix(), out=out.as_posix()).split()
    start = time.perf_counter_ns()
    proc = subprocess.run([str(exe), *args], capture_output=True, timeout=timeout)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    if proc.returncode != 0:
        raise RuntimeError(f"{exe} {' '.join(args)} failed: {proc.stderr.decode(errors='replace')}")
    return elapsed, proc.stdout


def output_key(kind, out, stdout, work, source):
    if kind == "stdout":
        return stdout
    if kind == "tree":
        if not same_tree(out / Path(source).name, work / source):
            raise ValueError(f"extracted tree differs from {source}")
        return None
    if kind == "none":
        return None
    path = next(out.parent.glob(out.name + ".*"))
    if kind == "bytes":
        return path.read_bytes()
    if kind == "zip":
        return zip_without_times(path)
    if kind == "tar":
        return tar_without_times(path)
    raise ValueError(kind)


def clear(out):
    shutil.rmtree(out, ignore_errors=True)
    for p in out.parent.glob(out.name + ".*"):
        p.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--baseline-rarc", type=Path, required=True)
    parser.add_argument("--candidate-rarc", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--warmups", type=int, default=1)
    parser.add_argument("--cases", default=".*", help="regular expression over case names")
    parser.add_argument("--big-mib", type=int, default=256, help="size of the large file (multiple of 16)")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    exes = {"baseline": args.baseline_rarc.resolve(strict=True),
            "candidate": args.candidate_rarc.resolve(strict=True)}
    work = args.work_dir.resolve()
    (work / "arc").mkdir(parents=True, exist_ok=True)
    (work / "out").mkdir(parents=True, exist_ok=True)
    make_fixtures(work, args.big_mib)
    for template in SETUP:
        target = Path(template.split()[1].format(w=work.as_posix()))
        if not target.exists():
            run(exes["baseline"], template, work, work, args.timeout)

    selected = re.compile(args.cases)
    results = {}
    for name, template, kind, source in CASES:
        if not selected.search(name):
            continue
        times = {label: [] for label in exes}
        for i in range(args.warmups + args.samples):
            keys = {}
            order = list(exes) if i % 2 == 0 else list(reversed(exes))
            for label in order:
                out = work / "out" / f"{name}-{label}"
                clear(out)
                elapsed, stdout = run(exes[label], template, work, out, args.timeout)
                keys[label] = output_key(kind, out, stdout, work, source)
                clear(out)
                if i >= args.warmups:
                    times[label].append(elapsed)
            if keys["baseline"] != keys["candidate"]:
                raise ValueError(f"{name}: outputs differ between builds")
        entry = {label: {"samples_ms": v, "median_ms": statistics.median(v),
                         "p95_ms": sorted(v)[math.ceil(0.95 * len(v)) - 1]} for label, v in times.items()}
        entry["median_speedup"] = entry["baseline"]["median_ms"] / entry["candidate"]["median_ms"]
        entry["outputs"] = "identical" if kind != "none" else "not compared"
        results[name] = entry
        print(f"{name:<22} {entry['baseline']['median_ms']:10.1f} -> {entry['candidate']['median_ms']:10.1f} ms"
              f"  {entry['median_speedup']:6.2f}x", flush=True)

    report = {"platform": platform.platform(), "processor": platform.processor(),
              "samples_per_binary": args.samples, "warmups": args.warmups,
              "executables": {k: str(v) for k, v in exes.items()}, "cases": results}
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
