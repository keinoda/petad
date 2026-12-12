"""本番機で、本番用の候補 exe（起動時 checked の petad）そのものを全量で検証し、合格したときだけ「認定」する。
本番の GUI・常駐 petad・runtime/petad・配備先には触らない。採掘を止めているとき（メモリに余裕があるとき）に使う。

  python scripts\\validate_full.py [--snapshot PATH] [--previous PATH] [--work DIR] [--fast-header HEADER]
  （Windows では scripts\\validate_full.cmd をダブルクリックしてもよい）

場所の既定（引数が優先。無ければ環境変数、それも無ければ右の既定）:
  --work        PETAD_VALIDATE_WORK / <リポジトリ>/build/validate（.gitignore 済み）。その下に <日時>/ を作る。
                snapshot の10倍ほどの空きが要る。足りなければ別のドライブを指定する。
  --bash        MSYS2_BASH / C:\\msys64\\usr\\bin\\bash.exe（MSYS2 の bash。--builder を使うときは不要）
  --backup --oracle --production
                環境変数 YOSC（build_dev.sh と同じ。upstream/YaneuraOu と runtime を持つフォルダー）の下の
                runtime/gui/book/backup（book_miner-<14桁>_<番号>.ybb）・runtime/material128/YO-MATERIAL.exe・
                runtime/petad/petad.exe。この配置でない環境では、引数で個別に指定する
                （--snapshot と --previous を両方指定すれば --backup は見ない）。

考え方:
  - 検証するのは、最初にビルドした候補 exe（petad_checked.exe）1個だけ。すべての実行にその exe を使い、
    最後にもう一度 SHA-256 を取って、検証の間に変わっていないことを確かめる。検証していない exe は作らない。
  - 合格の条件はすべて「必須の検査」として表にする。項目が応答に無い・出力ファイルが無い・命令が失敗した・
    応答が来ない・プロセスが異常終了した、はすべて不合格。
  - 検査を1つでも省略したら（--skip-* や --allow-dirty）、不合格が無くても認定しない。
  - 高速版の子プロセスが、メモリ上限つきの囲い（Windows の Job）に入ってから動いたことを、応答で確かめる。
    上限を掛けられなかったときに子が動かないことも、故障の試験で確かめる。
  - GUI は1命令の応答を 1,800 秒までしか待たない（--gui-command-limit）。候補の各命令がそれより十分早く応答したこと、
    solve の時間枠（ref + 高速版の検査）がその中に収まる設定であること、時間枠を超えそうなときに検査を打ち切ることを確かめる。
  - 本番の petad.exe は、作業フォルダへ写したものを動かす（本番の場所では何も実行しない・書かない）。
  - 記録（petad_checked_log）は作業フォルダの中へ書かせる（本番の記録と混ざらない）。

手順:
 1. 空きメモリ・空きディスク・git の状態を確かめる。
 2. 候補 petad_checked.exe をビルドする。Windows では同じ exe で小規模 E2E を先に実施する。
 3. 直近の完成 snapshot と、その1つ前を作業フォルダへ写す（元は読むだけ）。
 4. oracle（YO-MATERIAL.exe makebook peta_shock）で直近の全量を作る。
 5. 本番の petad.exe（写し）で load→solve→write（今の本番が oracle と一致しているかの確認）。
 6. 候補で load→solve（checked）→write、ref→write、fast（solve-compare）→write。
 7. 候補で、1つ前を load→solve→直近を apply→verify-graph→check-retro→solve（checked）→write（GUI と同じ差分の経路）。
 8. 候補で故障の試験（高速版の子プロセスに食い違い・異常終了・無応答・例外・メモリの使いすぎを起こさせ、
    それでも solve が成功し、書き出しが oracle と一致することを確かめる）。壊れた snapshot の後に書き出せないことも確かめる。
 9. すべての出力の SHA-256 を oracle と比べ、必須の検査の表を作り、report.json / report.md と
    CERTIFIED.json（全部合格・省略なし）または NOT_CERTIFIED.json を書く。
    不合格なら候補 exe の名前を REJECTED_... に変える（誤って配備しないため）。

終了コード: 0 = 認定 / 1 = 不合格あり / 3 = 不合格は無いが検査を省略したので認定しない / 2 = 始められなかった。
配備はしない。認定された exe を本番へ置く手順は docs/checked-solver.md。
"""

import argparse
import datetime
import hashlib
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
WINDOWS = os.name == "nt"
BELOW = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
CANDIDATE_NAME = "petad_checked.exe"

# 故障の試験: (故障, 期待する判定)。alloc はメモリ上限が実際に効くことも見る。
FAULT_CASES = [("mismatch_one", "mismatch"), ("crash", "crash"), ("hang", "timeout"), ("throw", "fast_error"), ("alloc", "out_of_memory"),
               ("limit_fail", "setup_failed")]
# 時間枠の試験: (名前, 期待する判定)。budget_clip は「残り時間で高速版を打ち切る」、budget_skip は「時間が残っていなければ検査しない」。
BUDGET_CASES = [("budget_clip", "timeout"), ("budget_skip", "skipped")]
BUDGET_CLIP_EXTRA_S = 45      # budget_clip で、ref が終わった後に高速版へ残す秒数の目安
GUI_MARGIN_S = 120            # solve の時間枠は、GUI の待機制限よりこの秒数以上短いこと
FAULT_TIMEOUT_S = 20
FAULT_MEMORY_LIMIT_MB = 1024


def free_memory_gb():
    if WINDOWS:
        import ctypes

        class MemoryStatus(ctypes.Structure):
            _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong), ("ullTotalPhys", ctypes.c_ulonglong),
                        ("ullAvailPhys", ctypes.c_ulonglong), ("ullTotalPageFile", ctypes.c_ulonglong),
                        ("ullAvailPageFile", ctypes.c_ulonglong), ("ullTotalVirtual", ctypes.c_ulonglong),
                        ("ullAvailVirtual", ctypes.c_ulonglong), ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
        m = MemoryStatus()
        m.dwLength = ctypes.sizeof(m)
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
        return m.ullAvailPhys / 2**30
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith("MemAvailable:"):
            return int(line.split()[1]) / 2**20
    return 0.0


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 24), b""):
            h.update(block)
    return h.hexdigest()


def log(msg):
    print(f"[{datetime.datetime.now():%H:%M:%S}] {msg}", flush=True)


def stop(msg):
    """検証を始められない。何も認定しない。"""
    print(msg, flush=True)
    sys.exit(2)


def recent_snapshots(backup):
    files = sorted((p for p in backup.glob("book_miner-*.ybb") if re.fullmatch(r"book_miner-\d{14}_\d+\.ybb", p.name)), key=lambda p: p.name)
    if len(files) < 2:
        stop(f"完成 snapshot（book_miner-<14桁>_<番号>.ybb）が2つ以上見つからない: {backup}\n"
             "--backup DIR で場所を指定するか、--snapshot PATH と --previous PATH を両方指定すること。")
    return files[-1], files[-2]


def env_path(name):
    """環境変数のパス。MSYS2 の形（/c/...）で渡されても Windows の python で読めるようにする。無ければ None。"""
    v = os.environ.get(name, "").strip()
    if not v:
        return None
    if WINDOWS and re.match(r"/[A-Za-z](/|$)", v):
        v = v[1].upper() + ":" + (v[2:] or "/")
    return Path(v)


def msys(path):
    p = str(Path(path).resolve()).replace("\\", "/")
    return "/" + p[0].lower() + p[2:] if WINDOWS else p


def copy_stable(src, dst):
    """src を dst へ写す。写している間に src が変わっていたら（大きさ・更新時刻）失敗。src へは書かない。"""
    before = src.stat()
    shutil.copyfile(src, dst)
    shutil.copymode(src, dst)
    after = src.stat()
    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns) or dst.stat().st_size != after.st_size:
        stop(f"写している間に元のファイルが変わった: {src}")


class Petad:
    """petad を1つ動かす。応答が時間内に来なければ強制終了して、その事実を記録する。"""

    def __init__(self, exe, env, cwd):
        self.exe = exe
        full_env = dict(os.environ)
        full_env.update(env)
        self.p = subprocess.Popen([str(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, cwd=str(cwd), env=full_env, creationflags=BELOW)
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self.dead = None  # 異常の説明（応答なし・異常終了）

    def _read(self):
        try:
            for raw in self.p.stdout:
                self.q.put(raw)
        finally:
            self.q.put(None)

    def response(self, command, timeout):
        if self.dead:
            return {"ok": False, "error": self.dead, "_dead": True}
        try:
            raw = self.q.get(timeout=timeout)
        except queue.Empty:
            self.p.kill()
            self.p.wait()
            self.dead = f"no response to {command!r} within {timeout:.0f}s; the process was killed (hang)"
            return {"ok": False, "error": self.dead, "_dead": True}
        if raw is None:
            self.dead = f"the process exited with code {self.p.wait()} instead of answering {command!r}"
            return {"ok": False, "error": self.dead, "_dead": True}
        try:
            r = json.loads(raw.decode("utf-8", errors="replace"))
            if not isinstance(r, dict):
                raise ValueError("not an object")
            return r
        except ValueError as e:
            return {"ok": False, "error": f"response is not JSON ({e}): {raw[:200]!r}"}

    def command(self, command, timeout):
        if self.dead:
            return {"ok": False, "error": self.dead, "_dead": True}
        try:
            self.p.stdin.write((command + "\n").encode("utf-8"))
            self.p.stdin.flush()
        except OSError as e:
            self.dead = f"cannot send {command!r}: {e}"
            return {"ok": False, "error": self.dead, "_dead": True}
        return self.response(command, timeout)

    def quit(self, timeout=300):
        """quit を送って終了コードを返す。終わらなければ強制終了して None。"""
        if self.dead:
            return None
        try:
            self.p.stdin.write(b"quit\n")
            self.p.stdin.close()
        except OSError:
            pass
        try:
            return self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
            self.dead = "the process did not exit after quit; it was killed"
            return None


class Validation:
    def __init__(self, args, work):
        self.args = args
        self.work = work
        self.checks = []    # {"name", "status": PASS|FAIL|SKIPPED, "detail"}
        self.runs = {}      # 実行名 → 応答の並び
        self.sha = {}       # 出力名 → SHA-256
        self.skipped = []   # 省略した検査の説明
        self.worst_case = []  # checked の solve ごとの「最悪の場合の所要時間」の見積もり
        self.slowest = {}     # 実行名 → 最も遅かった命令
        self.env = {"PETAD_LEDGER_DIR": str(work / "petad_checked_log"), "PETAD_LABEL": "validate"}

    def check(self, name, ok, detail=""):
        self.checks.append({"name": name, "status": "PASS" if ok else "FAIL", "detail": "" if ok else str(detail)[:500]})
        if not ok:
            log(f"  不合格: {name} {str(detail)[:300]}")
        return bool(ok)

    def skip(self, name, why):
        self.checks.append({"name": name, "status": "SKIPPED", "detail": why})
        self.skipped.append(f"{name}: {why}")

    def get(self, response, *keys):
        """応答から入れ子の項目を取る。無ければ None（= 検査は不合格になる）。"""
        v = response
        for k in keys:
            if not isinstance(v, dict) or k not in v:
                return None
            v = v[k]
        return v

    def run(self, name, exe, commands, env=None):
        """commands = [(命令, 制限秒)]。命令の中の {out:NAME} は作業フォルダの NAME.ybb に置き換える。
        失敗した命令があっても止めない（後の検査で不合格になる）。ただしプロセスが死んだらそこで終わる。"""
        log(f"実行 {name}（{Path(exe).name}）")
        full_env = dict(self.env)
        full_env.update(env or {})
        try:
            p = Petad(exe, full_env, self.work)
        except OSError as e:
            self.runs[name] = [{"_command": "(startup)", "ok": False, "error": f"cannot start {exe}: {e}"}]
            self.check(f"{name}: プロセスが正常に終了した（終了コード 0・無応答なし）", False, f"cannot start {exe}: {e}")
            return self.runs[name]
        results = [dict(p.response("(startup)", 600), _command="(startup)")]
        for command, timeout in commands:
            m = re.search(r"\{out:([A-Za-z0-9_]+)\}", command)
            if m:
                command = command.replace(m.group(0), str(self.work / (m.group(1) + ".ybb")))
            log(f"  {Path(exe).name}> {command}")
            t = time.monotonic()
            r = p.command(command, timeout)
            r["_command"] = command
            r["_seconds"] = round(time.monotonic() - t, 2)
            if m:
                r["_output"] = m.group(1)
            results.append(r)
            if r.get("_dead"):
                break
        code = p.quit()
        results.append({"_command": "(quit)", "ok": code == 0, "exit_code": code, "error": p.dead or ""})
        self.runs[name] = results
        self.check(f"{name}: プロセスが正常に終了した（終了コード 0・無応答なし）", code == 0 and not p.dead, p.dead or f"exit code {code}")
        return results

    def find(self, results, word, nth=0):
        """命令の先頭の語が word の応答のうち nth 番目。無ければ空（= それを見る検査は不合格になる）。"""
        hits = [r for r in results if r.get("_command", "").split(" ")[0] == word]
        return hits[nth] if len(hits) > nth else {}

    def output_matches(self, name, key, oracle_sha):
        """出力ファイルがあり、SHA-256 が oracle と同じ。"""
        path = self.work / (key + ".ybb")
        if not self.check(f"{name}: 出力ファイル {key}.ybb がある", path.is_file() and path.stat().st_size > 0, f"{path} が無い"):
            return False
        self.sha[key] = sha256(path)
        if oracle_sha is None:
            self.skip(f"{name}: {key}.ybb の SHA-256 が oracle と一致", "oracle を省略した")
            return False
        ok = self.check(f"{name}: {key}.ybb の SHA-256 が oracle と一致", self.sha[key] == oracle_sha, f"{self.sha[key]} != oracle {oracle_sha}")
        if ok and not self.args.keep_outputs:
            path.unlink()  # 一致を確かめた出力は消す（1つが snapshot より大きい）
        return ok

    def checked_solve_ok(self, name, r):
        """checked の solve の応答: 成功していて、高速版との突き合わせが全局面で行われ、差が無い。項目が無ければ不合格。"""
        g = lambda *k: self.get(r, *k)  # noqa: E731
        self.check(f"{name}: solve が成功し、方式が checked", r.get("ok") is True and r.get("solver") == "checked", json.dumps({k: r.get(k) for k in ("ok", "solver", "error")}))
        self.check(f"{name}: fast_check.identical が true", g("fast_check", "identical") is True, f"identical={g('fast_check', 'identical')!r} status={g('fast_check', 'status')!r} diff={g('fast_check', 'diff')!r}")
        self.check(f"{name}: fast_check.status が identical で verified", g("fast_check", "status") == "identical" and g("fast_check", "verified") is True, g("fast_check", "status"))
        positions = r.get("positions")
        self.check(f"{name}: 全局面を突き合わせた（compared_positions == positions）",
                   isinstance(positions, int) and positions > 0 and g("fast_check", "compared_positions") == positions and g("fast_check", "positions") == positions,
                   f"positions={positions!r} compared={g('fast_check', 'compared_positions')!r}")
        self.check(f"{name}: 食い違い 0・配列の大きさも一致",
                   g("fast_check", "mismatched_positions") == 0 and g("fast_check", "size_mismatch") is False
                   and g("fast_check", "mismatch_by_field") == {"selected": 0, "keep_ties": 0, "vd_value": 0, "vd_depth": 0},
                   json.dumps(g("fast_check", "mismatch_by_field")))
        self.check(f"{name}: 記録（ledger）に書けた", g("fast_check", "ledger", "ok") is True, g("fast_check", "ledger"))
        limit = g("fast_check", "memory_limit")
        self.check(f"{name}: 高速版の子は、メモリ上限つきの囲いに入ってから動いた（上限を確かめた上で起動した）",
                   g("fast_check", "worker", "started") is True and g("fast_check", "worker", "contained") is True and g("fast_check", "worker", "memory_limited") is True
                   and isinstance(limit, int) and not isinstance(limit, bool) and limit > 0, json.dumps({"memory_limit": limit, "worker": g("fast_check", "worker")}))
        self.time_budget_ok(name, r)

    def time_budget_ok(self, name, r):
        """solve が GUI の待機制限に収まる設定で動いたこと。項目が無ければ不合格。"""
        g = lambda *k: self.get(r, *k)  # noqa: E731
        num = lambda x: isinstance(x, (int, float)) and not isinstance(x, bool)  # noqa: E731
        gui = self.args.gui_command_limit
        budget, reserve, elapsed = g("fast_check", "budget_s"), g("fast_check", "budget_reserve_s"), g("fast_check", "elapsed_before_check_s")
        timeout, wanted = g("fast_check", "timeout_s"), g("fast_check", "timeout_wanted_s")
        self.check(f"{name}: solve の時間枠が GUI の待機制限（{gui:g} 秒）より {GUI_MARGIN_S} 秒以上短い",
                   num(budget) and 0 < budget <= gui - GUI_MARGIN_S and num(reserve) and reserve >= 30, f"budget_s={budget!r} reserve={reserve!r}")
        self.check(f"{name}: 高速版に与えた時間は、時間枠のために削られていない（検査も省かれていない）",
                   g("fast_check", "budget_limited") is False and g("fast_check", "skip_reason") is None and num(timeout) and num(wanted) and timeout == wanted and timeout > 0,
                   json.dumps({k: g("fast_check", k) for k in ("budget_limited", "skip_reason", "timeout_s", "timeout_wanted_s")}))
        worst = elapsed + timeout + reserve if num(elapsed) and num(timeout) and num(reserve) else None
        self.check(f"{name}: 高速版が制限時間いっぱいまで応答しなくても、solve は GUI の待機制限に収まる（ref まで + 制限時間 + 後始末）",
                   worst is not None and worst <= gui - GUI_MARGIN_S / 2, f"elapsed_before_check_s={elapsed!r} timeout_s={timeout!r} reserve={reserve!r} worst={worst!r} limit={gui:g}")
        self.worst_case.append({"run": name, "elapsed_before_check_s": elapsed, "timeout_s": timeout, "reserve_s": reserve, "worst_case_s": worst, "measured_s": r.get("_seconds")})

    def commands_within_limit(self, name, results):
        """候補が、どの命令にも GUI の待機制限より十分早く答えたこと（実測）。"""
        gui = self.args.gui_command_limit
        timed = [(r.get("_seconds"), r.get("_command", "")) for r in results if isinstance(r.get("_seconds"), (int, float))]
        slowest = max(timed, default=(None, ""))
        self.check(f"{name}: どの命令も GUI の待機制限（{gui:g} 秒）の {GUI_MARGIN_S} 秒以上手前で応答した",
                   bool(timed) and slowest[0] <= gui - GUI_MARGIN_S, f"最も遅い命令: {slowest[1][:60]} {slowest[0]} 秒")
        self.slowest[name] = {"seconds": slowest[0], "command": slowest[1][:80]}

    def write_ok(self, name, r, solve):
        self.check(f"{name}: write が成功し、ref の結果・同じ世代を書いた",
                   r.get("ok") is True and r.get("solver") == "ref" and r.get("generation") is not None and r.get("generation") == solve.get("generation")
                   and r.get("output_fingerprint") == solve.get("output_fingerprint"),
                   json.dumps({k: r.get(k) for k in ("ok", "solver", "generation", "output_fingerprint", "error")}))


def build_candidate(args, out, head, state):
    env = dict(os.environ)
    env["DEFAULT_SOLVER"] = "Checked"
    env.update(PETAD_GIT_COMMIT=head, PETAD_GIT_DIRTY=state)
    if args.builder:
        cmd = [str(args.builder), str(out)] + ([str(args.fast_header)] if args.fast_header else [])
    else:
        cmd = [str(args.bash), "-l", msys(REPO / "build_dev.sh"), msys(out)]
        if args.fast_header:
            cmd.append(msys(args.fast_header))
    log(f"候補をビルド: {out.name}（起動時の方式 checked）")
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=args.build_timeout, errors="replace")
    except (OSError, subprocess.TimeoutExpired) as e:
        stop(f"ビルドを実行できなかった: {e}")
    if r.returncode or not out.is_file():
        stop(f"ビルド失敗 {out.name}:\n{r.stdout[-3000:]}\n{r.stderr[-3000:]}")


def run_e2e(candidate, work):
    log("小規模 E2E（expected.json と照合）")
    with open(work / "e2e.log", "wb") as output:
        subprocess.run([sys.executable, "-X", "utf8", str(REPO / "test/e2e/run.py"),
                        "--petad", str(candidate.resolve()), "--work", str(work / "e2e")],
                       stdout=output, stderr=subprocess.STDOUT, check=True)


def run_oracle(args, work, name_in, name_out):
    commands = (f"usi\nsetoption name BookDir value {work.as_posix()}\n"
                "setoption name BookFile value no_book\nsetoption name FlippedBook value true\n"
                "setoption name USI_Hash value 1\nsetoption name Threads value 1\n"
                f"makebook peta_shock {name_in} {name_out} threads {args.oracle_threads}\nquit\n")
    log("oracle makebook peta_shock（本番の規模で10分ほど）")
    t = time.monotonic()
    with open(work / "oracle.log", "wb") as f:
        try:
            r = subprocess.run([str(args.oracle)], cwd=work, input=commands.encode(), stdout=f, stderr=subprocess.STDOUT, creationflags=BELOW, timeout=args.oracle_timeout)
        except subprocess.TimeoutExpired:
            return None, f"oracle が {args.oracle_timeout} 秒で終わらなかった"
        except OSError as e:
            return None, f"oracle を起動できない: {e}"
    if r.returncode or not (work / name_out).is_file():
        return None, f"oracle が失敗した（終了コード {r.returncode}）。{work / 'oracle.log'} を見ること。"
    return time.monotonic() - t, ""


def git_state():
    def git(*a):
        try:
            return subprocess.run(["git", "-C", str(REPO)] + list(a), capture_output=True, text=True, timeout=120, check=True).stdout.strip()
        except (OSError, subprocess.SubprocessError):
            return None
    head = git("rev-parse", "HEAD")
    dirty = git("status", "--porcelain", "--untracked-files=no")
    return head or "", ("unknown" if not head or dirty is None else "dirty" if dirty else "clean")


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")  # cp932 の画面で表せない字で落ちないように
    # 本番機の作業フォルダー（upstream/YaneuraOu と runtime を持つ）。場所の既定はここから決める。
    yosc_env = env_path("YOSC")
    yosc = yosc_env or Path("YOSC-is-not-set")
    ap = argparse.ArgumentParser(description="本番用の候補 exe（起動時 checked の petad）を全量で検証する。配備はしない。")
    ap.add_argument("--snapshot", type=Path, help="検証する snapshot（既定は backup の直近）")
    ap.add_argument("--previous", type=Path, help="apply の経路で先に load する snapshot（既定は backup の1つ前）")
    ap.add_argument("--fast-header", type=Path, help="高速版 solver のヘッダー（既定は src/petad_fast_solver.h）")
    ap.add_argument("--work", type=Path, default=env_path("PETAD_VALIDATE_WORK") or REPO / "build" / "validate",
                    help="作業フォルダ（この下に <日時>/ を作る）。既定は環境変数 PETAD_VALIDATE_WORK、無ければ <リポジトリ>/build/validate")
    ap.add_argument("--threads", type=int, default=3)
    ap.add_argument("--oracle-threads", type=int, default=2)
    ap.add_argument("--min-free-gb", type=float, default=12.0)
    ap.add_argument("--command-timeout", type=float, default=7200, help="petad の1命令の制限秒（超えたら無応答として強制終了し、不合格）")
    ap.add_argument("--gui-command-limit", type=float, default=1800, help="本番の GUI が petad の1命令の応答を待つ秒数（既定 1800）。候補がこれに収まることを確かめる")
    ap.add_argument("--oracle-timeout", type=float, default=6 * 3600)
    ap.add_argument("--build-timeout", type=float, default=3600)
    ap.add_argument("--keep-outputs", action="store_true", help="oracle と一致した出力も消さずに残す")
    ap.add_argument("--skip-oracle", action="store_true", help="oracle を省略する（認定しない）")
    ap.add_argument("--skip-production", action="store_true", help="本番 petad の確認を省略する（認定しない）")
    ap.add_argument("--skip-faults", action="store_true", help="故障の試験を省略する（認定しない）")
    ap.add_argument("--allow-dirty", action="store_true", help="git に未コミットの変更があっても実行する（認定しない）")
    # 以下は場所の指定（既定は環境変数 YOSC の下の本番の配置。別の配置の環境では引数で指定する）。
    ap.add_argument("--backup", type=Path, default=yosc / "runtime" / "gui" / "book" / "backup", help="完成 snapshot（book_miner-*.ybb）のフォルダ")
    ap.add_argument("--oracle", type=Path, default=yosc / "runtime" / "material128" / "YO-MATERIAL.exe", help="基準エンジン（やねうら王 MATERIAL 版。makebook peta_shock を使う）")
    ap.add_argument("--production", type=Path, default=yosc / "runtime" / "petad" / "petad.exe", help="いま本番で動いている petad（写しを動かして oracle と比べる）")
    ap.add_argument("--bash", type=Path, default=env_path("MSYS2_BASH") or Path(r"C:\msys64\usr\bin\bash.exe"),
                    help="build_dev.sh を動かす MSYS2 の bash（既定は環境変数 MSYS2_BASH、無ければ C:\\msys64\\usr\\bin\\bash.exe）")
    ap.add_argument("--builder", type=Path, help="build_dev.sh の代わりに使うビルド手順（BUILDER OUT [FAST_HEADER]。環境変数 DEFAULT_SOLVER=Checked）")
    args = ap.parse_args()

    if not yosc_env:
        needed = [("--backup", not (args.snapshot and args.previous)), ("--oracle", not args.skip_oracle), ("--production", not args.skip_production)]
        missing = [name for name, used in needed if used and getattr(args, name[2:]) == ap.get_default(name[2:])]
        if missing:
            stop("環境変数 YOSC が設定されていない。YOSC を設定するか、" + "・".join(missing) + " を指定すること。")
    free = free_memory_gb()
    if free < args.min_free_gb:
        stop(f"空きメモリ {free:.1f}GB < {args.min_free_gb}GB。採掘を止めてから実行すること（本番に影響させないため）。")
    if args.snapshot and args.previous:
        snapshot, previous = args.snapshot, args.previous
    else:
        latest, prev = recent_snapshots(args.backup)
        snapshot = args.snapshot or latest
        previous = args.previous or prev
    for p, option in ((snapshot, "--snapshot"), (previous, "--previous")):
        if not p.is_file():
            stop(f"snapshot が無い: {p}（{option} PATH で指定する）")
    # 場所の既定が合わない環境で、長い検証の途中まで進んでから失敗しないように、先に確かめる。
    if not args.skip_oracle and not args.oracle.is_file():
        stop(f"oracle（基準エンジン）が無い: {args.oracle}\n--oracle PATH で指定すること。試すだけなら --skip-oracle（認定はしない）。")
    if not args.skip_production and not args.production.is_file():
        stop(f"本番の petad が無い: {args.production}\n--production PATH で指定すること。比べる本番が無い環境では --skip-production（認定はしない）。")
    if args.builder:
        if not args.builder.is_file():
            stop(f"--builder が無い: {args.builder}")
    elif not yosc_env:
        stop("環境変数 YOSC が設定されていない（build_dev.sh が使う）。YOSC を設定するか、--builder で別のビルド手順を指定すること。")
    elif not args.bash.is_file():
        # PATH の bash は探さない（Windows では WSL の bash を拾うことがある）。
        stop(f"MSYS2 の bash が無い: {args.bash}\n--bash PATH か環境変数 MSYS2_BASH で MSYS2 の usr\\bin\\bash.exe を指定すること"
             "（build_dev.sh を使わないなら --builder）。")
    head, state = git_state()
    if state != "clean" and not args.allow_dirty:
        stop(f"git の状態が {state}（dirty = 未コミットの変更がある / unknown = git で確かめられない: git clone した作業コピーでない、git が PATH に無い）。\n"
             "コミット済みの git の作業コピーで実行すること。試すだけなら --allow-dirty（認定はしない）。")
    work = args.work / datetime.datetime.now().strftime("%Y%m%dT%H%M%S")
    work.mkdir(parents=True)
    if shutil.disk_usage(work).free < snapshot.stat().st_size * 10:
        stop(f"空きディスクが足りない（snapshot の10倍を目安）: {work}\n--work DIR か環境変数 PETAD_VALIDATE_WORK で、空きのある場所を指定すること。")
    log(f"空きメモリ {free:.1f}GB / snapshot {snapshot.name} / 1つ前 {previous.name} / 作業 {work}")

    try:
        validate(args, work, snapshot, previous, head, state, free)
    except SystemExit:
        raise
    except BaseException as e:  # 途中で検証スクリプト自身が失敗した。候補を認定せず、誤って使われないように名前を変える。
        candidate = work / CANDIDATE_NAME
        if candidate.exists():
            try:
                candidate.rename(work / ("REJECTED_" + CANDIDATE_NAME + ".bin"))
            except OSError:
                pass
        (work / "NOT_CERTIFIED.json").write_text(json.dumps({"verdict": "NOT_CERTIFIED", "error": f"validation script failed: {type(e).__name__}: {e}"}, ensure_ascii=False, indent=2), encoding="utf-8")
        log(f"検証スクリプトが途中で失敗した。認定しない: {type(e).__name__}: {e}")
        raise


def validate(args, work, snapshot, previous, head, state, free):
    v = Validation(args, work)
    T = args.command_timeout
    if state != "clean":
        v.skip("git に未コミットの変更が無い", f"--allow-dirty（状態 {state}）")
    if args.fast_header:
        log(f"高速版 solver のヘッダー: {args.fast_header}")

    # 2. 候補のビルド。以後、この1個だけを検証する。
    candidate = work / CANDIDATE_NAME
    build_candidate(args, candidate, head, state)
    candidate_sha = sha256(candidate)
    log(f"候補 {candidate.name} SHA-256 {candidate_sha}")
    if WINDOWS:
        run_e2e(candidate, work)
        v.check("候補: Windows 小規模 E2E 完了", True)

    # 3. 入力を写す。
    inp, before = work / "input.ybb", work / "previous.ybb"
    copy_stable(snapshot, inp)
    copy_stable(previous, before)
    report = {"schema": 2, "started": datetime.datetime.now().isoformat(timespec="seconds"), "work": str(work),
              "snapshot": str(snapshot), "snapshot_sha256": sha256(inp), "snapshot_bytes": inp.stat().st_size,
              "previous": str(previous), "previous_sha256": sha256(before),
              "git": head, "git_state": state, "free_memory_gb_at_start": round(free, 1),
              "candidate": {"name": candidate.name, "sha256": candidate_sha, "bytes": candidate.stat().st_size,
                            "fast_header": str(args.fast_header or REPO / "src" / "petad_fast_solver.h")}}

    # 候補の版（常駐させずに取る）。
    build = {}
    try:
        r = subprocess.run([str(candidate), "--version"], capture_output=True, timeout=120, cwd=work)
        build = (json.loads(r.stdout.decode("utf-8", errors="replace")) or {}).get("build") or {}
    except (OSError, ValueError, subprocess.TimeoutExpired) as e:
        build = {"error": str(e)}
    report["candidate"]["build"] = build
    v.check("候補: --version が版の情報を返す", all(build.get(k) for k in ("version", "git", "git_state", "source_sha256", "fast_solver", "fast_solver_sha256", "upstream", "compiler", "default_solver")), build)
    v.check("候補: 起動時の方式が checked", build.get("default_solver") == "checked", build.get("default_solver"))
    v.check("候補: 埋め込まれた commit が、いまの作業コピーの HEAD と同じ", bool(head) and build.get("git") == head, f"exe {build.get('git')} / HEAD {head}")
    if state == "clean":
        v.check("候補: 未コミットの変更なしでビルドされた", build.get("git_state") == "clean", build.get("git_state"))
    lock = re.search(r'"commit":\s*"([0-9a-f]{40})"', (REPO / "upstream.lock").read_text(encoding="utf-8"))
    v.check("候補: upstream の commit が upstream.lock と同じ", bool(lock) and build.get("upstream") == lock.group(1), build.get("upstream"))
    fast_file = args.fast_header or REPO / "src" / "petad_fast_solver.h"
    v.check("候補: 組み込まれた高速版ヘッダーの SHA-256 が、指定したファイルと同じ", build.get("fast_solver_sha256") == sha256(fast_file), build.get("fast_solver_sha256"))

    # 4. oracle。
    oracle_sha = None
    if args.skip_oracle:
        v.skip("oracle の出力を作った", "--skip-oracle")
    else:
        seconds, error = run_oracle(args, work, "input.ybb", "oracle.ybb")
        if v.check("oracle の出力を作った", seconds is not None, error):
            report["oracle_s"] = round(seconds, 1)
            oracle_sha = sha256(work / "oracle.ybb")
            v.sha["oracle"] = oracle_sha

    # 5. 本番の petad（写しを動かす）。
    if args.skip_production:
        v.skip("本番 petad の出力が oracle と一致", "--skip-production")
    elif not args.production.is_file():
        v.check("本番 petad の exe がある", False, f"{args.production} が無い")
    else:
        production = work / "production_copy.exe"
        copy_stable(args.production, production)
        report["production_sha256"] = sha256(production)
        res = v.run("production", production, [(f"threads {args.threads}", 60), (f"load {inp}", T), ("solve", T), ("write {out:production}", T)])
        v.check("production: load・solve・write が成功", all(v.find(res, c).get("ok") is True for c in ("load", "solve", "write")), [r.get("error") for r in res if not r.get("ok", True)])
        v.output_matches("production", "production", oracle_sha)

    # 6. 候補: 全量。
    res = v.run("candidate_full", candidate, [(f"threads {args.threads}", 60), ("config", 60), (f"load {inp}", T), ("solve", T), ("write {out:candidate_checked}", T),
                                              ("solver ref", 60), ("solve", T), ("write {out:candidate_ref}", T),
                                              ("solver fast", 60), ("solve-compare", T), ("write {out:candidate_fast}", T), ("stats", T)])
    ready = res[0]
    v.check("candidate_full: 起動時の応答が ok・方式 checked", ready.get("ok") is True and ready.get("cmd") == "ready" and ready.get("solver") == "checked", ready)
    v.check("candidate_full: 起動時の応答の版が --version と同じ", ready.get("version") == build.get("version") and ready.get("git") == build.get("git"), ready)
    cfg = v.find(res, "config")
    v.check("candidate_full: 既定の設定（メモリ上限 自動・制限時間 自動・試験用の命令 無効）で動いている",
            cfg.get("ok") is True and cfg.get("fast_memory_limit") == "auto" and cfg.get("fast_timeout_s") == 0 and cfg.get("test_hooks") is False and cfg.get("test_trust_job") is False,
            json.dumps({k: cfg.get(k) for k in ("ok", "fast_memory_limit", "fast_timeout_s", "test_hooks", "test_trust_job")}))
    v.check(f"candidate_full: 既定の solve の時間枠が GUI の待機制限（{args.gui_command_limit:g} 秒）より {GUI_MARGIN_S} 秒以上短い",
            isinstance(cfg.get("solve_budget_s"), (int, float)) and not isinstance(cfg.get("solve_budget_s"), bool) and 0 < cfg.get("solve_budget_s") <= args.gui_command_limit - GUI_MARGIN_S,
            f"solve_budget_s={cfg.get('solve_budget_s')!r}")
    v.commands_within_limit("candidate_full", res)
    load = v.find(res, "load")
    v.check("candidate_full: load が成功", load.get("ok") is True and isinstance(load.get("positions"), int) and load.get("positions") > 0, load.get("error"))
    solve = v.find(res, "solve", 0)
    v.checked_solve_ok("candidate_full", solve)
    v.check("candidate_full: solve の局面数が load と同じ", solve.get("positions") is not None and solve.get("positions") == load.get("positions"), (solve.get("positions"), load.get("positions")))
    v.write_ok("candidate_full", v.find(res, "write", 0), solve)
    v.output_matches("candidate_full", "candidate_checked", oracle_sha)
    v.check("candidate_full: ref の solve・write が成功", v.find(res, "solve", 1).get("ok") is True and v.find(res, "write", 1).get("ok") is True, v.find(res, "solve", 1).get("error"))
    v.output_matches("candidate_full", "candidate_ref", oracle_sha)
    sc = v.find(res, "solve-compare")
    v.check("candidate_full: fast の solve-compare が成功し、ref と照合した", sc.get("ok") is True and sc.get("compared_with_ref") is True, sc.get("error"))
    v.check("candidate_full: fast の write が成功", v.find(res, "write", 2).get("ok") is True, v.find(res, "write", 2).get("error"))
    v.output_matches("candidate_full", "candidate_fast", oracle_sha)

    # 7. 候補: apply の経路（GUI と同じ）。
    res = v.run("candidate_apply", candidate, [(f"threads {args.threads}", 60), (f"load {before}", T), ("solve", T), (f"apply {inp}", T),
                                               ("verify-graph", T), ("check-retro", T), ("solve", T), ("write {out:candidate_apply}", T)])
    v.commands_within_limit("candidate_apply", res)
    v.checked_solve_ok("candidate_apply（1つ前）", v.find(res, "solve", 0))
    ap_r = v.find(res, "apply")
    v.check("candidate_apply: apply が成功（差分更新 1回）", ap_r.get("ok") is True and ap_r.get("applies_since_load") == 1 and ap_r.get("positions") == load.get("positions"),
            json.dumps({k: ap_r.get(k) for k in ("ok", "applies_since_load", "positions", "error")}))
    v.check("candidate_apply: apply した snapshot が input と同じ（指紋）", ap_r.get("file_fingerprint") is not None and ap_r.get("file_fingerprint") == load.get("file_fingerprint"),
            (ap_r.get("file_fingerprint"), load.get("file_fingerprint")))
    vg = v.find(res, "verify-graph")
    v.check("candidate_apply: verify-graph で差分更新と全量構築が一致", vg.get("ok") is True and vg.get("mismatched_positions") == 0, vg)
    cr = v.find(res, "check-retro")
    v.check("candidate_apply: check-retro で親の見落としなし", cr.get("ok") is True, cr.get("error") or cr)
    solve2 = v.find(res, "solve", 1)
    v.checked_solve_ok("candidate_apply", solve2)
    v.check("candidate_apply: グラフと結果の指紋が、全量 load のときと同じ",
            solve2.get("graph_fingerprint") is not None and solve2.get("graph_fingerprint") == solve.get("graph_fingerprint")
            and solve2.get("output_fingerprint") == solve.get("output_fingerprint"), (solve2.get("graph_fingerprint"), solve.get("graph_fingerprint")))
    v.write_ok("candidate_apply", v.find(res, "write"), solve2)
    v.output_matches("candidate_apply", "candidate_apply", oracle_sha)

    # 8. 候補: 故障の試験（試験用の命令は、この実行のときだけ環境変数で有効にする）。
    if args.skip_faults:
        v.skip("故障の試験", "--skip-faults")
    else:
        commands = [(f"threads {args.threads}", 60), ("config", 60), (f"load {inp}", T)]
        for fault, _ in FAULT_CASES:
            commands += [(f"test-fast-fault {fault}", 60),
                         (f"fast-timeout {FAULT_TIMEOUT_S if fault == 'hang' else 0}", 60),
                         (f"fast-memory-limit {FAULT_MEMORY_LIMIT_MB if fault == 'alloc' else 'auto'}", 60),
                         ("solve", T), ("write {out:fault_" + fault + "}", T)]
        # 時間枠の試験。ref が終わった時点の残り時間が BUDGET_CLIP_EXTRA_S 秒前後になるように、全量 solve の実測から時間枠を決める。
        measured = [x for x in (v.get(s, "fast_check", "elapsed_before_check_s") for s in (solve, solve2)) if isinstance(x, (int, float)) and not isinstance(x, bool)]
        reserve = v.get(solve, "fast_check", "budget_reserve_s")
        reserve = reserve if isinstance(reserve, (int, float)) and not isinstance(reserve, bool) else 60
        clip_budget = int(max(measured, default=0) * 1.25 + reserve + BUDGET_CLIP_EXTRA_S + 5)
        commands += [("test-fast-fault hang", 60), ("fast-timeout 100000", 60), ("fast-memory-limit auto", 60), (f"solve-budget {clip_budget}", 60),
                     ("solve", T), ("write {out:fault_budget_clip}", T),
                     ("test-fast-fault none", 60), ("fast-timeout 0", 60), ("solve-budget 1", 60), ("solve", T), ("write {out:fault_budget_skip}", T),
                     ("solve-budget default", 60)]
        bad_snapshot = work / "truncated.ybb"
        with open(inp, "rb") as f:
            bad_snapshot.write_bytes(f.read(min(1 << 20, max(64, inp.stat().st_size // 2))))
        commands += [("test-fast-fault none", 60), ("fast-timeout 0", 60), ("fast-memory-limit auto", 60), ("solve", T),
                     (f"apply {bad_snapshot}", T), ("write {out:after_failed_apply}", T), ("solve", T),
                     (f"load {bad_snapshot}", T), ("write {out:after_failed_load}", T)]
        res = v.run("candidate_faults", candidate, commands, env={"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_FAST_BREAKER": "0", "PETAD_MAX_GRAPH_DUMPS": "0"})
        v.check("candidate_faults: 試験用の命令が有効になった（Job の確認を省く設定は無効のまま）",
                v.find(res, "config").get("test_hooks") is True and v.find(res, "config").get("test_trust_job") is False, v.find(res, "config"))
        for i, (fault, expected) in enumerate(FAULT_CASES):
            s, w = v.find(res, "solve", i), v.find(res, "write", i)
            fc = s.get("fast_check") if isinstance(s.get("fast_check"), dict) else {}
            name = f"故障 {fault}"
            v.check(f"{name}: solve は成功する（ref の結果を採用）", s.get("ok") is True, s.get("error"))
            v.check(f"{name}: 判定が {expected}・identical は false", fc.get("status") == expected and fc.get("identical") is False, json.dumps({k: fc.get(k) for k in ("status", "identical", "diff")}))
            v.check(f"{name}: verified が {'true' if expected == 'mismatch' else 'false'}", fc.get("verified") is (expected == "mismatch"), fc.get("verified"))
            if fault == "mismatch_one":
                v.check(f"{name}: 食い違い 1局面（selected）と数えた", fc.get("mismatched_positions") == 1 and v.get(fc, "mismatch_by_field", "selected") == 1 and fc.get("first_mismatch") == 0, json.dumps(fc)[:300])
                v.check(f"{name}: 詳細の記録ファイルを書いた", bool(fc.get("report")) and (work / "petad_checked_log" / str(fc.get("report"))).is_file(), fc.get("report"))
            if fault == "hang":
                v.check(f"{name}: 制限時間で打ち切った", isinstance(s.get("_seconds"), float) and fc.get("timeout_s") == FAULT_TIMEOUT_S and v.get(fc, "worker", "wall_s") is not None
                        and v.get(fc, "worker", "wall_s") < FAULT_TIMEOUT_S + 60, json.dumps(fc.get("worker")))
            if fault == "alloc":
                limit = FAULT_MEMORY_LIMIT_MB << 20
                peak = v.get(fc, "worker", "peak_memory")
                v.check(f"{name}: メモリ上限が実際に効いた（子の最大使用量が上限付近で止まった）",
                        v.get(fc, "worker", "memory_limited") is True and isinstance(peak, int) and 0 < peak <= limit + (768 << 20), json.dumps(fc.get("worker")))
            if fault == "limit_fail":
                v.check(f"{name}: メモリ上限を掛けられないときは、子を動かさない", v.get(fc, "worker", "started") is False and v.get(fc, "worker", "contained") is False
                        and v.get(fc, "worker", "memory_limited") is False, json.dumps(fc.get("worker")))
            else:
                v.check(f"{name}: 子は囲いに入ってから動いた", v.get(fc, "worker", "started") is True and v.get(fc, "worker", "contained") is True
                        and (v.get(fc, "worker", "memory_limited") is True), json.dumps(fc.get("worker")))
            v.write_ok(name, w, s)
            v.output_matches(name, "fault_" + fault, oracle_sha)
        for j, (case, expected) in enumerate(BUDGET_CASES):
            s, w = v.find(res, "solve", len(FAULT_CASES) + j), v.find(res, "write", len(FAULT_CASES) + j)
            fc = s.get("fast_check") if isinstance(s.get("fast_check"), dict) else {}
            name = f"時間枠 {case}"
            num = lambda x: isinstance(x, (int, float)) and not isinstance(x, bool)  # noqa: E731
            v.check(f"{name}: solve は成功する（ref の結果を採用）", s.get("ok") is True, s.get("error"))
            v.check(f"{name}: 判定が {expected}・identical と verified は false", fc.get("status") == expected and fc.get("identical") is False and fc.get("verified") is False,
                    json.dumps({k: fc.get(k) for k in ("status", "identical", "verified", "diff")}))
            if case == "budget_clip":
                v.check(f"{name}: 高速版の制限時間を、時間枠の残りに合わせて短くした",
                        fc.get("budget_limited") is True and fc.get("budget_s") == clip_budget and num(fc.get("timeout_s")) and num(fc.get("timeout_wanted_s"))
                        and 0 < fc.get("timeout_s") < fc.get("timeout_wanted_s"), json.dumps({k: fc.get(k) for k in ("budget_limited", "budget_s", "timeout_s", "timeout_wanted_s")}))
                v.check(f"{name}: solve の応答が時間枠（{clip_budget} 秒）のうちに返った（実測）", num(s.get("_seconds")) and s.get("_seconds") <= clip_budget + 15, s.get("_seconds"))
            else:
                v.check(f"{name}: 時間が残っていないので検査をしなかった（子を起動していない）",
                        fc.get("skip_reason") == "time_budget" and v.get(fc, "worker", "started") is False and fc.get("breaker_open") is False, json.dumps(fc)[:300])
            v.write_ok(name, w, s)
            v.output_matches(name, "fault_" + case, oracle_sha)
        n = len(FAULT_CASES) + len(BUDGET_CASES)
        v.checked_solve_ok("故障の後の通常の solve", v.find(res, "solve", n))
        fa = v.find(res, "apply")
        v.check("壊れた snapshot の apply は失敗する", fa.get("ok") is False and bool(fa.get("error")), fa)
        w1 = v.find(res, "write", n)
        v.check("失敗した apply の後は書き出せない", w1.get("ok") is False and not (work / "after_failed_apply.ybb").exists(), w1)
        v.check("失敗した apply の後は solve も拒否する", v.find(res, "solve", n + 1).get("ok") is False, v.find(res, "solve", n + 1))
        fl = v.find(res, "load", 1)
        v.check("壊れた snapshot の load は失敗する", fl.get("ok") is False and bool(fl.get("error")), fl)
        w2 = v.find(res, "write", n + 1)
        v.check("失敗した load の後は書き出せない", w2.get("ok") is False and not (work / "after_failed_load.ybb").exists(), w2)
        leftovers = [p.name for p in work.glob("*.tmp")]
        v.check("作りかけの .tmp が残っていない", not leftovers, leftovers)

    # 9. 候補が検証の間に変わっていないこと。
    final_sha = sha256(candidate) if candidate.is_file() else None
    v.check("候補の exe が検証の間に変わっていない（SHA-256）", final_sha == candidate_sha, f"{final_sha} != {candidate_sha}")

    failed = [c for c in v.checks if c["status"] == "FAIL"]
    certified = not failed and not v.skipped
    verdict = "CERTIFIED" if certified else "NOT_CERTIFIED"
    report.update({"finished": datetime.datetime.now().isoformat(timespec="seconds"), "verdict": verdict, "sha256": v.sha,
                   "checks": v.checks, "failed": len(failed), "skipped": v.skipped, "gui_command_limit_s": args.gui_command_limit,
                   "worst_case_solve": v.worst_case, "slowest_command": v.slowest, "runs": v.runs})
    if failed:
        rejected = work / ("REJECTED_" + CANDIDATE_NAME + ".bin")
        try:
            candidate.rename(rejected)
            report["candidate"]["renamed_to"] = rejected.name
        except OSError as e:
            report["candidate"]["rename_error"] = str(e)
    (work / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    manifest = {"verdict": verdict, "candidate": report["candidate"], "snapshot": report["snapshot"], "snapshot_sha256": report["snapshot_sha256"],
                "previous_sha256": report["previous_sha256"], "oracle_sha256": oracle_sha, "git": head, "git_state": state,
                "checks_passed": sum(c["status"] == "PASS" for c in v.checks), "checks_failed": [c for c in failed], "skipped": v.skipped,
                "finished": report["finished"], "note": "この認定は、この SHA-256 の exe についてだけ有効。配備はしていない。"}
    (work / (verdict + ".json")).write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")

    lines = [f"# petad 候補の全量検証 {work.name}", "", f"**結果: {'認定（CERTIFIED）' if certified else '認定しない（NOT_CERTIFIED）'}**",
             f"（必須の検査 {len(v.checks)} 件: 合格 {sum(c['status'] == 'PASS' for c in v.checks)} / 不合格 {len(failed)} / 省略 {len(v.skipped)}）", "",
             f"- 候補: `{candidate.name}` SHA-256 `{candidate_sha}`",
             f"- 版: `{build.get('version')}` / commit `{build.get('git')}`（{build.get('git_state')}）/ 高速版 `{build.get('fast_solver')}` / {build.get('compiler')}",
             f"- snapshot: `{snapshot.name}`（SHA-256 `{report['snapshot_sha256']}`）", f"- apply の経路で先に load: `{previous.name}`",
             f"- 開始時の空きメモリ: {report['free_memory_gb_at_start']}GB", ""]
    if failed:
        lines += ["## 不合格の検査", ""] + [f"- {c['name']} — {c['detail']}" for c in failed] + [""]
    if v.skipped:
        lines += ["## 省略した検査（このため認定しない）", ""] + [f"- {s}" for s in v.skipped] + [""]
    lines += ["## 出力の SHA-256", "", "| 出力 | SHA-256 | oracle と一致 |", "|---|---|---|"]
    for k, s in v.sha.items():
        lines.append(f"| {k} | `{s}` | {'—' if k == 'oracle' else '未確認' if not oracle_sha else '○' if s == oracle_sha else '×'} |")
    lines += ["", "## solve の時間とメモリ", "", "| 実行 | 命令 | 方式 | solve 合計 | values | policy | ties | 照合 | 高速版の検査 | peak commit |", "|---|---|---|---|---|---|---|---|---|---|"]
    for name, results in v.runs.items():
        for r in results:
            if r.get("cmd") == "solve" and r.get("ok"):
                fc = r.get("fast_check") if isinstance(r.get("fast_check"), dict) else None
                check = f"ref と一致（{r.get('ref_total_s', 0):.1f}s）" if r.get("compared_with_ref") else (fc.get("status", "?") if fc else "—")
                extra = f"{fc.get('total_s', 0):.1f}s（子 {v.get(fc, 'worker', 'solve_s') or 0:.1f}s・子の最大 {(v.get(fc, 'worker', 'peak_memory') or 0) / 2**30:.2f}GB）" if fc else "—"
                lines.append(f"| {name} | {r.get('_command')} | {r.get('solver', 'ref')} | {r.get('total_s', 0):.1f} | {r.get('values_s', 0):.1f} | "
                             f"{r.get('policy_s', 0):.1f} | {r.get('ties_s', 0):.1f} | {check} | {extra} | {r.get('peak_commit', 0) / 2**30:.2f}GB |")
            elif r.get("ok") is False and r.get("_command") not in ("(quit)",):
                lines.append(f"| {name} | {r.get('_command')} | 失敗 | {str(r.get('error', ''))[:120]} | | | | | | |")
    lines += ["", f"## GUI の待機制限（{args.gui_command_limit:g} 秒）との関係", "",
              "「最悪の場合」は、高速版が制限時間いっぱいまで応答しなかったときの solve の所要時間（ref が終わるまでの実測 + 高速版の制限時間 + 後始末の余裕）。", "",
              "| 実行 | solve の実測 | ref が終わるまで | 高速版の制限時間 | 最悪の場合 |", "|---|---|---|---|---|"]
    for w in v.worst_case:
        f1 = lambda x: "?" if not isinstance(x, (int, float)) else f"{x:.1f}s"  # noqa: E731
        lines.append(f"| {w['run']} | {f1(w['measured_s'])} | {f1(w['elapsed_before_check_s'])} | {f1(w['timeout_s'])} | {f1(w['worst_case_s'])} |")
    lines += [""] + [f"- {name}: 最も遅かった命令は `{s['command']}` の {s['seconds']} 秒" for name, s in v.slowest.items()]
    lines += ["", "## 必須の検査", "", "| 検査 | 結果 |", "|---|---|"] + [f"| {c['name']} | {c['status']} |" for c in v.checks]
    (work / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines[:12 + len(failed) + len(v.skipped)]))
    log(f"終わった: {work / 'report.md'}")
    if certified:
        log(f"認定: {candidate}（SHA-256 {candidate_sha}）。配備はしていない。")
        sys.exit(0)
    log("認定しない。" + (f"不合格 {len(failed)} 件。" if failed else "") + (f"省略 {len(v.skipped)} 件。" if v.skipped else ""))
    sys.exit(1 if failed else 3)


if __name__ == "__main__":
    main()
