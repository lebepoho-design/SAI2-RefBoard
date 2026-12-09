#!/usr/bin/env python3
"""Mac native tests of the shared production core work/src/refcore.cpp.

Python 3.9 stdlib + the installed Apple clang++ only. Each test binary compiles the SAME
work/src/refcore.cpp the Windows DLL links (no model copy). Every compile/run command, exit code,
stdout and stderr is written under <M>/local-tests/logs/<timestamp>-<phase>/, with results.json
and the sha256 of every compiled source; one line per run is appended to runs.jsonl.

  python3 tools/mac/run_mac_tests.py --phase final

Exit 0 only if every selected test compiled and exited 0 in every variant.
"""
import argparse
import datetime
import hashlib
import json
import os
import pathlib
import subprocess
import sys

WORK = pathlib.Path(__file__).resolve().parents[2]
ROOT = WORK.parent
MAC = WORK / "tools" / "mac"
CORE = WORK / "src" / "refcore.cpp"
TESTS = ["test_r2_parse", "test_r8_backoff", "test_close_plan", "test_r4_recover", "test_r5_recovery", "test_r7_files"]
BASE_FLAGS = ["-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-DREFBOARD_TEST", "-I" + str(WORK / "src")]
VARIANTS = {
    "plain": [],
    "asan_ubsan": ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-sanitize-recover=undefined"],
}


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def write(path, text):
    path.write_text(text, encoding="utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--phase", required=True, help="label of this run, e.g. characterization, r2-red, r2-green, final")
    ap.add_argument("--tests", default=",".join(TESTS))
    ap.add_argument("--variants", default="plain,asan_ubsan")
    ap.add_argument("--timeout", type=int, default=120)
    a = ap.parse_args()
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_id = stamp + "-" + a.phase
    logdir = ROOT / "local-tests" / "logs" / run_id
    build = ROOT / "local-tests" / "build" / run_id
    logdir.mkdir(parents=True, exist_ok=False)
    build.mkdir(parents=True, exist_ok=False)
    tests = [t for t in a.tests.split(",") if t]
    variants = [v for v in a.variants.split(",") if v]
    clang = subprocess.run(["clang++", "--version"], capture_output=True, text=True)
    results = []
    all_ok = True
    for t in tests:
        src = MAC / (t + ".cpp")
        sources = [src, CORE]
        headers = [WORK / "src" / "refcore.h", WORK / "src" / "image_budget.h", MAC / "mac_check.h"]
        for v in variants:
            exe = build / (t + "-" + v)
            cmd = ["clang++"] + BASE_FLAGS + VARIANTS[v] + [str(s) for s in sources] + ["-o", str(exe)]
            stem = t + "." + v
            write(logdir / (stem + ".compile.cmd.txt"), " ".join(cmd) + "\n")
            c = subprocess.run(cmd, capture_output=True, text=True)
            write(logdir / (stem + ".compile.stdout.txt"), c.stdout)
            write(logdir / (stem + ".compile.stderr.txt"), c.stderr)
            rec = {
                "test": t, "variant": v, "compile_cmd": cmd, "compile_exit": c.returncode,
                "sources_sha256": {str(p.relative_to(ROOT)): sha256(p) for p in sources + headers if p.exists()},
                "run_cmd": None, "run_exit": None, "passes": None, "fails": None,
            }
            if c.returncode == 0:
                run = [str(exe)]
                rec["run_cmd"] = run
                write(logdir / (stem + ".run.cmd.txt"), " ".join(run) + "\n")
                env = dict(os.environ)
                scratch = build / (stem + ".scratch")
                scratch.mkdir()
                env["REFBOARD_MAC_SCRATCH"] = str(scratch)
                env.setdefault("ASAN_OPTIONS", "abort_on_error=0:halt_on_error=1")
                env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")
                try:
                    r = subprocess.run(run, capture_output=True, text=True, timeout=a.timeout, env=env)
                    rec["run_exit"] = r.returncode
                    out, err = r.stdout, r.stderr
                except subprocess.TimeoutExpired as e:
                    rec["run_exit"] = "timeout"
                    out = (e.stdout or b"").decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
                    err = "TIMEOUT after %ds\n" % a.timeout
                write(logdir / (stem + ".run.stdout.txt"), out)
                write(logdir / (stem + ".run.stderr.txt"), err)
                rec["passes"] = sum(1 for line in out.splitlines() if line.startswith("PASS "))
                rec["fails"] = [line[5:] for line in out.splitlines() if line.startswith("FAIL ")]
            ok = c.returncode == 0 and rec["run_exit"] == 0
            all_ok = all_ok and ok
            rec["ok"] = ok
            results.append(rec)
            print("%-18s %-11s compile=%s run=%s pass=%s fail=%s" % (t, v, c.returncode, rec["run_exit"], rec["passes"], rec["fails"]))
    summary = {
        "run_id": run_id, "phase": a.phase, "started": stamp, "ok": all_ok,
        "clang": clang.stdout.splitlines()[0] if clang.stdout else clang.stderr,
        "python": sys.version.split()[0], "logdir": str(logdir), "results": results,
    }
    write(logdir / "results.json", json.dumps(summary, ensure_ascii=False, indent=2))
    with open(ROOT / "local-tests" / "logs" / "runs.jsonl", "a", encoding="utf-8") as f:
        f.write(json.dumps({"run_id": run_id, "phase": a.phase, "ok": all_ok, "tests": tests, "variants": variants,
                            "failed": [(r["test"], r["variant"], r["fails"], r["compile_exit"], r["run_exit"]) for r in results if not r["ok"]]},
                           ensure_ascii=False) + "\n")
    print("RUN", run_id, "OK" if all_ok else "FAILED", "logs:", logdir)
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
