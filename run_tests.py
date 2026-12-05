#!/usr/bin/env python3
"""Build and test Towline 0.2.

  1. strict native build (g++, -Werror) with mocked Windows APIs
  2. unit tests for snapshot diffs, one-shot compatibility, watch mode, and recovery
  3. JSON sample validation against Python's json module
  4. optional second native compiler pass (clang++ or zig c++)
  5. optional Windows x64 build and PE/import-table inspection

usage: run_tests.py [--zig <path-to-zig>] [--cxx <mingw-w64-g++>] [--no-exe]

The Windows build is skipped (not failed) when no cross-compiler is available.
Needs Python 3.7+ and g++. The test output directory is build/ next to this script.
"""
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(HERE, "build")
# development layout: towline.cpp next to this file; shipped layout: one level up
SRC = os.path.join(HERE, "towline.cpp")
if not os.path.exists(SRC):
    SRC = os.path.join(os.path.dirname(HERE), "towline.cpp")
TEST = os.path.join(HERE, "test_towline.cpp")
# shipped layout: towline.cpp is one level up, so the test's #include "towline.cpp" needs -I
INC = [] if os.path.dirname(SRC) == HERE else ["-I", os.path.dirname(HERE)]
STRICT = ["-std=c++17", "-Wall", "-Wextra", "-Wshadow", "-Wconversion", "-Werror"]

results = {"steps": [], "ok": True}


def step(name, ok, detail=""):
    results["steps"].append({"name": name, "ok": bool(ok), "detail": detail})
    results["ok"] = results["ok"] and bool(ok)
    print(("PASS  " if ok else "FAIL  ") + name + (f"  {detail}" if detail else ""))


def run(cmd, capture=True):
    try:
        proc = subprocess.run(cmd, capture_output=capture, text=True)
    except OSError as ex:  # compiler or interpreter missing: report it as a failed step
        return 127, f"{cmd[0]}: {ex}"
    return proc.returncode, (proc.stdout or "") + (proc.stderr or "")


def validate_samples(dir_path):
    problems = []
    checked = 0
    for name in sorted(os.listdir(dir_path)):
        raw = open(os.path.join(dir_path, name), "rb").read()
        text = raw.decode("utf-8")  # raises on invalid UTF-8
        if not text.endswith("\n") or text.count("\n") > 1 and "pretty" not in name:
            problems.append(f"{name}: line endings")
        doc = json.loads(text)  # raises on invalid JSON
        body = text[:-1]
        indent = 2 if "pretty" in name else None
        canonical = json.dumps(doc, ensure_ascii=False, indent=indent,
                               separators=None if indent else (",", ":"))
        if canonical != body:
            problems.append(f"{name}: not byte-identical to json.dumps")
            for i, (a, b) in enumerate(zip(canonical, body)):
                if a != b:
                    problems.append(f"    first difference at {i}: {canonical[max(0,i-30):i+30]!r} vs {body[max(0,i-30):i+30]!r}")
                    break
        checked += 1
    return checked, problems


def pe_info(path):
    data = open(path, "rb").read()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\0\0":
        return {"error": "not a PE file"}
    machine, nsec = struct.unpack_from("<HH", data, pe_off + 4)
    opt_magic = struct.unpack_from("<H", data, pe_off + 24)[0]
    subsys = struct.unpack_from("<H", data, pe_off + 24 + 68)[0]
    dlls = sorted({m.decode() for m in __import__("re").findall(rb"[A-Za-z0-9_\-\.]+\.dll", data)})
    return {
        "machine": {0x8664: "x86-64", 0x14C: "i386", 0xAA64: "arm64"}.get(machine, hex(machine)),
        "magic": {0x20B: "PE32+", 0x10B: "PE32"}.get(opt_magic, hex(opt_magic)),
        "subsystem": {2: "GUI", 3: "console"}.get(subsys, subsys),
        "sections": nsec,
        "size": len(data),
        "dll_refs": dlls,
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def option(args, name):
    return args[args.index(name) + 1] if name in args else None


def main():
    os.makedirs(BUILD, exist_ok=True)
    args = sys.argv[1:]
    zig = option(args, "--zig") or shutil.which("zig")
    clang = shutil.which("clang++")
    cxx = option(args, "--cxx") or shutil.which("x86_64-w64-mingw32-g++")

    # 1. native tests
    exe_test = os.path.join(BUILD, "test_towline")
    rc, out = run(["g++", *STRICT, *INC, "-DTOWLINE_MOCK", "-DTOWLINE_NO_MAIN", TEST, "-o", exe_test])
    step("native test build (g++, -Werror)", rc == 0, out.strip().splitlines()[-1] if out.strip() else "")
    if rc == 0:
        rc, out = run([exe_test, "unit", BUILD])
        step("unit + command-line tests", rc == 0, out.strip().splitlines()[-1] if out.strip() else "no output")
        if rc != 0:
            print(out)
        results["unit_test_output"] = out.strip()
        # 2. samples
        samples = os.path.join(BUILD, "samples")
        os.makedirs(samples, exist_ok=True)
        for old in os.listdir(samples):
            os.remove(os.path.join(samples, old))
        rc, out = run([exe_test, "--dump", BUILD])
        step("sample documents written", rc == 0, out.strip())
        checked, problems = validate_samples(samples)
        step("samples are valid JSON and byte-identical to json.dumps", not problems,
             f"{checked} files" + ("" if not problems else " | " + "; ".join(problems)))
        results["sample_problems"] = problems

    # 3. second native compiler pass, independent of the Windows cross-build
    if zig is not None or clang is not None:
        compiler = [zig, "c++"] if zig is not None else [clang]
        exe_second = os.path.join(BUILD, "test_towline_second")
        rc, out = run([*compiler, *STRICT, *INC, "-DTOWLINE_MOCK", "-DTOWLINE_NO_MAIN", TEST, "-o", exe_second])
        step("second native compiler build (-Werror)", rc == 0,
             out.strip().splitlines()[-1] if out.strip() else "")
        if rc == 0:
            rc, out = run([exe_second, "unit", BUILD])
            step("second compiler unit tests", rc == 0,
                 out.strip().splitlines()[-1] if out.strip() else "no output")
            if rc != 0:
                print(out)

    # 4. Windows build
    if "--no-exe" in args:
        print("SKIP  Windows build (--no-exe)")
        results["windows_build"] = "skipped by --no-exe"
    elif zig is None and cxx is None:
        print("SKIP  Windows build (neither zig nor x86_64-w64-mingw32-g++ found)")
        results["windows_build"] = "skipped, no cross compiler"
    else:
        exe_win = os.path.join(BUILD, "towline.exe")
        if zig is not None:
            label = "Windows x64 build (zig c++, -target x86_64-windows-gnu, -Werror)"
            cmd = [zig, "c++", "-target", "x86_64-windows-gnu", *STRICT, "-O2", "-static",
                   SRC, "-o", exe_win, "-lrpcrt4", "-ladvapi32"]
        else:
            label = f"Windows x64 build ({os.path.basename(cxx)}, -Werror)"
            cmd = [cxx, *STRICT, "-O2", "-static", SRC, "-o", exe_win, "-lrpcrt4", "-ladvapi32"]
        rc, out = run(cmd)
        results["windows_build"] = label if rc == 0 else "failed"
        step(label, rc == 0, out.strip().splitlines()[-1] if out.strip() else "")
        if rc != 0:
            print(out)
        elif os.path.exists(exe_win):
            info = pe_info(exe_win)
            results["pe"] = info
            dlls = [d.lower() for d in info["dll_refs"]]
            step("PE is x86-64, console, links rpcrt4 + advapi32, no C++ runtime DLL",
                 info.get("machine") == "x86-64" and "rpcrt4.dll" in dlls and "advapi32.dll" in dlls
                 and not any("stdc++" in d or "libgcc" in d for d in dlls),
                 json.dumps(info))

    with open(os.path.join(BUILD, "report.json"), "w") as fh:
        json.dump(results, fh, indent=2)
    print("OVERALL:", "PASS" if results["ok"] else "FAIL")
    return 0 if results["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
