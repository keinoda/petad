#!/usr/bin/env python3
"""複数の petad を同じ snapshot で動かし、時間とメモリを比べる（Linux。本番のデータは使わない）。

  python3 test/integration/perf_compare.py --snapshot A.ybb [--next B.ybb] [--repeat 3] [--threads 3] [--responses OUT.jsonl] name=EXE [name=EXE ...]

各 exe について load → solve → write →（--next があれば）apply → solve → write を --repeat 回行い、中央値を出す。
メモリは /proc/<pid>/status の VmHWM（実メモリの最大）と VmPeak（アドレス空間の最大）を quit の直前に読む。
checked の exe では、高速版の検査の内訳（グラフの写し・子プロセス・突き合わせ）と子プロセスの最大メモリも出す。
出力の SHA-256 が exe の間で同じことも確かめる。--responses を付けると、solve の応答をそのまま1行ずつ書き出す（制限時間・時間枠・メモリ上限の値を見るため）。
"""
import argparse
import json
import statistics
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import Daemon, sha256  # noqa: E402


def status_kb(pid, key):
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith(key + ":"):
            return int(line.split()[1])
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--snapshot", required=True)
    ap.add_argument("--next")
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--threads", type=int, default=3)
    ap.add_argument("--json")
    ap.add_argument("--responses")
    ap.add_argument("exes", nargs="+")
    a = ap.parse_args()
    rows, shas, responses = {}, {}, []
    with tempfile.TemporaryDirectory(dir=Path(a.snapshot).parent) as tmp:
        for spec in a.exes:
            name, exe = spec.split("=", 1)
            runs = []
            for i in range(a.repeat):
                d = Daemon(exe, env={"PETAD_LEDGER_DIR": str(Path(tmp) / f"led-{name}")}, ready_timeout=600)
                d.ok(f"threads {a.threads}")
                m = {}
                m["load_s"] = d.ok(f"load {a.snapshot}", 7200)["total_s"]
                s = d.ok("solve", 7200)
                responses.append({"exe": name, "repeat": i, "after": "load", "response": s})
                m["solve_s"] = s["total_s"]
                m["solver_s"] = s["values_s"] + s["policy_s"] + s["ties_s"]
                fc = s.get("fast_check")
                if fc:
                    m.update(check_s=fc["total_s"], copy_s=fc["copy_s"], worker_s=fc["worker"]["wall_s"], worker_solve_s=fc["worker"]["solve_s"], compare_s=fc["compare_s"],
                             worker_peak_mb=fc["worker"]["peak_memory"] / 2**20, shared_mb=fc["shared_bytes"] / 2**20)
                    if not fc["identical"]:
                        raise SystemExit(f"{name}: fast check is not identical: {fc}")
                out = Path(tmp) / f"{name}-{i}.ybb"
                m["write_s"] = d.ok(f"write {out}", 7200)["total_s"]
                shas.setdefault("load", set()).add(sha256(out))
                out.unlink()
                if a.next:
                    m["apply_s"] = d.ok(f"apply {a.next}", 7200)["total_s"]
                    s = d.ok("solve", 7200)
                    responses.append({"exe": name, "repeat": i, "after": "apply", "response": s})
                    m["apply_solve_s"] = s["total_s"]
                    fc = s.get("fast_check")
                    if fc:
                        m.update(apply_check_s=fc["total_s"], apply_worker_peak_mb=fc["worker"]["peak_memory"] / 2**20)
                        if not fc["identical"]:
                            raise SystemExit(f"{name}: fast check after apply is not identical: {fc}")
                    out = Path(tmp) / f"{name}-{i}-next.ybb"
                    m["apply_write_s"] = d.ok(f"write {out}", 7200)["total_s"]
                    shas.setdefault("apply", set()).add(sha256(out))
                    out.unlink()
                m["rss_peak_mb"] = status_kb(d.p.pid, "VmHWM") / 1024
                m["vm_peak_mb"] = status_kb(d.p.pid, "VmPeak") / 1024
                d.quit()
                runs.append(m)
            rows[name] = {k: round(statistics.median(r[k] for r in runs), 3) for k in runs[0]}
    keys = []
    for r in rows.values():
        keys += [k for k in r if k not in keys]
    print(f"{'':18}" + "".join(f"{n:>14}" for n in rows))
    for k in keys:
        print(f"{k:18}" + "".join(f"{rows[n].get(k, float('nan')):>14.3f}" for n in rows))
    same = all(len(v) == 1 for v in shas.values())
    print("outputs identical across executables and repeats: " + ("yes" if same else "NO"))
    if a.responses:
        Path(a.responses).write_text("".join(json.dumps(r, ensure_ascii=False) + "\n" for r in responses), encoding="utf-8")
    if a.json:
        Path(a.json).write_text(json.dumps({"rows": rows, "outputs_identical": same}, indent=1))
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
