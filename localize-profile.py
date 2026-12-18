#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Translate Windows clang-cl 22 IR profile paths between the checkout and a portable copy.

Run with --source, --build, --profile, --output and --llvm (LLVM bin directory).
Default: localize portable names. --publish: make a portable copy from a local
profile. Never publish the localized output. Check the portable copy separately
for identifying information. This is a path transformer, not a privacy filter.
"""
import argparse
import hashlib
import os
from pathlib import Path, PureWindowsPath
import re
import subprocess
import tempfile

# XXH3-64, seed 0, for the paths occurring in this profile. The tag is the
# low 32 bits in uppercase hex. See LLVM's MicrosoftMangle.cpp and the
# xxHash specification by Yann Collet. Longer local paths require xxhash.
M64 = (1 << 64) - 1
P64_1 = 0x9E3779B185EBCA87
PRIME_MX1 = 0x165667919E3779F9
SECRET = bytes.fromhex(
    "b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671f"
    "cb79e64eccc0e578825ad07dccff7221b8084674f743248ee03590e6813a264c"
    "3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8"
    "a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364"
    "eac5ac8334d3ebc3c581a0fffa1363eb170ddd51b7f0da49d31655262 9d4689e"
    "2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e".replace(" ", ""))
assert len(SECRET) == 192


def r64(b, i):
    return int.from_bytes(b[i:i + 8], "little")


def avalanche(h):
    h ^= h >> 37
    h = (h * PRIME_MX1) & M64
    h ^= h >> 32
    return h


def mix16(b, i, s):
    lo = r64(b, i) ^ r64(SECRET, s)
    hi = r64(b, i + 8) ^ r64(SECRET, s + 8)
    p = lo * hi
    return ((p & M64) ^ (p >> 64)) & M64


def xxh3_64(b):
    n = len(b)
    if 17 <= n <= 128:
        acc = (n * P64_1) & M64
        if n > 32:
            if n > 64:
                if n > 96:
                    acc += mix16(b, 48, 96) + mix16(b, n - 64, 112)
                acc += mix16(b, 32, 64) + mix16(b, n - 48, 80)
            acc += mix16(b, 16, 32) + mix16(b, n - 32, 48)
        acc += mix16(b, 0, 0) + mix16(b, n - 16, 16)
        return avalanche(acc & M64)
    if 129 <= n <= 240:
        acc = (n * P64_1) & M64
        for i in range(8):
            acc = (acc + mix16(b, 16 * i, 16 * i)) & M64
        acc = avalanche(acc)
        for i in range(8, n // 16):
            acc = (acc + mix16(b, 16 * i, 16 * (i - 8) + 3)) & M64
        acc = (acc + mix16(b, n - 16, 136 - 17)) & M64
        return avalanche(acc)
    raise ValueError(f"length {n} not supported (17..240 only)")


def anon_value(path):
    """The ?A0x value for a main-file path string exactly as the compiler received it."""
    return format(xxh3_64(path.encode("utf-8")) & 0xFFFFFFFF, "X")

TAG = re.compile(r"\?A0x([0-9A-Fa-f]{1,8})@")
ABS = re.compile(r"(?i)[a-z]:[\\/]|\\\\[^\\]+\\|(?:^|\s)/(?:home|users|mnt|var|tmp)/")
GENERATED = "build/release/"


def tag(path):
    try:
        return anon_value(path)
    except ValueError:
        try:
            import xxhash
        except ImportError:
            raise SystemExit("Choose a shorter checkout path or install xxhash for this Python.")
        return format(xxhash.xxh3_64_intdigest(path.encode()) & 0xffffffff, "X")


def mapped(path, source, build, publish):
    if publish:
        # A build may live inside the checkout.
        for base, prefix in sorted([(build, GENERATED), (source, "")],
                                   key=lambda pair: len(pair[0]), reverse=True):
            if path.startswith(base):
                rel = path[len(base):].replace("\\", "/")
                if not prefix and rel.startswith(GENERATED):
                    raise ValueError("Source path clashes with generated prefix")
                break
        else:
            raise ValueError("Unrecognized local path outside the specified source and build")
    else:
        prefix = GENERATED if path.startswith(GENERATED) else ""
        base = build if prefix else source
        rel = path[len(prefix):]
    if (not rel or ":" in rel or "\\" in rel or any(c in (".", "..", "") for c in rel.split("/"))
            or PureWindowsPath(rel).is_absolute()):
        raise ValueError("Unsafe or ambiguous relative profile path")
    return prefix + rel if publish else base + rel.replace("/", "\\")


def convert(data, source, build, publish):
    names = {}
    before = {}
    after = {}
    ntags = nlines = 0
    out = []
    for line in data.split("\n"):
        if ";" in line and not line.startswith("#"):
            path, sym = line.split(";", 1)
            if path not in names:
                names[path] = mapped(path, source, build, publish)
            dest = names[path]
            if "?A0x" in sym:
                old = before.setdefault(path, tag(path))
                if set(TAG.findall(sym)) != {old}:
                    raise ValueError("Unknown or mixed anonymous-namespace spelling")
                new = after.setdefault(dest, tag(dest))
                sym = sym.replace("?A0x" + old + "@", "?A0x" + new + "@")
                ntags += 1
            line = dest + ";" + sym
            nlines += 1
        elif "?A0x" in line:
            raise ValueError("Unscoped anonymous-namespace tag")
        out.append(line)
    if not names or len(set(names.values())) != len(names):
        raise ValueError("Missing file-local records or colliding paths")
    if len(set(after.values())) != len(after):
        raise ValueError("Collision between anonymous-namespace path hashes")
    result = "\n".join(out)
    if publish and (ABS.search(result) or any(x.lower() in result.lower() for x in (source, build))):
        raise ValueError("Absolute path left after publication transform")
    return result, (len(names), nlines, ntags)


def text(pd, profile):
    data = subprocess.check_output([pd, "merge", "--instr", "--text", "-o", "-", profile])
    return data.decode("utf8").replace("\r\n", "\n")


def summary(pd, profile):
    report = subprocess.check_output([pd, "show", "--instr", profile]).decode("utf8")
    if "Instrumentation level: IR" not in report:
        raise ValueError("Expected an IR profile")
    totals = re.findall(r"^(Total functions|Total count|Total number of blocks|Maximum function count): (\d+)",
                        report, re.MULTILINE)
    if len(totals) != 4 or not all(int(v) for _, v in totals):
        raise ValueError("Incomplete profile summary")
    return dict(totals)


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("profile", "source", "build", "output", "llvm"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--publish", action="store_true")
    args = parser.parse_args()
    if os.name != "nt":
        raise SystemExit("This profile is for clang-cl 22 on Windows x64")
    pd = args.llvm / "llvm-profdata.exe"
    if not re.search(rb"LLVM version 22\.", subprocess.check_output([pd, "--version"])):
        raise SystemExit("Use LLVM 22 matching the training compiler")
    source, build = (os.path.abspath(d).rstrip("\\") + "\\" for d in (args.source, args.build))
    if source.casefold() == build.casefold():
        raise SystemExit("Use a separate build directory")
    output = args.output
    if output.resolve() == args.profile.resolve() or (output.exists() and output.samefile(args.profile)):
        raise SystemExit("Input and output must be distinct")
    if output.suffix.lower() != ".profdata":
        raise SystemExit("Use a .profdata output file")
    if not args.publish and output.name.lower() == "headchii-oot.profdata":
        raise SystemExit("Use a distinct local output name")
    totals = summary(pd, args.profile)
    inp = text(pd, args.profile)
    transformed, metrics = convert(inp, source, build, args.publish)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        txt, packed = Path(tmp)/"records.txt", Path(tmp)/"new.profdata"
        txt.write_bytes(transformed.encode("utf8"))
        subprocess.run([pd, "merge", "--instr", "-o", packed, txt], check=True)
        if summary(pd, packed) != totals:
            raise ValueError("Profile totals changed")
        check = text(pd, packed)
        reverse, reverse_metrics = convert(check, source, build, not args.publish)
        def canonical(profile):
            # LLVM reorders records by symbol name when rebuilding an index.
            header, functions = profile.split(":ir\n", 1)
            return header, sorted(functions.rstrip("\n").split("\n\n"))
        if reverse_metrics != metrics or canonical(reverse) != canonical(inp):
            raise ValueError("Decoded records changed during round trip")
        os.replace(packed, output)
    print("PORTABLE" if args.publish else "LOCAL ONLY",
          "paths=%d records_and_targets=%d tagged=%d" % metrics)
    print(" ".join(k + "=" + v for k,v in totals.items()))
    print("SHA256", hashlib.sha256(output.read_bytes()).hexdigest())


if __name__ == "__main__":
    run()
