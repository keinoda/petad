#!/usr/bin/env python3
"""scripts/validate_full.py そのものの試験（Linux）。

正しい候補を認定すること、そして「偽の合格」を出さないこと（応答の項目が無い・identical が false・出力が無い／違う・
無応答・異常終了・oracle と不一致・検査の省略、のどれでも認定しないこと）を確かめる。

  python3 test/integration/test_validate.py --linux-work WORK --work DIR [--only name,name] [--jobs N]

  --linux-work  test/linux/build_linux.sh WORK release を済ませた作業フォルダ
  --work        この下に、実行のたびに新しい作業フォルダ（run-…）を作る。全部期待どおりなら、作ったものだけを消す（失敗があれば残す）。
                もとからあるファイルやフォルダは消さない。
git clone した作業コピーで動かすこと（検証スクリプトが git の commit と状態を確かめるので、.git の無いソースの写しでは始めない）。
git に未コミットの変更がある間は、正しい候補でも「認定しない（終了コード 3）」になる（それが正しい動作）。
"""
import argparse
import json
import os
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
VALIDATE = REPO / "scripts" / "validate_full.py"

# (名前, 包み方, 追加の引数, 期待する終了コード, 不合格になるはずの検査の名前の一部)
WRAPPED = [
    ("not_identical", 1, "fast_check.identical"),
    ("drop_fast_check", 1, "fast_check.identical"),
    ("drop_identical", 1, "fast_check.identical"),
    ("fewer_compared", 1, "全局面を突き合わせた"),
    ("ledger_failed", 1, "記録（ledger）に書けた"),
    ("no_output", 1, "出力ファイル candidate_checked.ybb がある"),
    ("corrupt_output", 1, "candidate_checked.ybb の SHA-256 が oracle と一致"),
    ("hang", 1, "プロセスが正常に終了した"),
    ("die", 1, "プロセスが正常に終了した"),
    ("bad_exit", 1, "プロセスが正常に終了した"),
    ("ready_ref", 1, "起動時の応答が ok・方式 checked"),
    ("faults_identical", 1, "判定が crash"),
    ("stale_write", 1, "失敗した apply の後は書き出せない"),
    ("no_memory_limit", 1, "メモリ上限つきの囲い"),
    ("not_contained", 1, "メモリ上限つきの囲い"),
    ("limit_fail_ran", 1, "メモリ上限を掛けられないときは、子を動かさない"),
    ("budget_too_large", 1, "solve の時間枠が GUI の待機制限"),
    ("budget_limited", 1, "時間枠のために削られていない"),
    ("no_budget_fields", 1, "solve の時間枠が GUI の待機制限"),
    ("budget_overrun", 1, "時間枠 budget_clip"),
    ("budget_no_skip", 1, "時間枠 budget_skip"),
]


def make_executable(path, text):
    path.write_text(text)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--linux-work", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--only", default="")
    ap.add_argument("--jobs", type=int, default=1, help="同時に走らせる場面の数（場面ごとに作業フォルダは別）")
    a = ap.parse_args()
    if subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"], capture_output=True).returncode != 0:
        print(f"git の作業コピーではない（または git が無い）: {REPO}\n"
              "この試験は git clone した作業コピーで動かすこと（検証スクリプトは git の commit と状態を確かめる。"
              ".git の無いソースの写しでは、どの場面も始められない）。")
        return 2
    lw = Path(a.linux_work).resolve()
    for need in ("ybb_gen", "oracle", "petad_ref_release"):
        if not (lw / "bin" / need).is_file():
            print(f"{lw / 'bin' / need} が無い。先に test/linux/build_linux.sh {a.linux_work} release を済ませること。")
            return 2
    parent = Path(a.work).resolve()
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=parent))
    print(f"作業フォルダ: {work}", flush=True)
    (work / "backup").mkdir()
    only = [x for x in a.only.split(",") if x]

    # 入力: 連続する2世代（名前は本番の backup と同じ形）。
    subprocess.run([str(lw / "bin" / "ybb_gen"), str(work / "gen"), "positions=8000", "generations=2", "add=200", "delete=80", "modify=120", "depth=1", "cycles=10", "seed=77"],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.move(str(work / "gen-000.ybb"), str(work / "backup" / "book_miner-20260101000000_1.ybb"))
    shutil.move(str(work / "gen-001.ybb"), str(work / "backup" / "book_miner-20260102000000_2.ybb"))
    inputs_before = {p.name: (p.stat().st_size, p.stat().st_mtime_ns) for p in (work / "backup").iterdir()}

    oracle = lw / "bin" / "oracle"
    production = lw / "bin" / "petad_ref_release"
    builder = REPO / "test" / "linux" / "build_candidate.sh"
    env = dict(os.environ, PETAD_LINUX_WORK=str(lw))
    dirty = bool(subprocess.run(["git", "-C", str(REPO), "status", "--porcelain", "--untracked-files=no"], capture_output=True, text=True).stdout.strip())
    base = [sys.executable, str(VALIDATE), "--backup", str(work / "backup"), "--oracle", str(oracle), "--production", str(production),
            "--min-free-gb", "0.5", "--threads", "3"] + (["--allow-dirty"] if dirty else [])
    good_code = 3 if dirty else 0

    results = []

    import concurrent.futures
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs))
    pending = []

    def run(name, extra, expect_code, expect_fail=None, builder_path=builder, timeout=3600):
        if only and name not in only:
            return
        pending.append(pool.submit(run_now, name, extra, expect_code, expect_fail, builder_path, timeout))

    def run_now(name, extra, expect_code, expect_fail, builder_path, timeout):
        out = work / "runs" / name
        out.mkdir(parents=True)
        cmd = base + ["--work", str(out), "--builder", str(builder_path)] + extra
        r = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=timeout)
        runs = sorted(p for p in out.iterdir() if p.is_dir())
        folder = runs[-1] if runs else None
        problems = []
        if r.returncode != expect_code:
            problems.append(f"exit code {r.returncode}, expected {expect_code}")
        if folder is None:
            if expect_code != 2:
                problems.append("no work folder")
        elif expect_code != 2:
            certified = (folder / "CERTIFIED.json").exists()
            rejected = (folder / "NOT_CERTIFIED.json").exists()
            if certified == rejected:
                problems.append("exactly one of CERTIFIED.json / NOT_CERTIFIED.json must exist")
            if certified != (expect_code == 0):
                problems.append(f"CERTIFIED.json exists={certified}")
            report = json.loads((folder / "report.json").read_text(encoding="utf-8")) if (folder / "report.json").exists() else {}
            failed = [c["name"] for c in report.get("checks", []) if c["status"] == "FAIL"]
            if expect_code == 1:
                if expect_fail and not any(expect_fail in f for f in failed):
                    problems.append(f"expected a failed check containing {expect_fail!r}; failed: {failed[:6]}")
                if (folder / "petad_checked.exe").exists() or not (folder / "REJECTED_petad_checked.exe.bin").exists():
                    problems.append("a rejected candidate must be renamed to REJECTED_petad_checked.exe.bin")
            else:
                if failed:
                    problems.append(f"unexpected failed checks: {failed[:6]}")
                if not (folder / "petad_checked.exe").exists():
                    problems.append("candidate exe is missing")
            if expect_code == 0:
                m = json.loads((folder / "CERTIFIED.json").read_text(encoding="utf-8"))
                import hashlib
                if m["candidate"]["sha256"] != hashlib.sha256((folder / "petad_checked.exe").read_bytes()).hexdigest() or m["skipped"] or m["checks_failed"]:
                    problems.append("CERTIFIED.json does not describe the candidate exe")
            if expect_code == 3 and not report.get("skipped"):
                problems.append("exit code 3 without a skipped check")
        ok = not problems
        results.append((name, ok, problems))
        print(f"{'PASS' if ok else 'FAIL'}  {name:22} exit {r.returncode}  {'; '.join(problems)}", flush=True)
        if not ok:
            print(r.stdout[-1500:], r.stderr[-800:])

    # 正しい候補。
    run("good", [], good_code)
    # 検査の省略は、不合格が無くても認定しない。
    run("skip_oracle", ["--skip-oracle"], 3)
    run("skip_production", ["--skip-production"], 3)
    run("skip_faults", ["--skip-faults"], 3)
    # GUI の待機制限が solve の時間枠（1,500 秒）より短い環境では、認定しない。
    run("gui_limit_shorter_than_budget", ["--gui-command-limit", "1000"], 1, "solve の時間枠が GUI の待機制限")

    # oracle が違うバイト列を出す（= 候補の出力が oracle と一致しない）。
    bad_oracle = work / "bad_oracle.py"
    make_executable(bad_oracle, f"""#!{sys.executable}
import subprocess, sys, os
r = subprocess.run([{str(oracle)!r}], stdin=sys.stdin)
p = "oracle.ybb"
if os.path.exists(p):
    with open(p, "r+b") as f:
        f.seek(os.path.getsize(p) - 3); b = f.read(1); f.seek(-1, 1); f.write(bytes([b[0] ^ 1]))
sys.exit(r.returncode)
""")
    run("oracle_differs", ["--oracle", str(bad_oracle)], 1, "SHA-256 が oracle と一致")
    failing_oracle = work / "failing_oracle.sh"
    make_executable(failing_oracle, "#!/bin/sh\ncat > /dev/null\nexit 1\n")
    run("oracle_fails", ["--oracle", str(failing_oracle)], 1, "oracle の出力を作った")
    # 場所の指定が誤っていたら始めない（何も認定しない）。
    run("production_missing", ["--production", str(work / "no_such_petad")], 2)
    run("oracle_missing", ["--oracle", str(work / "no_such_oracle")], 2)

    # 起動時の方式が checked でない候補（ビルド手順が DEFAULT_SOLVER を無視した）。
    ref_builder = work / "ref_builder.sh"
    make_executable(ref_builder, f"#!/bin/sh\nDEFAULT_SOLVER=Ref exec {shlex.quote(str(builder))} \"$@\"\n")
    run("built_as_ref", [], 1, "起動時の方式が checked", builder_path=ref_builder)
    # ビルドが失敗したら始めない（何も認定しない）。
    broken_builder = work / "broken_builder.sh"
    make_executable(broken_builder, "#!/bin/sh\necho no >&2\nexit 1\n")
    run("build_fails", [], 2, builder_path=broken_builder)

    # 応答や出力を1か所だけ変える包みを候補にする。
    for mode, code, expect in WRAPPED:
        wrapper_builder = work / f"builder_{mode}.sh"
        make_executable(wrapper_builder, f"""#!/bin/sh
set -e
{shlex.quote(str(builder))} "$1.real"
cat > "$1" <<WRAPPER
#!/bin/sh
exec {shlex.quote(sys.executable)} {shlex.quote(str(HERE / 'fake_petad.py'))} {mode} "$1.real" "\\$@"
WRAPPER
chmod +x "$1"
""")
        extra = ["--command-timeout", "20"] if mode == "hang" else []
        run(mode, extra, code, expect, builder_path=wrapper_builder)
    # 包みそのものが原因で落ちていないことの対照。
    wrapper_builder = work / "builder_pass.sh"
    make_executable(wrapper_builder, f"""#!/bin/sh
set -e
{shlex.quote(str(builder))} "$1.real"
cat > "$1" <<WRAPPER
#!/bin/sh
exec {shlex.quote(sys.executable)} {shlex.quote(str(HERE / 'fake_petad.py'))} pass "$1.real" "\\$@"
WRAPPER
chmod +x "$1"
""")
    run("wrapper_control", [], good_code, builder_path=wrapper_builder)

    for f in pending:
        f.result()
    pool.shutdown()
    inputs_after = {p.name: (p.stat().st_size, p.stat().st_mtime_ns) for p in (work / "backup").iterdir()}
    untouched = inputs_before == inputs_after
    print(f"{'PASS' if untouched else 'FAIL'}  input snapshots were not modified and nothing was added to the backup folder")
    failed = [r for r in results if not r[1]] + ([] if untouched else [("inputs", False, [])])
    print(f"\n{len(results) - len([r for r in results if not r[1]])}/{len(results)} scenarios behaved as expected" + ("（git が dirty なので、正しい候補は『認定しない（3）』が期待値）" if dirty else ""))
    if failed:
        print(f"作業フォルダを残した: {work}")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
