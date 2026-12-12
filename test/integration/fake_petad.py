"""検証スクリプト（scripts/validate_on_shogi.py）の試験用。本物の petad を包み、応答や出力を1か所だけ変える。
検証スクリプトが「偽の合格」を出さないことを確かめるために使う（本番では使わない）。

  fake_petad.py MODE REAL_EXE [petad の引数...]

MODE:
  pass              何も変えない
  not_identical     solve の応答の fast_check.identical を false にする
  drop_fast_check   solve の応答から fast_check を消す
  drop_identical    fast_check から identical だけ消す
  fewer_compared    fast_check.compared_positions を1減らす
  ledger_failed     fast_check.ledger.ok を false にする
  no_output         最初の write が成功したあと、出力ファイルを消す
  corrupt_output    最初の write が成功したあと、出力ファイルの1バイトを変える
  hang              2回目の solve に答えない
  die               最初の solve で、答えずに終了コード 3 で終わる
  bad_exit          quit のあと終了コード 5 で終わる
  ready_ref         起動時の応答の solver を ref にする
  faults_identical  故障の試験で、異常の判定（crash など）を identical に書き換える
  stale_write       失敗した load / apply の後の write に ok:true と答える
  no_memory_limit   一致した solve の応答で、fast_check.worker.memory_limited を false にする（上限を確かめずに子を動かした、という応答）
  not_contained     一致した solve の応答で、fast_check.worker.contained を false にする
  limit_fail_ran    故障 limit_fail（上限を掛けられない）の応答で、子が動いたことにする
  budget_too_large  config と solve の応答で、solve の時間枠を 5000 秒にする（GUI の待機制限より長い）
  budget_limited    一致した solve の応答で、fast_check.budget_limited を true にする
  no_budget_fields  solve の応答から、時間枠の項目を消す
  budget_overrun    時間枠で打ち切るはずの solve（budget_clip）の応答を 40 秒遅らせ、budget_limited を false にする
  budget_no_skip    時間が残っていない solve（budget_skip）で、検査をしたことにする
"""
import json
import os
import subprocess
import sys
import time


def main():
    mode, real = sys.argv[1], sys.argv[2]
    if len(sys.argv) > 3:  # --version など。そのまま本物へ。
        sys.exit(subprocess.run([real] + sys.argv[3:]).returncode)
    p = subprocess.Popen([real], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    out = sys.stdout

    def emit(r):
        out.write(json.dumps(r) + "\n")
        out.flush()
    ready = json.loads(p.stdout.readline())
    if mode == "ready_ref":
        ready["solver"] = "ref"
    emit(ready)
    solves = writes = 0
    failed_state = False
    for line in sys.stdin:
        command = line.strip()
        word = command.split(" ")[0] if command else ""
        if word == "quit":
            break
        if word == "solve":
            solves += 1
            if mode == "die" and solves == 1:
                p.kill()
                os._exit(3)
            if mode == "hang" and solves == 2:
                time.sleep(3600)
        p.stdin.write(line.encode())
        p.stdin.flush()
        raw = p.stdout.readline()
        if not raw:
            break
        r = json.loads(raw)
        fc = r.get("fast_check") if isinstance(r.get("fast_check"), dict) else None
        if word in ("load", "apply"):
            failed_state = not r.get("ok")
        if word == "solve" and fc is not None:
            if mode == "not_identical":
                fc["identical"] = False
            elif mode == "drop_fast_check":
                del r["fast_check"]
            elif mode == "drop_identical":
                del fc["identical"]
            elif mode == "fewer_compared":
                fc["compared_positions"] -= 1
            elif mode == "ledger_failed":
                fc["ledger"]["ok"] = False
            elif mode == "faults_identical" and fc.get("status") not in ("identical", "mismatch"):
                fc["status"], fc["identical"], fc["verified"] = "identical", True, True
            elif mode == "no_memory_limit" and fc.get("status") == "identical":
                fc["worker"]["memory_limited"] = False
            elif mode == "not_contained" and fc.get("status") == "identical":
                fc["worker"]["contained"] = False
            elif mode == "limit_fail_ran" and fc.get("status") == "setup_failed":
                fc["worker"]["started"] = True
            elif mode == "budget_too_large":
                fc["budget_s"] = 5000
            elif mode == "budget_limited" and fc.get("status") == "identical":
                fc["budget_limited"] = True
            elif mode == "no_budget_fields":
                for k in ("budget_s", "budget_reserve_s", "budget_limited", "elapsed_before_check_s", "timeout_wanted_s", "skip_reason"):
                    fc.pop(k, None)
            elif mode == "budget_overrun" and fc.get("status") == "timeout" and fc.get("budget_limited") is True:
                time.sleep(40)
                fc["budget_limited"] = False
            elif mode == "budget_no_skip" and fc.get("skip_reason") == "time_budget":
                fc["skip_reason"] = None
                fc["status"] = "timeout"
        if word == "config" and mode == "budget_too_large" and r.get("ok"):
            r["solve_budget_s"] = 5000
        if word == "write" and r.get("ok"):
            writes += 1
            path = command.split(" ", 1)[1]
            if writes == 1 and mode == "no_output":
                os.remove(path)
            if writes == 1 and mode == "corrupt_output":
                with open(path, "r+b") as f:
                    f.seek(os.path.getsize(path) // 2)
                    b = f.read(1)
                    f.seek(-1, 1)
                    f.write(bytes([b[0] ^ 1]))
        if word == "write" and not r.get("ok") and failed_state and mode == "stale_write":
            r = {"ok": True, "cmd": "write", "path": command.split(" ", 1)[1], "bytes": 0}
        emit(r)
    p.stdin.close()
    code = p.wait()
    sys.exit(5 if mode == "bad_exit" else code)


if __name__ == "__main__":
    main()
