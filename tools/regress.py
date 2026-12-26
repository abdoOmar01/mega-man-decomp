"""Regression suite: replays tests/cases.yaml and checks the per-frame logs.

  python tools/regress.py            compare recompiled build against golden logs
  python tools/regress.py --diff     also run the reference interpreter and
                                     require identical logs (strongest check)
  python tools/regress.py --update   rewrite golden logs (after verifying --diff)

Golden logs catch regressions in the runtime (PPU/APU/IO) that both execution
modes would share; --diff catches recompiler/override errors.
"""
import argparse
import os
import subprocess
import sys
import tempfile

import yaml

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.join(ROOT, "tests")


def run(exe, case, log, interp=False):
    cmd = [exe, "--headless", "--frames", str(case["frames"]),
           "--replay", os.path.join(TESTS, case["replay"]), "--ramlog", log, "-v"]
    for p in case.get("pokes", []):
        cmd += ["--poke", p]
    if interp:
        cmd.append("--interp")
    p = subprocess.run(cmd, capture_output=True, text=True)
    fallback = [l for l in p.stderr.splitlines() if l.startswith("dispatch calls")]
    return p.returncode, p.stderr, fallback[0] if fallback else ""


def first_diff(a, b):
    la, lb = open(a).read().splitlines(), open(b).read().splitlines()
    for i, (x, y) in enumerate(zip(la, lb)):
        if x != y:
            return "frame %d: %s | %s" % (i + 1, x, y)
    if len(la) != len(lb):
        return "length %d vs %d" % (len(la), len(lb))
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=os.path.join(ROOT, "build", "cmake", "megaman.exe"))
    ap.add_argument("--diff", action="store_true")
    ap.add_argument("--update", action="store_true")
    ap.add_argument("only", nargs="*")
    args = ap.parse_args()

    cases = yaml.safe_load(open(os.path.join(TESTS, "cases.yaml")))["cases"]
    tmp = tempfile.mkdtemp(prefix="mmreg")
    golden_dir = os.path.join(TESTS, "golden")
    os.makedirs(golden_dir, exist_ok=True)
    failed = 0
    for case in cases:
        if args.only and case["name"] not in args.only:
            continue
        log = os.path.join(tmp, case["name"] + ".log")
        rc, err, stats = run(args.exe, case, log)
        status = []
        if rc != 0:
            print("%-14s CRASH rc=%d\n%s" % (case["name"], rc, err[-1500:]))
            failed += 1
            continue
        if args.diff:
            ilog = os.path.join(tmp, case["name"] + ".interp.log")
            rc2, err2, _ = run(args.exe, case, ilog, interp=True)
            d = first_diff(log, ilog) if rc2 == 0 else "interpreter crashed"
            status.append("interp: " + ("identical" if not d else "DIVERGED " + d))
            failed += bool(d)
        golden = os.path.join(golden_dir, case["name"] + ".log")
        if args.update:
            with open(log) as src, open(golden, "w") as dst:
                dst.write(src.read())
            status.append("golden: updated")
        elif os.path.exists(golden):
            d = first_diff(log, golden)
            status.append("golden: " + ("match" if not d else "MISMATCH " + d))
            failed += bool(d)
        else:
            status.append("golden: missing (run --update)")
        print("%-14s %s   [%s]" % (case["name"], "; ".join(status), stats.replace("dispatch calls: ", "dispatch ")))
    print("FAILED: %d" % failed if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
