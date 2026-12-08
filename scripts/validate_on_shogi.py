"""SHOGI で、petad_dev の出力が oracle とバイト一致するかを全量で確かめる。
本番の GUI・常駐 petad・runtime/petad・配備先には触らない。採掘を止めているとき（メモリに余裕があるとき）に使う。

  python scripts\\validate_on_shogi.py [--snapshot PATH] [--fast HEADER ...] [--skip-oracle] [--skip-production]

手順:
 1. 空きメモリと空きディスクを確かめる（足りなければ何もしない）。
 2. build_dev.sh で petad_dev（ref と safe 入り）と、--fast ごとの高速版をビルドする。
 3. 直近の完成 snapshot を作業フォルダへ写す。
 4. oracle（YO-MATERIAL.exe makebook peta_shock）で全量を作る。
 5. 本番の petad.exe（2026-11-04 版）で load→solve→write（11-04 以降の一致の確認）。
 6. petad_dev で load→solve（ref）→write、solver safe→solve-compare→write。
 7. 高速版ごとに load→solver fast→solve-compare→write。
 8. すべての出力の SHA-256 を oracle と比べ、report.json と report.md を書く。
"""

import argparse
import ctypes
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
YOSC = Path(os.environ.get("YOSC") or r"C:\path\to\YOSC")
BACKUP = YOSC / "runtime" / "gui" / "book" / "backup"
ORACLE = YOSC / "runtime" / "material128" / "YO-MATERIAL.exe"
PRODUCTION = YOSC / "runtime" / "petad" / "petad.exe"
BASH = Path(r"C:\msys64\usr\bin\bash.exe")
BELOW = subprocess.BELOW_NORMAL_PRIORITY_CLASS


class MemoryStatus(ctypes.Structure):
    _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong), ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong), ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong), ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong), ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


def free_memory_gb():
    m = MemoryStatus()
    m.dwLength = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.ullAvailPhys / 2**30


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 24), b""):
            h.update(block)
    return h.hexdigest()


def log(msg):
    print(f"[{datetime.datetime.now():%H:%M:%S}] {msg}", flush=True)


def latest_snapshot():
    files = [p for p in BACKUP.glob("book_miner-*.ybb") if re.fullmatch(r"book_miner-\d{14}_\d+\.ybb", p.name)]
    if not files:
        sys.exit(f"完成 snapshot が見つからない: {BACKUP}")
    return max(files, key=lambda p: p.name)


def msys(path):
    p = str(Path(path).resolve()).replace("\\", "/")
    return "/" + p[0].lower() + p[2:]


def build(out, fast=None):
    cmd = f"{msys(REPO / 'build_dev.sh')} {msys(out)}" + (f" {msys(fast)}" if fast else "")
    log(f"build {out.name}")
    r = subprocess.run([str(BASH), "-lc", cmd], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"ビルド失敗 {out.name}:\n{r.stdout[-3000:]}\n{r.stderr[-3000:]}")


def drive(exe, commands):
    """petad へ命令を順に送り、各応答 JSON を返す。失敗したらそこで止める。"""
    p = subprocess.Popen([str(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, creationflags=BELOW)
    json.loads(p.stdout.readline())
    results = []
    try:
        for c in commands:
            log(f"  {exe.name}> {c}")
            p.stdin.write(c + "\n")
            p.stdin.flush()
            line = p.stdout.readline()
            r = json.loads(line) if line else {"ok": False, "error": "no response"}
            r["_command"] = c
            results.append(r)
            if not r.get("ok"):
                log(f"  失敗: {r}")
                break
    finally:
        try:
            p.stdin.write("quit\n")
            p.stdin.close()
        except OSError:
            pass
        p.wait()
    return results


def run_oracle(work, name_in, name_out, threads):
    commands = (f"usi\nsetoption name BookDir value {work.as_posix()}\n"
                "setoption name BookFile value no_book\nsetoption name FlippedBook value true\n"
                "setoption name USI_Hash value 1\nsetoption name Threads value 1\n"
                f"makebook peta_shock {name_in} {name_out} threads {threads}\nquit\n")
    log("oracle makebook peta_shock（10分ほど）")
    t = time.monotonic()
    with open(work / "oracle.log", "wb") as f:
        r = subprocess.run([str(ORACLE)], cwd=work, input=commands.encode(), stdout=f, stderr=subprocess.STDOUT, creationflags=BELOW)
    if r.returncode or not (work / name_out).exists():
        sys.exit(f"oracle が失敗した。{work / 'oracle.log'} を見ること。")
    return time.monotonic() - t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--snapshot", type=Path)
    ap.add_argument("--fast", type=Path, action="append", default=[], help="高速版 solver のヘッダー（複数可）")
    ap.add_argument("--work", type=Path, default=Path(r"C:\petad_work"))
    ap.add_argument("--threads", type=int, default=3)
    ap.add_argument("--oracle-threads", type=int, default=2)
    ap.add_argument("--min-free-gb", type=float, default=12.0)
    ap.add_argument("--skip-oracle", action="store_true")
    ap.add_argument("--skip-production", action="store_true")
    args = ap.parse_args()

    free = free_memory_gb()
    if free < args.min_free_gb:
        sys.exit(f"空きメモリ {free:.1f}GB < {args.min_free_gb}GB。採掘を止めてから実行すること（本番に影響させないため）。")
    snapshot = args.snapshot or latest_snapshot()
    work = args.work / datetime.datetime.now().strftime("%Y%m%dT%H%M%S")
    work.mkdir(parents=True)
    if shutil.disk_usage(work).free < snapshot.stat().st_size * 8:
        sys.exit("空きディスクが足りない（snapshot の8倍を目安）。")
    log(f"空きメモリ {free:.1f}GB / snapshot {snapshot.name} / 作業 {work}")

    dev = work / "petad_dev.exe"
    build(dev)
    fast_exes = []
    for i, header in enumerate(args.fast):
        exe = work / f"petad_fast{i}.exe"
        build(exe, header)
        fast_exes.append((header, exe))

    shutil.copy2(snapshot, work / "input.ybb")
    inp = work / "input.ybb"
    report = {"snapshot": str(snapshot), "snapshot_sha256": sha256(inp), "work": str(work),
              "git": subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip(),
              "free_memory_gb_at_start": round(free, 1), "runs": {}, "sha256": {}}

    if not args.skip_oracle:
        report["oracle_s"] = round(run_oracle(work, "input.ybb", "oracle.ybb", args.oracle_threads), 1)
        report["sha256"]["oracle"] = sha256(work / "oracle.ybb")

    def petad_run(name, exe, solver_cmds):
        out = work / f"{name}.ybb"
        cmds = [f"threads {args.threads}", f"load {inp}"] + solver_cmds + [f"write {out}"]
        report["runs"][name] = drive(exe, cmds)
        if out.exists():
            report["sha256"][name] = sha256(out)

    if not args.skip_production:
        petad_run("production", PRODUCTION, ["solve"])
    petad_run("dev_ref", dev, ["solver ref", "solve"])
    petad_run("dev_safe", dev, ["solver safe", "solve-compare"])
    for i, (header, exe) in enumerate(fast_exes):
        petad_run(f"dev_fast{i}", exe, ["solver fast", "solve-compare"])
        report["runs"][f"dev_fast{i}"].insert(0, {"header": str(header)})

    oracle_sha = report["sha256"].get("oracle")
    report["match_oracle"] = {k: (v == oracle_sha) for k, v in report["sha256"].items() if k != "oracle"} if oracle_sha else None
    (work / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    lines = [f"# petad_dev 全量検証 {work.name}", "", f"- snapshot: `{snapshot.name}`（SHA-256 `{report['snapshot_sha256']}`）",
             f"- petad_dev: `{report['git']}`", f"- 開始時の空きメモリ: {report['free_memory_gb_at_start']}GB", "",
             "| 出力 | SHA-256 | oracle と一致 |", "|---|---|---|"]
    for k, v in report["sha256"].items():
        match = "—" if k == "oracle" or not oracle_sha else ("○" if v == oracle_sha else "×")
        lines.append(f"| {k} | `{v}` | {match} |")
    lines += ["", "| 実行 | solve 合計 | values | policy | ties | 区間 |", "|---|---|---|---|---|---|"]
    for name, results in report["runs"].items():
        for r in results:
            if r.get("cmd") == "solve":
                t = r.get("timings", {})
                lines.append(f"| {name} | {r.get('total_s', 0):.1f} | {r.get('values_s', 0):.1f} | {r.get('policy_s', 0):.1f} | "
                             f"{r.get('ties_s', 0):.1f} | {', '.join(f'{k} {v:.1f}' for k, v in t.items())} |")
    (work / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    log(f"終わった: {work / 'report.md'}")
    print("\n".join(lines))
    bad = [k for k, ok in (report["match_oracle"] or {}).items() if not ok]
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
