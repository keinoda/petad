#!/usr/bin/env python3
"""petad の結合試験（Linux 上。mingw 版は wine 経由）。
注意: 始めるときに、作業フォルダの中の前回の結果（<variant>/）を消す。--work に指定できるのは、新しい場所か、空のフォルダか、
前にこの試験が使ったフォルダ（印の .petad_run_tests がある）だけ。それ以外なら、何も消さずに止まる。

本番のデータ・本番の exe には触れない。入力は test/tools/ybb_gen が作る合成 snapshot、
正解は同じ入力を upstream の makebook peta_shock（oracle）に解かせた出力の SHA-256。

  python3 test/integration/run_tests.py --bin WORK/bin --work WORK/it [--variant release|asan|tsan|mingw]
                                        [--only a,b] [--skip a,b] [--quick] [--list]

  --bin    test/linux/build_linux.sh が作った bin フォルダ
  --work   作業フォルダ（snapshot・oracle の結果は variant をまたいで使い回す）
  --baseline  protocol の試験（改良前の petad と、応答の項目名・型・出力のバイト列を突き合わせる）に使う petad。無ければ SKIPPED。
              使うのは「Fast を別プロセスで検査」を入れる直前のコミットの petad（Ref）。最初のコミットの petad だと、
              失敗した load の後の solve・write を拒否しない（後で直した挙動）ので、その3項目が不合格になる。
              そのコミットの petad.cpp は Windows 専用なので、mingw でビルドして wine で動かす包みを渡す
              （WORK は build_linux.sh WORK release mingw を済ませたもの）:
                OLD=$(git log --format=%H --grep='Fast を別プロセスで検査' | tail -1)~1
                mkdir -p WORK/old && git archive "$OLD" src | tar -x -C WORK/old
                x86_64-w64-mingw32-g++-posix <build_linux.sh の BASE のフラグ> -O2 -DPETAD_DEFAULT_SOLVER=Ref -IWORK/upstream/source \
                    -c WORK/old/src/petad.cpp -o WORK/old/petad.o
                x86_64-w64-mingw32-g++-posix -o WORK/old/petad_old.exe WORK/old/petad.o \
                    $(find WORK/obj-mingw -name '*.o' ! -name main.o) -static -Wl,--stack,25000000 -lpthread -lpsapi
                printf '#!/bin/sh\nexec env -i HOME="$HOME" PATH=/usr/bin:/bin WINEDEBUG=-all WINEPREFIX=%s %s %s "$@"\n' \
                    "$PWD/WORK/it/wineprefix" "$(command -v wine64 || command -v wine)" "$PWD/WORK/old/petad_old.exe" > WORK/old/petad_old && chmod +x WORK/old/petad_old
                → --baseline WORK/old/petad_old （--variant release で使う。最初の起動は wineprefix を作るので遅い）

mingw（wine）: wine は環境変数 WINE、無ければ PATH の wine64・wine、無ければ /usr/lib/wine/wine64 を使う。
disk_full の試験は小さな tmpfs を mount するので root が要る（root でなければ SKIPPED）。

終了コード: 0 = 実行した検査がすべて合格 / 1 = 不合格あり / 2 = 使い方の誤り。
実行しなかった試験は SKIPPED と表示し、合格には数えない。結果は WORK/<variant>/results.json にも書く。
"""
import argparse
import contextlib
import json
import os
import random
import resource
import shutil
import signal
import struct
import subprocess
import sys
import time
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import Daemon, DaemonError, sha256, read_ybb, write_ybb, run_oracle, HEADER, INDEX  # noqa: E402

SANITIZER_MARKS = (b"AddressSanitizer", b"ThreadSanitizer", b"LeakSanitizer", b"runtime error:", b"MemorySanitizer")

# 子プロセス（高速版）に起こさせる故障と、期待する判定。
FAULTS = [
    ("slow", "identical"),
    ("mismatch_one", "mismatch"), ("mismatch_fields", "mismatch"), ("mismatch_many", "mismatch"),
    ("short_output", "mismatch"), ("long_output", "mismatch"), ("huge_sizes", "mismatch"),
    ("throw", "fast_error"), ("throw_unknown", "fast_error"), ("oom", "out_of_memory"),
    ("crash", "crash"), ("abort", "crash"), ("write_input", "crash"), ("exit_early", "crash"),
    ("bad_exit", "crash"), ("garbage_header", "crash"),
    ("hang", "timeout"), ("spin", "timeout"),
    ("alloc", "out_of_memory"),
    ("spawn_fail", "setup_failed"),
    ("limit_fail", "setup_failed"),   # メモリ上限（Job / rlimit）を掛けられない → 子を動かさない
]


class Skip(Exception):
    pass


def claim_work(work):
    """この試験は作業フォルダの中を消すので、自分で作ったフォルダであることを確かめる（印が無く、空でもなければ止まる）。"""
    mark = work / ".petad_run_tests"
    if work.is_dir() and not mark.is_file() and any(work.iterdir()):
        print(f"--work {work} には、この試験が作ったのではないものがある。何も消さずに止める。新しい場所か、空のフォルダを指定すること。")
        raise SystemExit(2)
    work.mkdir(parents=True, exist_ok=True)
    mark.touch()


class Ctx:
    def __init__(self, a):
        self.bin = Path(a.bin).resolve()
        self.work = Path(a.work).resolve()
        self.variant = a.variant
        self.run = self.work / a.variant
        claim_work(self.work)
        shutil.rmtree(self.run, ignore_errors=True)
        (self.run / "out").mkdir(parents=True)
        (self.run / "stderr").mkdir()
        self.oracle = self.bin / "oracle"
        self.ybb_gen = self.bin / "ybb_gen"
        self.graph_replay = self.bin / "graph_replay"
        self.prefix, self.base_env, self.env = None, None, {}
        self.linux_native = True
        self.sanitizer = a.variant in ("asan", "tsan")
        self.memory_limit = True
        if a.variant == "release":
            self.petad = self.bin / "petad_release"
        elif a.variant == "asan":
            self.petad = self.bin / "petad_asan"
            # RLIMIT_AS は sanitizer の影メモリと両立しないので、子のメモリ上限は切る。
            self.env = {"PETAD_FAST_MEM_LIMIT_MB": "0", "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "print_stacktrace=1"}
            self.memory_limit = False
        elif a.variant == "tsan":
            self.petad = self.bin / "petad_tsan"
            self.env = {"PETAD_FAST_MEM_LIMIT_MB": "0", "TSAN_OPTIONS": "halt_on_error=0"}
            self.memory_limit = False
        elif a.variant == "mingw":
            self.petad = self.bin / "petad_mingw.exe"
            self.prefix = [os.environ.get("WINE") or shutil.which("wine64") or shutil.which("wine") or "/usr/lib/wine/wine64"]
            self.base_env = {"HOME": os.environ.get("HOME", "/root"), "PATH": "/usr/bin:/bin", "WINEDEBUG": "-all",
                             "WINEPREFIX": a.wineprefix or str(self.work / "wineprefix")}
            self.linux_native = False
            # wine は Job の設定の読み戻しに 0 を返すので、petad は「上限を確かめられない」として子を動かさない（それが正しい動作で、
            # commands の試験で確かめる）。ほかの試験で Windows 用の経路を通すために、試験用の設定で読み戻しだけを省く。
            self.env = {"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_TEST_TRUST_JOB": "1"}
        else:
            raise SystemExit(2)
        self.quick = a.quick or self.sanitizer or not self.linux_native
        self.positions = 6000 if self.quick else 20000
        self.chain = a.chain if a.chain else (12 if self.quick else 60)
        self.memory_iters = 30 if self.quick else 200
        self.fuzz = 25 if self.quick else 80
        self.threads = 4
        self.results = []
        self.info = {}
        self.test = None
        self.count = 0

    # ---- 記録
    def check(self, ok, what, detail=""):
        self.results.append({"test": self.test, "check": what, "ok": bool(ok), "detail": str(detail)[:600] if not ok else ""})
        if not ok:
            print(f"    FAIL  {what}  {str(detail)[:600]}", flush=True)
        return bool(ok)

    def note(self, key, value):
        self.info.setdefault(self.test, {})[key] = value

    # ---- 入力と正解
    def gen(self, name, **kw):
        d = self.work / "data" / name
        if not (d / "done").exists():
            shutil.rmtree(d, ignore_errors=True)
            d.mkdir(parents=True)
            subprocess.run([str(self.ybb_gen), str(d / "s")] + [f"{k}={v}" for k, v in kw.items()], check=True, stdout=subprocess.DEVNULL, timeout=3600)
            (d / "done").write_text("ok")
        return sorted(d.glob("s-*.ybb"))

    def oracle_sha(self, snap):
        """oracle の出力の SHA-256。oracle が解けなければ None。"""
        key = sha256(snap)
        odir = self.work / "oracle"
        odir.mkdir(exist_ok=True)
        cache = odir / (key + ".txt")
        if cache.exists():
            return cache.read_text().strip() or None
        name = key[:24]
        shutil.copyfile(snap, odir / (name + ".ybb"))
        try:
            ok = run_oracle(self.oracle, odir, name + ".ybb", name + ".out.ybb", timeout=1800)
        except subprocess.TimeoutExpired:
            ok = False
        out = odir / (name + ".out.ybb")
        sha = sha256(out) if ok else ""
        for p in (out, odir / (name + ".ybb"), odir / (name + ".out.ybb.oracle.log")):
            if p.exists():
                p.unlink()
        cache.write_text(sha)
        return sha or None

    def out(self, tag):
        self.count += 1
        return self.run / "out" / f"{tag}-{self.count}.ybb"

    # ---- petad
    def daemon(self, name, env=None, noisy=False, exe=None, preexec_fn=None, ledger=None):
        self.count += 1
        tag = f"{name}-{self.count}"
        e = {"PETAD_LEDGER_DIR": str(ledger or (self.run / "ledger" / tag)), "PETAD_LABEL": name}
        e.update(self.env)
        e.update(env or {})
        d = Daemon(exe or self.petad, env=e, stderr_path=self.run / "stderr" / (tag + ".log"), prefix=self.prefix, base_env=self.base_env,
                   preexec_fn=preexec_fn, ready_timeout=300)
        d.ledger_dir = Path(e["PETAD_LEDGER_DIR"])
        d.noisy = noisy
        d.tag = tag
        d.ok(f"threads {self.threads}")
        return d

    def finish(self, d, expect_alive=True):
        if d.alive():
            code = d.quit(120)
            self.check(code == 0, f"{d.tag}: daemon exits with code 0 after quit", f"code {code}; see {d.stderr_path}")
        elif expect_alive:
            self.check(False, f"{d.tag}: daemon was still running at the end of the test", f"see {d.stderr_path}")
        if not d.noisy and self.sanitizer:
            log = Path(d.stderr_path).read_bytes()
            hit = [m.decode() for m in SANITIZER_MARKS if m in log]
            self.check(not hit, f"{d.tag}: no sanitizer report", f"{hit} in {d.stderr_path}")

    @contextlib.contextmanager
    def session(self, name, **kw):
        d = self.daemon(name, **kw)
        try:
            yield d
        except BaseException:
            if d.alive():
                d.kill()
            raise
        else:
            self.finish(d)

    def ledger_lines(self, d):
        lines = []
        for p in sorted(Path(d.ledger_dir).glob("ledger-*.jsonl")):
            for raw in p.read_text(encoding="utf-8").splitlines():
                if raw.strip():
                    lines.append(json.loads(raw))
        return lines

    def expect_identical(self, r, tag):
        fc = r.get("fast_check") or {}
        w = fc.get("worker") or {}
        # 子は囲いに入ってから動く。メモリ上限を頼んだ場合は、掛かったことを確かめてから動く（wine では確かめられないので false のまま）。
        limited = bool(fc.get("memory_limit")) and self.linux_native
        self.check(w.get("started") is True and w.get("contained") is True and w.get("memory_limited") is limited,
                   f"{tag}: the fast worker ran inside its containment (memory limit confirmed: {limited})", json.dumps(w))
        self.check(fc.get("skip_reason") is None and fc.get("budget_limited") is False and fc.get("timeout_s") == fc.get("timeout_wanted_s")
                   and isinstance(fc.get("elapsed_before_check_s"), (int, float)) and fc.get("budget_s") is not None,
                   f"{tag}: the check was not shortened or skipped for the solve time budget", json.dumps({k: fc.get(k) for k in ("skip_reason", "budget_limited", "timeout_s", "timeout_wanted_s", "budget_s")}))
        return self.check(fc.get("identical") is True and fc.get("status") == "identical" and fc.get("verified") is True
                          and fc.get("compared_positions") == r.get("positions") and fc.get("mismatched_positions") == 0
                          and fc.get("size_mismatch") is False and (fc.get("ledger") or {}).get("ok") is True,
                          f"{tag}: fast check compared every position and found no difference", json.dumps(fc)[:500])

    def solve_write(self, d, snap, tag, identical=True):
        """solve → write → oracle と照合。solve の応答を返す。"""
        r = d.ok("solve", 3600)
        if identical:
            self.expect_identical(r, tag)
        out = self.out(tag)
        w = d.ok(f"write {out}", 3600)
        want = self.oracle_sha(snap)
        self.check(want is not None and sha256(out) == want, f"{tag}: written file equals the oracle output (SHA-256)")
        self.check(w.get("solver") == "ref" and w.get("generation") == r.get("generation") and w.get("output_fingerprint") == r.get("output_fingerprint"),
                   f"{tag}: write reports the ref result of the same generation", json.dumps(w)[:300])
        out.unlink()
        return r


# ------------------------------------------------------------------------------------------------ 試験

def t_modes(c):
    """load→solve→write。4方式とも oracle と同じバイト列。checked は全局面・全配列を突き合わせて一致。"""
    for depth in (0, 1):
        snap = c.gen(f"base-{c.positions}-d{depth}", positions=c.positions, depth=depth, cycles=30, seed=11 + depth)[0]
        want = c.oracle_sha(snap)
        c.check(want is not None, f"depth={depth}: oracle solved the snapshot")
        with c.session("modes") as d:
            c.check(d.ready.get("ok") is True and d.ready.get("cmd") == "ready" and d.ready.get("solver") == "checked", "ready line reports the checked solver", d.ready)
            for mode in ("checked", "ref", "safe", "fast"):
                d.ok(f"solver {mode}")
                d.ok(f"load {snap}", 3600)
                r = d.ok("solve-compare" if mode in ("safe", "fast") else "solve", 3600)
                out = c.out(f"modes-d{depth}-{mode}")
                w = d.ok(f"write {out}", 3600)
                c.check(sha256(out) == want, f"depth={depth} solver={mode}: written file equals the oracle output")
                if mode == "checked":
                    c.expect_identical(r, f"depth={depth} checked")
                    c.check(w.get("solver") == "ref", "checked writes the ref result")
                    c.note(f"core_states_d{depth}", r.get("core_states"))
                    c.check(sum(r.get("core_states") or [0]) > 0, f"depth={depth}: the snapshot contains check cycles (core states)", r.get("core_states"))
                else:
                    c.check("fast_check" not in r, f"solver={mode}: no fast_check in the response")
                    c.check(w.get("solver") == mode, f"solver={mode}: write reports the solver", w.get("solver"))
                if mode in ("safe", "fast"):
                    c.check(r.get("compared_with_ref") is True, f"solver={mode}: solve-compare compared with ref")
                out.unlink()
    ref_exe = c.bin / "petad_ref_release"
    if c.variant == "release" and ref_exe.exists():
        with c.session("refbuild", exe=ref_exe) as d:
            c.check(d.ready.get("solver") == "ref", "Ref build: ready line reports ref")
            d.ok(f"load {snap}")
            r = d.ok("solve")
            out = c.out("refbuild")
            d.ok(f"write {out}")
            c.check(sha256(out) == want and "fast_check" not in r, "Ref build: output equals oracle, no fast check")
            c.check(not list(Path(d.ledger_dir).glob("*")) if Path(d.ledger_dir).exists() else True, "Ref build: writes no ledger")
            out.unlink()


def t_chain(c):
    """apply を重ねる（追加・削除・改変・千日手の循環）。毎世代、出力が oracle と一致し、全局面の検査が一致。"""
    plans = [("a", c.chain, dict(add=300, delete=120, modify=200, depth=1, cycles=20, seed=5)),
             ("b", max(4, c.chain // 3), dict(add=60, delete=400, modify=40, depth=0, cycles=5, seed=6))]
    for name, gens, kw in plans:
        snaps = c.gen(f"chain-{name}-{c.positions}-{gens}", positions=c.positions, generations=gens + 1, **kw)
        totals = {"added": 0, "deleted": 0, "modified": 0, "reconverted": 0, "audited": 0}
        with c.session("chain-" + name, env={"PETAD_AUDIT_EVERY": "3"}) as d:
            d.ok(f"load {snaps[0]}", 3600)
            for g, snap in enumerate(snaps):
                if g:
                    a = d.ok(f"apply {snap}", 3600)
                    for k in ("added", "deleted", "modified", "reconverted"):
                        totals[k] += a[k]
                    totals["audited"] += a.get("audited") is True
                    c.check(a.get("applies_since_load") == g, f"chain {name} gen {g}: applies_since_load counts up")
                c.solve_write(d, snap, f"chain {name} gen {g}")
                if g % 10 == 0 or g == len(snaps) - 1:
                    v = d.cmd("verify-graph", 3600)
                    c.check(v.get("ok") is True and v.get("mismatched_positions") == 0, f"chain {name} gen {g}: verify-graph finds no difference", v)
                    k = d.cmd("check-retro", 3600)
                    c.check(k.get("ok") is True, f"chain {name} gen {g}: check-retro finds every parent", json.dumps(k)[:300])
            lines = c.ledger_lines(d)
            c.check(len(lines) == len(snaps) and all(x["fast"]["status"] == "identical" for x in lines), f"chain {name}: one ledger line per generation, all identical")
            cum = lines[-1]["cumulative"]
            c.check(cum["generations"] == len(snaps) and cum["identical_generations"] == len(snaps) and cum["consecutive_identical"] == len(snaps)
                    and cum["verified_positions"] == sum(x["snapshot"]["positions"] for x in lines)
                    and cum["verified_edges"] == sum(x["snapshot"]["edges"] for x in lines), f"chain {name}: cumulative counters equal the sum of the lines", cum)
            # 最後の世代を load し直しても同じ（差分更新と全量構築が同じ結果）。
            d.ok(f"load {snaps[-1]}", 3600)
            c.solve_write(d, snaps[-1], f"chain {name} reload")
        c.check(totals["added"] > 0 and totals["deleted"] > 0 and totals["modified"] > 0 and totals["audited"] > 0, f"chain {name}: the chain exercised add/delete/modify/audit", totals)
        c.note(f"chain_{name}", dict(generations=len(snaps), **totals))


def t_memory(c):
    """同じ2つの snapshot を交互に apply→solve→write し続け、メモリが増え続けないことを見る。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    series = []
    with c.session("memory") as d:
        d.ok(f"load {snaps[0]}")
        for i in range(c.memory_iters):
            snap = snaps[(i + 1) % 2]
            d.ok(f"apply {snap}")
            r = d.ok("solve")
            if not (r.get("fast_check") or {}).get("identical"):
                c.check(False, f"memory iteration {i}: fast check identical", json.dumps(r.get("fast_check"))[:300])
            out = c.out("mem")
            w = d.ok(f"write {out}")
            if i < 2:
                c.check(sha256(out) == c.oracle_sha(snap), f"memory iteration {i}: output equals oracle")
            out.unlink()
            series.append(w["private_bytes"])
        peak = d.ok("stats")["peak_working_set"]
    q = max(1, len(series) // 4)
    early, late = max(series[q:2 * q]), max(series[-q:])
    c.note("private_bytes", {"iterations": len(series), "first": series[0], "early_max": early, "late_max": late, "max": max(series), "peak_working_set": peak})
    if c.sanitizer or not c.linux_native:
        raise Skip(f"measured only (not judged) under {c.variant}")
    c.check(late <= early * 1.10 + (8 << 20), f"private bytes do not keep growing over {len(series)} applies", f"early max {early}, late max {late}")


def t_faults(c):
    """高速版の子プロセスに故障を起こす。どの故障でも solve は成功し、書き出しは oracle と一致、常駐は続く。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    env = {"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_FAST_BREAKER": "0", "PETAD_MAX_GRAPH_DUMPS": "2", "PETAD_MAX_MISMATCH_REPORTS": "4"}
    if c.memory_limit:
        env["PETAD_FAST_MEM_LIMIT_MB"] = "256"
    seen = {}
    with c.session("faults", env=env, noisy=True) as d:
        d.ok(f"load {snaps[0]}")
        c.check(d.ok("config").get("test_hooks") is True, "test hooks are enabled for this daemon")
        i = 0
        for fault, expected in FAULTS:
            if fault == "alloc" and not c.memory_limit:
                continue  # メモリ上限なしでは 4GB 確保して正常終了するだけ（上限の試験にならない）
            i += 1
            snap = snaps[i % 2]
            d.ok(f"apply {snap}")
            d.ok(f"test-fast-fault {fault}")
            d.ok("fast-timeout " + ("3" if expected == "timeout" else "120"))
            t = time.time()
            r = c.solve_write(d, snap, f"fault {fault}", identical=False)
            fc = r.get("fast_check") or {}
            seen[fault] = fc.get("status")
            c.check(fc.get("status") == expected, f"fault {fault}: status is {expected}", json.dumps(fc)[:400])
            c.check(fc.get("identical") is (expected == "identical"), f"fault {fault}: identical is {expected == 'identical'}")
            c.check(fc.get("verified") is (expected in ("identical", "mismatch")), f"fault {fault}: verified flag")
            if expected == "timeout":
                c.check(time.time() - t < 60, f"fault {fault}: the worker was stopped by the timeout", f"{time.time() - t:.1f}s")
            w = fc.get("worker") or {}
            if fault in ("limit_fail", "spawn_fail"):
                c.check(w.get("started") is False and w.get("contained") is False and w.get("memory_limited") is False and w.get("wall_s", 1) < 5,
                        f"fault {fault}: the worker never ran", json.dumps(w))
            else:
                c.check(w.get("started") is True and w.get("contained") is True, f"fault {fault}: the worker ran inside its containment", json.dumps(w))
            if fault == "limit_fail":
                c.check("not started" in fc.get("diff", "") or "before it ran" in fc.get("diff", ""), "fault limit_fail: the response says the worker was not started", fc.get("diff"))
            if expected == "mismatch":
                c.check(fc.get("mismatched_positions", 0) > 0 or fc.get("size_mismatch") is True, f"fault {fault}: mismatch counts are reported", json.dumps(fc)[:300])
            if fault == "mismatch_one":
                c.check(fc.get("mismatched_positions") == 1 and fc.get("mismatch_by_field", {}).get("selected") == 1 and fc.get("first_mismatch") == 0,
                        "fault mismatch_one: exactly one position, field selected, position 0", json.dumps(fc)[:300])
                rep = fc.get("report")
                c.check(bool(rep) and (d.ledger_dir / rep).exists(), "fault mismatch_one: a mismatch report file was written", rep)
                if rep and (d.ledger_dir / rep).exists():
                    j = json.loads((d.ledger_dir / rep).read_text(encoding="utf-8"))
                    ex = (j.get("examples") or [{}])[0]
                    c.check(j["totals"]["mismatched_positions"] == 1 and ex.get("position") == 0 and ex.get("sfen") and ex.get("packed_sfen_hex")
                            and ex.get("ref", {}).get("selected") != ex.get("fast", {}).get("selected") and ex.get("moves")
                            and j["build"].get("version") and j["snapshot"].get("file_fingerprint") and j["snapshot"].get("source") == str(snap),
                            "mismatch report: counts, position, sfen, ref/fast values, moves, build and snapshot identification", json.dumps(j)[:500])
            if fault == "mismatch_many":
                c.check(fc.get("mismatched_positions") == r["positions"], "fault mismatch_many: every position is counted", fc.get("mismatched_positions"))
        d.ok("test-fast-fault none")
        d.ok("fast-timeout 0")
        d.ok(f"apply {snaps[(i + 1) % 2]}")
        c.solve_write(d, snaps[(i + 1) % 2], "after faults")
        # 記録の上限。
        reports = list(d.ledger_dir.glob("mismatch-*.json"))
        dumps = list(d.ledger_dir.glob("graph-*.bin"))
        c.check(0 < len(reports) <= 4, "mismatch reports are capped (PETAD_MAX_MISMATCH_REPORTS=4)", len(reports))
        c.check(0 < len(dumps) <= 2, "graph dumps are capped (PETAD_MAX_GRAPH_DUMPS=2)", len(dumps))
        c.check(max(len(p.read_bytes()) for p in reports) < 4 << 20, "mismatch report size is bounded")
        lines = c.ledger_lines(d)
        cum = lines[-1]["cumulative"]
        counted = {}
        for x in lines:
            counted[x["fast"]["status"]] = counted.get(x["fast"]["status"], 0) + 1
        c.check(len(lines) == i + 1 and cum["generations"] == i + 1 and cum["mismatch"] == counted.get("mismatch", 0) and cum["crash"] == counted.get("crash", 0)
                and cum["timeout"] == counted.get("timeout", 0) and cum["fast_error"] == counted.get("fast_error", 0)
                and cum["out_of_memory"] == counted.get("out_of_memory", 0) and cum["setup_failed"] == counted.get("setup_failed", 0) == 2
                and cum["consecutive_identical"] == 1,
                "ledger: one line per solve and cumulative anomaly counters equal the lines", json.dumps(cum))
        # 書き出したグラフを解き直すと、本物の高速版は ref と一致する（故障は注入したものだから）。
        if dumps and c.linux_native:
            p = subprocess.run([str(c.petad), "--replay-graph", str(dumps[0])], capture_output=True, timeout=600, env={**os.environ, **c.env})
            j = json.loads(p.stdout.decode().strip().splitlines()[-1])
            c.check(p.returncode == 0 and j.get("identical") is True and j.get("fingerprint_matches_header") is True, "--replay-graph reproduces from the dump (identical)", j)
            if c.graph_replay.exists():
                p = subprocess.run([str(c.graph_replay), str(dumps[0])], capture_output=True, timeout=600)
                c.check(p.returncode == 0, "standalone graph_replay agrees", p.stdout[-300:])
    c.note("statuses", seen)


def t_ref_failure(c):
    """solve 本体（ref）が失敗したら、明示的なエラーになり、何も書き出せない。記録には ref_failed が残る。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    with c.session("reffail", env={"PETAD_ENABLE_TEST_HOOKS": "1"}) as d:
        d.ok(f"load {snaps[0]}")
        c.solve_write(d, snaps[0], "before ref failure")
        d.ok(f"apply {snaps[1]}")
        d.ok("test-ref-fault on")
        r = d.cmd("solve")
        c.check(r.get("ok") is False and "injected" in r.get("error", ""), "ref failure: solve answers ok:false with the error", r)
        out = c.out("reffail")
        w = d.cmd(f"write {out}")
        c.check(w.get("ok") is False and not out.exists() and not Path(str(out) + ".tmp").exists(), "ref failure: write is refused and nothing is created", w)
        c.check(d.ok("stats").get("solved") is False, "ref failure: stats says not solved")
        d.ok("test-ref-fault off")
        c.solve_write(d, snaps[1], "after ref failure")
        lines = c.ledger_lines(d)
        c.check([x["fast"]["status"] for x in lines] == ["identical", "ref_failed", "identical"] and lines[-1]["cumulative"]["ref_failed"] == 1
                and lines[-1]["cumulative"]["consecutive_identical"] == 1, "ref failure is recorded and resets the consecutive count", lines[-1]["cumulative"])


def t_stale(c):
    """異常のあとに、古い世代の結果が書き出されないこと。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    bad = c.run / "out" / "truncated.ybb"
    bad.write_bytes(snaps[1].read_bytes()[:-7])
    with c.session("stale") as d:
        def refused(tag, command=None):
            out = c.out("stale")
            w = d.cmd(command or f"write {out}")
            c.check(w.get("ok") is False and not out.exists() and not Path(str(out) + ".tmp").exists(), f"{tag}: write refused, no file", w)
            return w
        refused("before any load")
        d.ok(f"load {snaps[0]}")
        refused("loaded but not solved")
        c.solve_write(d, snaps[0], "stale baseline")
        # 既にあるファイルへは書かない。
        d.ok("solve")
        out = c.out("stale-exists")
        d.ok(f"write {out}")
        before = sha256(out)
        w = d.cmd(f"write {out}")
        c.check(w.get("ok") is False and "exists" in w.get("error", "") and sha256(out) == before, "existing output is never overwritten", w)
        out.unlink()
        c.check(d.cmd("write").get("ok") is False, "write without a path fails")
        # solve の後で apply したら、前の結果は書けない。
        d.ok("solve")
        d.ok(f"apply {snaps[1]}")
        refused("solve, then apply")
        c.solve_write(d, snaps[1], "after apply")
        # apply が失敗: state は前のまま。solve も write も拒否。次の正常な apply で復帰。
        d.ok("solve")
        for what, path in (("missing file", c.run / "out" / "no-such.ybb"), ("truncated file", bad)):
            a = d.cmd(f"apply {path}")
            c.check(a.get("ok") is False, f"apply of a {what} fails", a)
            refused(f"failed apply ({what})")
            s = d.cmd("solve")
            c.check(s.get("ok") is False and "refused" in s.get("error", ""), f"failed apply ({what}): solve is refused until a snapshot is applied", s)
            st = d.ok("stats")
            c.check(st.get("source") == str(snaps[1]) and st.get("solve_blocked") is True and st.get("solved") is False, f"failed apply ({what}): state unchanged and blocked", st)
        d.ok(f"apply {snaps[0]}")
        c.solve_write(d, snaps[0], "recovered after failed apply")
        # load が失敗: state なし。
        d.ok("solve")
        l = d.cmd(f"load {bad}")
        c.check(l.get("ok") is False, "load of a truncated file fails", l)
        refused("failed load")
        c.check(d.cmd("solve").get("ok") is False and d.cmd("apply " + str(snaps[0])).get("ok") is False, "failed load: solve and apply are refused (no state)")
        d.ok(f"load {snaps[1]}")
        c.solve_write(d, snaps[1], "recovered after failed load")
        # solve し直さずに2回書くのは、同じ世代なら同じ内容。
        d.ok("solve")
        o1, o2 = c.out("twice"), c.out("twice")
        d.ok(f"write {o1}")
        d.ok(f"write {o2}")
        c.check(sha256(o1) == sha256(o2) == c.oracle_sha(snaps[1]), "writing the same generation twice gives the same bytes")
        o1.unlink()
        o2.unlink()


def corrupt_variants(base, nxt, count, seed):
    """壊した snapshot を (名前, バイト列) で返す。"""
    rng = random.Random(seed)
    good = base.read_bytes()
    n = struct.unpack_from("<Q", good, 16)[0]
    moves_base = HEADER.size + n * INDEX.size
    out = []

    def patched(pos, data):
        b = bytearray(good)
        b[pos:pos + len(data)] = data
        return bytes(b)
    out.append(("empty", b""))
    out.append(("header-10-bytes", good[:10]))
    out.append(("header-only", good[:32]))
    out.append(("truncated-mid-index", good[:HEADER.size + (n // 2) * INDEX.size + 13]))
    out.append(("truncated-index-end", good[:moves_base]))
    out.append(("truncated-mid-moves", good[:moves_base + (len(good) - moves_base) // 2]))
    out.append(("truncated-last-byte", good[:-1]))
    out.append(("bad-magic", patched(0, b"XANE")))
    out.append(("flags-2", patched(24, struct.pack("<Q", 2))))
    out.append(("flags-all", patched(24, b"\xff" * 8)))
    out.append(("flags-toggle-depth", patched(24, struct.pack("<Q", struct.unpack_from("<Q", good, 24)[0] ^ 1))))
    out.append(("n-zero", patched(16, struct.pack("<Q", 0))))
    out.append(("n-huge", patched(16, struct.pack("<Q", 1 << 62))))
    out.append(("n-max", patched(16, b"\xff" * 8)))
    out.append(("n-plus-1", patched(16, struct.pack("<Q", n + 1))))
    out.append(("n-minus-1", patched(16, struct.pack("<Q", n - 1))))
    rec = lambda k: HEADER.size + k * INDEX.size  # noqa: E731
    out.append(("offset-out-of-range", patched(rec(n // 3) + 32, struct.pack("<Q", 1 << 40))))
    out.append(("offset-max", patched(rec(n // 3) + 32, b"\xff" * 8)))
    out.append(("count-65535-last", patched(rec(n - 1) + 42, b"\xff\xff")))
    out.append(("count-zero", patched(rec(5) + 42, b"\x00\x00")))
    out.append(("ply-ffff", patched(rec(7) + 40, b"\xff\xff")))
    out.append(("duplicate-record", patched(rec(11), good[rec(10):rec(10) + INDEX.size])))
    a, b2 = good[rec(20):rec(20) + INDEX.size], good[rec(21):rec(21) + INDEX.size]
    out.append(("swapped-records", patched(rec(20), b2 + a)))
    out.append(("trailing-garbage", good + bytes(rng.getrandbits(8) for _ in range(100))))
    out.append(("packed-zero", patched(rec(3), b"\x00" * 32)))
    out.append(("packed-ff", patched(rec(n - 1), b"\xff" * 32)))
    out.append(("all-zero-after-header", good[:32] + b"\x00" * (len(good) - 32)))
    out.append(("partial-copy-of-next", nxt.read_bytes()[:len(good) * 2 // 3]))
    b = bytearray(good)  # 全局面の手番を反転（手番でない側が王手されている局面が多数できる）
    for k in range(n):
        b[rec(k)] ^= 1
    out.append(("all-turns-flipped", bytes(b)))
    for i in range(count):  # 局面の符号列の1ビットだけ（形としては正しいまま、おかしな局面になることが多い）
        pos = rec(rng.randrange(n)) + rng.randrange(32)
        out.append((f"packed-bitflip-{i}", patched(pos, bytes([good[pos] ^ (1 << rng.randrange(8))]))))
    for i in range(count):
        kind = i % 4
        if kind == 0:  # 局面の符号列をでたらめにする
            out.append((f"packed-random-{i}", patched(rec(rng.randrange(n)), bytes(rng.getrandbits(8) for _ in range(32)))))
        elif kind == 1:  # index のどこか1ビット
            pos = HEADER.size + rng.randrange(n * INDEX.size)
            out.append((f"index-bitflip-{i}", patched(pos, bytes([good[pos] ^ (1 << rng.randrange(8))]))))
        elif kind == 2:  # 手のどこか数バイト
            b = bytearray(good)
            for _ in range(rng.randrange(1, 8)):
                pos = moves_base + rng.randrange(len(good) - moves_base)
                b[pos] ^= 1 << rng.randrange(8)
            out.append((f"moves-bitflip-{i}", bytes(b)))
        else:  # 任意の位置で切れている（書き込み途中）
            out.append((f"truncated-random-{i}", good[:rng.randrange(1, len(good))]))
    return out


def t_corrupt(c):
    """壊れた・途中までしか書かれていない snapshot。落ちない・固まらない・誤った結果を出さない・後の世代を汚さない。"""
    snaps = c.gen("corrupt-base", positions=1500, generations=2, add=80, delete=40, modify=60, depth=1, cycles=5, seed=31)
    good0, good1 = snaps
    variants = corrupt_variants(good0, good1, c.fuzz, 99)
    folder = c.run / "corrupt"
    folder.mkdir()
    stats = {"variants": len(variants), "rejected_load": 0, "rejected_apply": 0, "accepted_load": 0, "accepted_apply": 0, "accepted_verified": 0,
             "oracle_failed": 0, "daemon_died": 0}
    died, wrong, unverifiable = [], [], []
    d = c.daemon("corrupt")
    try:
        for name, data in variants:
            path = folder / (name + ".ybb")
            path.write_bytes(data)
            for op in ("apply", "load"):
                try:
                    if not d.alive():
                        d = c.daemon("corrupt")
                    if op == "apply":
                        d.ok(f"load {good0}")
                        d.ok("solve")
                    r = d.cmd(f"{op} {path}", 300)
                    if r.get("ok"):
                        stats["accepted_" + op] += 1
                        s = d.cmd("solve", 300)
                        if s.get("ok"):
                            out = c.out("corrupt")
                            d.ok(f"write {out}")
                            want = c.oracle_sha(path)
                            if want is None:
                                stats["oracle_failed"] += 1
                                unverifiable.append(f"{name}/{op}")
                            elif sha256(out) != want:
                                wrong.append(f"{name}/{op}")
                            else:
                                stats["accepted_verified"] += 1
                            if (s.get("fast_check") or {}).get("identical") is not True:
                                wrong.append(f"{name}/{op}: fast check {json.dumps(s.get('fast_check'))[:200]}")
                            out.unlink()
                    else:
                        stats["rejected_" + op] += 1
                        out = c.out("corrupt")
                        w = d.cmd(f"write {out}")
                        if w.get("ok") or out.exists():
                            wrong.append(f"{name}/{op}: write after a failed {op} was not refused")
                    # 後の世代が汚れていないこと。
                    if op == "apply" and not r.get("ok"):
                        d.ok(f"apply {good1}")
                    else:
                        d.ok(f"load {good1}")
                    s = d.ok("solve")
                    out = c.out("corrupt-next")
                    d.ok(f"write {out}")
                    if sha256(out) != c.oracle_sha(good1) or (s.get("fast_check") or {}).get("identical") is not True:
                        wrong.append(f"{name}/{op}: the next good generation differs from the oracle")
                    out.unlink()
                except DaemonError as e:
                    stats["daemon_died"] += 1
                    died.append(f"{name}/{op}: {e}")
                    if d.alive():
                        d.kill()
    finally:
        if d.alive():
            c.finish(d)
    c.note("stats", stats)
    c.note("died", died[:20])
    c.note("accepted_but_oracle_failed", unverifiable[:20])
    c.check(not wrong, "no corrupt snapshot produced an output that differs from the oracle, and no later generation was contaminated", wrong[:5])
    c.check(not died, "the daemon survived every corrupt snapshot (no crash, no hang)", died[:5])
    c.check(not unverifiable, "every corrupt snapshot that petad accepted was also solved by the oracle (so the output could be verified)", unverifiable[:8])
    c.check(stats["rejected_load"] > 10 and stats["accepted_verified"] > 0, "the variants covered both rejected and accepted inputs", stats)


def t_disk_full(c):
    """書き出し先のディスクが満杯。エラーになり、完成ファイルも .tmp も残らず、常駐は続く。記録先が満杯でも solve は成功する。"""
    if not c.linux_native or os.geteuid() != 0:
        raise Skip("needs root on Linux to mount a small tmpfs")
    snap = c.gen(f"base-{c.positions}-d1", positions=c.positions, depth=1, cycles=30, seed=12)[0]
    mnt = c.run / "smalldisk"
    mnt.mkdir()
    if subprocess.run(["mount", "-t", "tmpfs", "-o", "size=256k", "tmpfs", str(mnt)]).returncode != 0:
        raise Skip("cannot mount tmpfs in this environment")
    try:
        with c.session("diskfull") as d:
            d.ok(f"load {snap}")
            d.ok("solve")
            out = mnt / "out.ybb"
            w = d.cmd(f"write {out}")
            c.check(w.get("ok") is False, "write to a full disk answers ok:false", w)
            c.check(not out.exists() and not list(mnt.iterdir()), "no output file and no .tmp left on the full disk", [p.name for p in mnt.iterdir()])
            c.check(d.ok("stats").get("solved") is True, "the solve result is still valid after the failed write")
            good = c.out("diskfull-good")
            d.ok(f"write {good}")
            c.check(sha256(good) == c.oracle_sha(snap), "writing to a good disk afterwards equals the oracle")
            good.unlink()
        # 記録先が満杯: solve は成功、応答に記録失敗が出る。
        with open(mnt / "fill", "wb", buffering=0) as f:  # 1バイトも書けなくなるまで埋める
            for size in (4096, 1):
                try:
                    while True:
                        f.write(b"x" * size)
                except OSError:
                    pass
        with c.session("ledgerfull", ledger=mnt / "led") as d:
            d.ok(f"load {snap}")
            r = d.ok("solve")
            fc = r.get("fast_check") or {}
            c.check(fc.get("identical") is True and (fc.get("ledger") or {}).get("ok") is False and (fc.get("ledger") or {}).get("error"),
                    "full ledger disk: solve succeeds and the response reports the ledger failure", json.dumps(fc.get("ledger")))
            out = c.out("ledgerfull")
            d.ok(f"write {out}")
            c.check(sha256(out) == c.oracle_sha(snap), "full ledger disk: output equals the oracle")
            out.unlink()
    finally:
        subprocess.run(["umount", str(mnt)])


def t_kill_write(c):
    """write の途中でプロセスを強制終了する。完成ファイルは「無い」か「完全（oracle と一致）」のどちらか。"""
    if not c.linux_native:
        raise Skip("uses POSIX signals")
    snap = c.gen("big-d1", positions=120000 if not c.quick else 30000, depth=1, cycles=30, seed=41)[0]
    want = c.oracle_sha(snap)
    outcomes = {"absent": 0, "complete": 0, "partial": 0, "tmp_left": 0}
    rng = random.Random(7)
    rounds = 6 if c.quick else 24
    for i in range(rounds):
        d = c.daemon("killwrite")
        d.ok("threads 1")
        d.ok(f"load {snap}", 3600)
        d.ok("solve", 3600)
        out = c.out("killwrite")
        tmp = Path(str(out) + ".tmp")
        d.send(f"write {out}")
        deadline = time.time() + 60
        while not tmp.exists() and not out.exists() and time.time() < deadline:
            time.sleep(0.0005)
        time.sleep(rng.random() * 0.03 if i % 3 else 0)
        d.p.send_signal(signal.SIGKILL)
        d.p.wait()
        d._close()
        if out.exists():
            if sha256(out) == want:
                outcomes["complete"] += 1
            else:
                outcomes["partial"] += 1
            out.unlink()
        else:
            outcomes["absent"] += 1
        if tmp.exists():
            outcomes["tmp_left"] += 1
            # 残った .tmp は次の write の妨げにならない。
            if outcomes["tmp_left"] == 1:
                with c.session("killwrite-after") as d2:
                    d2.ok(f"load {snap}", 3600)
                    d2.ok("solve", 3600)
                    d2.ok(f"write {out}", 3600)
                    c.check(sha256(out) == want and not tmp.exists(), "a leftover .tmp does not prevent the next write")
                    out.unlink()
            if tmp.exists():
                tmp.unlink()
    c.note("outcomes", outcomes)
    c.check(outcomes["partial"] == 0, "no partially written file ever appears under the final name", outcomes)
    c.check(outcomes["absent"] > 0, "at least one kill landed before the rename (the test exercised the window)", outcomes)


def t_kill_solve(c):
    """高速版の検査中に親を強制終了する。子プロセスが残らない。"""
    if not c.linux_native:
        raise Skip("uses POSIX signals and /proc")
    snap = c.gen(f"base-{c.positions}-d1", positions=c.positions, depth=1, cycles=30, seed=12)[0]
    d = c.daemon("killsolve", env={"PETAD_ENABLE_TEST_HOOKS": "1"}, noisy=True)
    d.ok(f"load {snap}")
    d.ok("test-fast-fault hang")
    d.send("solve")
    worker = None
    deadline = time.time() + 60
    while worker is None and time.time() < deadline:
        for p in Path("/proc").iterdir():
            if p.name.isdigit():
                try:
                    stat = (p / "stat").read_text().rsplit(")", 1)[1].split()
                    if int(stat[1]) == d.p.pid and b"--fast-worker" in (p / "cmdline").read_bytes():
                        worker = int(p.name)
                except (OSError, IndexError, ValueError):
                    pass
        time.sleep(0.01)
    c.check(worker is not None, "the fast worker runs as a separate child process")
    d.p.send_signal(signal.SIGKILL)
    d.p.wait()
    d._close()
    gone = False
    for _ in range(100):
        try:
            state = Path(f"/proc/{worker}/stat").read_text().rsplit(")", 1)[1].split()[0] if worker else "X"
        except OSError:
            state = "X"
        if state in ("X", "Z"):
            gone = True
            break
        time.sleep(0.05)
    c.check(gone, "the worker does not outlive a killed daemon")


def t_breaker(c):
    """子の異常が続いたら検査を休み（skipped）、決まった間隔で試し直す。休んでいる間も書き出しは正しい。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    env = {"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_FAST_BREAKER": "2", "PETAD_FAST_RETRY_EVERY": "3", "PETAD_MAX_GRAPH_DUMPS": "0"}
    with c.session("breaker", env=env, noisy=True) as d:
        d.ok(f"load {snaps[0]}")
        seq = []

        def step(tag):
            i = len(seq) + 1
            d.ok(f"apply {snaps[i % 2]}")
            r = c.solve_write(d, snaps[i % 2], f"breaker {tag}", identical=False)
            fc = r["fast_check"]
            seq.append((fc["status"], fc["breaker_open"]))
            c.check(fc["identical"] is (fc["status"] == "identical") and (fc["status"] != "skipped" or fc["verified"] is False), f"breaker {tag}: skipped is never reported as identical", fc)
            return fc
        d.ok("test-fast-fault crash")
        for i in range(5):
            step(f"crash {i}")
        c.check(seq == [("crash", False), ("crash", True), ("skipped", True), ("skipped", True), ("crash", True)], "two failures open the breaker; every third generation is retried", seq)
        d.ok("test-fast-fault none")
        for i in range(3):
            step(f"healthy {i}")
        c.check(seq[5:] == [("skipped", True), ("skipped", True), ("identical", False)], "a successful retry closes the breaker", seq[5:])
        d.ok("test-fast-fault crash")
        step("crash again")
        step("crash again 2")
        c.check(seq[-1] == ("crash", True), "breaker opens again")
        d.ok("test-fast-fault none")
        c.check(d.ok("fast-check reset").get("breaker_open") is False, "fast-check reset answers")
        fc = step("after reset")
        c.check(fc["status"] == "identical", "after fast-check reset the next generation is checked", fc)
        cum = c.ledger_lines(d)[-1]["cumulative"]
        c.check(cum["skipped"] == 4 and cum["crash"] == 5 and cum["identical_generations"] == 2 and cum["verified_generations"] == 2 and cum["generations"] == 11,
                "skipped generations are counted separately and not as verified", cum)


def t_budget(c):
    """solve 全体の時間枠（GUI は1命令を 1,800 秒までしか待たない）: ref の後の残り時間で高速版を打ち切る・残っていなければ検査しない。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    env = {"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_FAST_BREAKER": "2", "PETAD_MAX_GRAPH_DUMPS": "5", "PETAD_TEST_BUDGET_RESERVE_S": "2", "PETAD_TEST_MIN_CHECK_S": "1"}
    step = [0]

    def solve(d, tag, **expect):
        step[0] += 1
        snap = snaps[step[0] % 2]
        d.ok(f"apply {snap}")
        t = time.time()
        r = c.solve_write(d, snap, tag, identical=False)
        fc = r.get("fast_check") or {}
        fc["_wall"] = time.time() - t
        for k, v in expect.items():
            c.check(fc.get(k) == v, f"{tag}: {k} is {v!r}", json.dumps({x: fc.get(x) for x in ("status", "skip_reason", "budget_limited", "timeout_s", "timeout_wanted_s", "budget_s", "diff")}))
        c.check(fc.get("identical") is (fc.get("status") == "identical") and fc.get("verified") is (fc.get("status") in ("identical", "mismatch")), f"{tag}: identical / verified flags follow the status")
        return fc
    with c.session("budget", env=env, noisy=True) as d:
        d.ok(f"load {snaps[0]}")
        cfg = d.ok("config")
        c.check(cfg.get("solve_budget_s") == 1500 and cfg.get("solve_budget_reserve_s") == 2 and cfg.get("min_check_s") == 1, "config shows the budget settings", cfg)
        fc = solve(d, "default budget", status="identical", budget_limited=False, skip_reason=None, budget_s=1500)
        c.check(fc.get("timeout_s") == fc.get("timeout_wanted_s") == 180, "default budget: the automatic timeout (180 s minimum) is used unchanged", fc.get("timeout_s"))
        # 残り時間で打ち切る: ref までに掛かる時間（e0）の後に 5 秒ほど残る時間枠にする（余裕は試験用に 2 秒）。制限時間は自動（180 秒）のまま。
        e0 = fc.get("elapsed_before_check_s") or 0
        small = round(2 * e0 + 8, 1)
        d.ok("test-fast-fault hang")
        d.ok(f"solve-budget {small}")
        fc = solve(d, "hang within a small budget", status="timeout", budget_limited=True, skip_reason=None, budget_s=small)
        c.check(isinstance(fc.get("timeout_s"), (int, float)) and 1 <= fc["timeout_s"] <= small - 2 and fc.get("timeout_wanted_s") == 180, "small budget: the timeout was cut to the time left", (fc.get("timeout_s"), fc.get("timeout_wanted_s"), small))
        c.check(fc["_wall"] < small + 4 + e0, "small budget: solve + write answered within the budget (plus the write)", f"{fc['_wall']:.1f}s of {small}")
        c.check(fc.get("graph_dump") is None and "not enough time left" in fc.get("notes", ""), "small budget: the reproduction dump is skipped when no time is left", (fc.get("graph_dump"), fc.get("notes")))
        # 時間が残っていない: 検査をしない（子を起動しない）。子の異常には数えない。
        d.ok("solve-budget 2.5")
        before = fc.get("consecutive_failures")
        fc = solve(d, "no time left", status="skipped", skip_reason="time_budget", budget_limited=False)
        c.check((fc.get("worker") or {}).get("started") is False and fc["_wall"] < 5 and fc.get("consecutive_failures") == before and fc.get("breaker_open") is False,
                "no time left: the worker is not started, and this is not counted as a worker failure", json.dumps(fc)[:300])
        # 枠なし（0）: 指定した制限時間だけで打ち切る。再現用のグラフも書く。
        d.ok("solve-budget 0")
        d.ok("fast-timeout 3")
        fc = solve(d, "no budget", status="timeout", budget_limited=False, budget_s=0)
        c.check(fc.get("timeout_s") == 3 and bool(fc.get("graph_dump")), "no budget: the configured timeout is used and the graph is dumped", (fc.get("timeout_s"), fc.get("graph_dump"), fc.get("notes")))
        c.check(fc.get("breaker_open") is True, "two worker timeouts opened the breaker (the budget skip in between did not reset or count)", fc.get("consecutive_failures"))
        d.ok("fast-check reset")
        # 制限時間のほうが短ければ、時間枠は関係しない。
        d.ok("solve-budget 60")
        fc = solve(d, "timeout shorter than the budget", status="timeout", budget_limited=False, budget_s=60)
        c.check(fc.get("timeout_s") == 3, "timeout shorter than the budget: unchanged", fc.get("timeout_s"))
        # 元に戻すと、普通に一致する。
        d.ok("fast-check reset")
        d.ok("test-fast-fault none")
        d.ok("fast-timeout 0")
        d.ok("solve-budget default")
        solve(d, "back to default", status="identical", budget_limited=False, skip_reason=None, budget_s=1500)
        lines = c.ledger_lines(d)
        c.check([x["fast"]["status"] for x in lines] == ["identical", "timeout", "skipped", "timeout", "timeout", "identical"]
                and lines[1]["fast"].get("budget_limited") is True and lines[2]["fast"].get("skip_reason") == "time_budget"
                and all("elapsed_before_check_s" in x["fast"] and "budget_s" in x["fast"] for x in lines), "ledger records the budget decisions", [x["fast"]["status"] for x in lines])
    # 既定の余裕（60 秒）と最小の検査時間（30 秒）での打ち切り。試験用の短縮を使わない。
    with c.session("budget-real", env={"PETAD_ENABLE_TEST_HOOKS": "1", "PETAD_MAX_GRAPH_DUMPS": "0", **({"PETAD_TEST_TRUST_JOB": "1"} if not c.linux_native else {})}, noisy=True) as d:
        d.ok(f"load {snaps[0]}")
        d.ok("test-fast-fault hang")
        d.ok("solve-budget 95")
        t = time.time()
        r = c.solve_write(d, snaps[0], "hang with the real reserve", identical=False)
        fc = r.get("fast_check") or {}
        c.check(fc.get("status") == "timeout" and fc.get("budget_limited") is True and 30 <= fc.get("timeout_s", 0) <= 35 and fc.get("budget_reserve_s") == 60 and time.time() - t < 95,
                "budget 95 s with the real 60 s reserve: the hanging worker is stopped after about 35 s", json.dumps({k: fc.get(k) for k in ("status", "budget_limited", "timeout_s", "budget_reserve_s")}))
        d.ok("solve-budget 80")
        r = c.solve_write(d, snaps[0], "less than the minimum check time left", identical=False)
        fc = r.get("fast_check") or {}
        c.check(fc.get("status") == "skipped" and fc.get("skip_reason") == "time_budget", "budget 80 s: under 30 s would be left for the check, so it is skipped", json.dumps(fc)[:300])


def t_ledger(c):
    """記録の引き継ぎ（再起動をまたぐ累積）、ラベルごとの分離、途中で切れた行の扱い。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    led = c.run / "ledger" / "shared"

    def run(label, solves, env=None):
        with c.session(label, ledger=led, env={"PETAD_LABEL": label, **(env or {})}, noisy=bool(env)) as d:
            d.ok(f"load {snaps[0]}")
            if env:
                d.ok("test-fast-fault mismatch_one")
            last = None
            for i in range(solves):
                d.ok(f"apply {snaps[(i + 1) % 2]}")
                last = d.ok("solve")["fast_check"]
            cfg = d.ok("config")["ledger"]
            return last, cfg
    fc, cfg = run("book1", 3)
    c.check(fc["cumulative"]["generations"] == 3 and fc["session"]["generations"] == 3, "first run counts 3 generations", fc["cumulative"])
    fc, cfg = run("book1", 2)
    c.check(fc["cumulative"]["generations"] == 5 and fc["cumulative"]["consecutive_identical"] == 5 and fc["session"]["generations"] == 2, "second run resumes the cumulative counters", fc["cumulative"])
    c.check("resumed" in cfg.get("note", ""), "config reports that the counters were resumed", cfg)
    # 本物の記録の行が、集計スクリプトの厳しい形式の検査を通ること（通らなければ、本番で永久に eligible にならない）。
    script = Path(__file__).resolve().parents[2] / "scripts" / "fast_migration_report.py"
    r = subprocess.run([sys.executable, str(script), str(led), "--json", "--require-labels", "book1", "--min-generations", "2", "--min-days", "0"]
                       + (["--max-fast-memory-gb", "64"] if c.linux_native else []), capture_output=True, timeout=120)
    try:
        b = [x for x in json.loads(r.stdout.decode())["groups"] if x["label"] == "book1"][0]
        c.check(r.returncode == 0 and b["eligible"] is True and b["consecutive_identical"] == 5 and b["identical_but_incomplete"] == 0 and b["unparsable_lines"] == 0
                and b["missing_sequence_numbers"] == 0 and b["daemon_sessions"] == 2,
                "fast_migration_report.py accepts real ledger lines (two daemon runs, five identical generations) once the thresholds are lowered", b.get("reasons"))
    except (ValueError, KeyError, IndexError) as e:
        c.check(False, "fast_migration_report.py output for a clean real ledger", f"{e}: {r.stdout[-300:]} {r.stderr[-300:]}")
    fc, cfg = run("book2", 1)
    c.check(fc["cumulative"]["generations"] == 1, "another label starts its own count", fc["cumulative"])
    c.check((led / "ledger-book1.jsonl").exists() and (led / "ledger-book2.jsonl").exists(), "one ledger file per label")
    # 途中で切れた行（追記中に落ちた）があっても、次の行は独立した行になり、累積は最後の完全な行から引き継ぐ。
    p = led / "ledger-book1.jsonl"
    with open(p, "ab") as f:
        f.write(b'{"schema":1,"time_utc":"2026-01-01T00:00:00Z","label":"book1","fast_solver":"brok')
    fc, cfg = run("book1", 1)
    c.check(fc["cumulative"]["generations"] == 6, "a truncated last line is skipped when resuming", fc["cumulative"])
    raw = p.read_text(encoding="utf-8").splitlines()
    parsed = 0
    for line in raw:
        try:
            json.loads(line)
            parsed += 1
        except ValueError:
            pass
    c.check(len(raw) == 7 and parsed == 6, "the truncated line stays alone on its line; the new record is a separate valid line", (len(raw), parsed))
    # 食い違いは連続一致を 0 に戻す。
    fc, cfg = run("book1", 1, env={"PETAD_ENABLE_TEST_HOOKS": "1"})
    c.check(fc["status"] == "mismatch" and fc["cumulative"]["consecutive_identical"] == 0 and fc["cumulative"]["mismatch"] == 1 and fc["cumulative"]["generations"] == 7,
            "a mismatch resets the consecutive count and is counted", fc["cumulative"])
    # 集計スクリプトが同じ数字を出す。
    script = Path(__file__).resolve().parents[2] / "scripts" / "fast_migration_report.py"
    if script.exists():
        r = subprocess.run([sys.executable, str(script), str(led), "--json"], capture_output=True, timeout=120)
        try:
            j = json.loads(r.stdout.decode())
            b = [x for x in j["groups"] if x["label"] == "book1"][0]
            c.check(b["generations"] == 7 and b["identical_generations"] == 6 and b["mismatch"] == 1 and b["consecutive_identical"] == 0 and b["unparsable_lines"] == 1
                    and b["eligible"] is False, "fast_migration_report.py recomputes the same counts from the lines and refuses eligibility", b)
        except (ValueError, KeyError, IndexError) as e:
            c.check(False, "fast_migration_report.py output", f"{e}: {r.stdout[-300:]} {r.stderr[-300:]}")


def t_ledger_off(c):
    """記録を切っても（PETAD_LEDGER_DIR=off）、作れない場所を指しても、solve と write は正しく動く。"""
    snap = c.gen(f"base-{c.positions}-d1", positions=c.positions, depth=1, cycles=30, seed=12)[0]
    blocker = c.run / "out" / "not-a-directory"
    blocker.write_text("file")
    for name, target in (("off", "off"), ("unusable", str(blocker / "sub"))):
        with c.session("ledger-" + name, env={"PETAD_LEDGER_DIR": target}) as d:
            d.ok(f"load {snap}")
            r = d.ok("solve")
            fc = r["fast_check"]
            c.check(fc["identical"] is True and fc["ledger"]["ok"] is False and fc["ledger"]["error"], f"ledger {name}: check still runs, ledger failure is visible in the response", fc["ledger"])
            out = c.out("ledger-" + name)
            d.ok(f"write {out}")
            c.check(sha256(out) == c.oracle_sha(snap), f"ledger {name}: output equals the oracle")
            out.unlink()


def t_two_daemons(c):
    """2つの常駐を同時に動かす（別の book を想定）。共有メモリの名前が衝突しない。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    led = c.run / "ledger" / "twins"  # 同じ記録ファイルへ2つのプロセスが同時に足す
    a = c.daemon("twin", ledger=led)
    b = c.daemon("twin", ledger=led)
    try:
        a.ok(f"load {snaps[0]}")
        b.ok(f"load {snaps[1]}")
        for i in range(6):
            a.send("solve")
            b.send("solve")
            ra, rb = a._response("solve", 600), b._response("solve", 600)
            c.check(ra.get("ok") and rb.get("ok") and ra["fast_check"]["identical"] is True and rb["fast_check"]["identical"] is True, f"concurrent solve {i}: both identical",
                    (ra.get("fast_check"), rb.get("fast_check")))
        lines = c.ledger_lines(a)
        c.check(len(lines) == 12 and len({x["daemon"]["pid"] for x in lines}) == 2 and all(x["fast"]["status"] == "identical" for x in lines),
                "two daemons appending to one ledger file: every line is intact", len(lines))
        for d, snap in ((a, snaps[0]), (b, snaps[1])):
            out = c.out("twin")
            d.ok(f"write {out}")
            c.check(sha256(out) == c.oracle_sha(snap), f"{d.tag}: output equals the oracle")
            out.unlink()
    finally:
        c.finish(a)
        c.finish(b)


def t_commands(c):
    """おかしな命令で止まらない。応答は必ず1行の JSON。"""
    snap = c.gen(f"base-{c.positions}-d1", positions=c.positions, depth=1, cycles=30, seed=12)[0]
    with c.session("commands", env={"PETAD_ENABLE_TEST_HOOKS": "0", "PETAD_TEST_TRUST_JOB": "1", "PETAD_TEST_BUDGET_RESERVE_S": "1"}) as d:
        for cmd in ("solve-budget", "solve-budget -5", "solve-budget soon", "bogus", "threads", "threads abc", "threads 99999999999999999999", "solver", "solver turbo", "load", "load " + "x" * 5000, "apply", "write",
                    "fast-timeout", "fast-timeout -1", "fast-timeout abc", "fast-check", "test-fast-fault crash", "test-ref-fault on", "verify-graph", "check-retro",
                    'load "quoted\\path\tname".ybb', "load \x01\x02ctrl.ybb", "solve extra args"):
            r = d.cmd(cmd)
            c.check(r.get("ok") is False and isinstance(r.get("error"), str), f"command {cmd[:30]!r} answers ok:false", r)
        c.check(d.ok("threads 0")["threads"] == 1 and d.ok("threads 100000")["threads"] <= 256, "threads is clamped")
        d.ok(f"threads {c.threads}")
        d.p.stdin.write(b"\n   \n\r\n")
        d.p.stdin.write(b"stats\r\n")
        d.p.stdin.flush()
        r = d._response("stats", 60)
        c.check(r.get("ok") is True and r.get("cmd") == "stats", "blank lines are ignored and CRLF is accepted", r)
        cfg = d.ok("config")
        c.check(cfg.get("test_hooks") is False and cfg.get("solver") == "checked" and cfg["build"].get("version"), "config: test hooks are off by default", cfg)
        c.check(cfg.get("test_trust_job") is False and cfg.get("solve_budget_reserve_s") == 60 and cfg.get("min_check_s") == 30,
                "config: the test-only settings (skip the job read-back, shorter budget reserve) are ignored without test hooks", cfg)
        # sanitizer つきのビルドでは、試験の側が子のメモリ上限を切っている（RLIMIT_AS が影メモリと両立しない）。
        c.check(cfg.get("solve_budget_s") == 1500 and cfg.get("fast_memory_limit") == (0 if c.sanitizer else "auto"),
                "config: default solve budget is 1500 s (below the GUI's 1800 s) and the memory limit is automatic", cfg)
        c.check(d.ok("solve-budget 900").get("solve_budget_s") == 900 and d.ok("config").get("solve_budget_s") == 900 and d.ok("solve-budget default").get("solve_budget_s") == 1500,
                "solve-budget sets and restores the budget")
        v = d.ok("version")["build"]
        c.check(all(v.get(k) for k in ("version", "git", "source_sha256", "fast_solver", "upstream", "compiler", "platform", "default_solver")), "version reports the build identification", v)
        c.note("build", v)
        d.ok(f"load {snap}")
        if c.linux_native:
            c.solve_write(d, snap, "after bad commands")
        else:
            # wine は Job の設定を読み戻せない。上限が掛かったことを確かめられないので、petad は子を動かさない（ref の結果で続行する）。
            seen = []
            for i in range(3):
                r = c.solve_write(d, snap, f"limits cannot be confirmed {i}", identical=False)
                fc = r.get("fast_check") or {}
                seen.append((fc.get("status"), (fc.get("worker") or {}).get("started"), fc.get("identical"), fc.get("verified")))
            c.check(seen == [("setup_failed", False, False, False), ("setup_failed", False, False, False), ("skipped", False, False, False)],
                    "where the memory limit cannot be confirmed (wine), the fast worker is never started and the check pauses after two failures", seen)
            c.check("did not keep the requested" in (r.get("fast_check") or {}).get("diff", "") or (r.get("fast_check") or {}).get("status") == "skipped", "the reason is reported")
    if c.linux_native:
        env = {**os.environ, **c.env}
        p = subprocess.run([str(c.petad), "--version"], capture_output=True, timeout=60, env=env)
        c.check(p.returncode == 0 and json.loads(p.stdout)["build"]["version"], "--version prints the build and exits 0")
        p = subprocess.run([str(c.petad), "--bogus"], capture_output=True, timeout=60, env=env)
        c.check(p.returncode == 2 and json.loads(p.stdout)["ok"] is False, "unknown arguments exit with code 2")
        p = subprocess.run([str(c.petad), "--fingerprint", str(snap)], capture_output=True, timeout=60, env=env)
        c.check(p.returncode == 0 and json.loads(p.stdout)["file_bytes"] == snap.stat().st_size, "--fingerprint works")
        p = subprocess.run([str(c.petad), "--replay-graph", str(snap)], capture_output=True, timeout=60, env=env)
        c.check(p.returncode == 2 and json.loads(p.stdout)["ok"] is False, "--replay-graph rejects a file that is not a graph dump")
        for args in (["--fast-worker"], ["--fast-worker", "no-such-in", "1", "no-such-out", "1", ""], ["--fast-worker", "a", "b", "c", "d", "e", "f", "g"]):
            p = subprocess.run([str(c.petad)] + args, capture_output=True, timeout=60, env=env, stdin=subprocess.DEVNULL)
            c.check(p.returncode not in (0, None) and p.stdout == b"", f"worker invocation with bad arguments {args[1:3]} exits with an error and prints nothing", (p.returncode, p.stdout[:100]))


def t_protocol(c):
    """既存の GUI が読む応答の項目が残っていること（元の petad の応答と項目名を突き合わせる）。"""
    base = Path(c.baseline) if c.baseline else None
    if not base or not base.exists() or not c.linux_native:
        raise Skip("needs --baseline (the petad from before the isolated check; see the header of this file)")
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    script = ["threads 3", f"load {snaps[0]}", "stats", "solve", "write {out}", f"apply {snaps[1]}", "verify-graph", "check-retro", "solve", "write {out}", "write {same}", "bogus",
              "load /no/such/file.ybb", "solve", "write {out}"]

    def run(exe, tag):
        answers, shas = [], []
        d = Daemon(exe, env={"PETAD_LEDGER_DIR": str(c.run / "ledger" / ("proto-" + tag))}, stderr_path=c.run / "stderr" / f"proto-{tag}.log")
        answers.append(d.ready)
        last = None
        for line in script:
            if "{out}" in line:
                last = c.out("proto-" + tag)
                line = line.replace("{out}", str(last))
            line = line.replace("{same}", str(last))
            r = d.cmd(line, 600)
            answers.append(r)
        d.quit()
        for p in sorted((c.run / "out").glob(f"proto-{tag}-*.ybb")):
            shas.append(sha256(p))
            p.unlink()
        return answers, shas
    old, old_sha = run(base, "old")
    new, new_sha = run(c.petad, "new")
    c.check(old_sha == new_sha and len(old_sha) == 2, "same output bytes as the unmodified petad", (old_sha, new_sha))
    for line, o, n in zip(["(ready)"] + script, old, new):
        missing = sorted(set(o) - set(n))
        c.check(o.get("ok") == n.get("ok") and o.get("cmd") == n.get("cmd") and not missing, f"{line.split()[0]}: same ok/cmd and every old key is still present", f"missing {missing}; old {o.get('ok')} new {n.get('ok')}")
        changed = [k for k in o if k in n and type(o[k]) is not type(n[k]) and not (isinstance(o[k], (int, float)) and isinstance(n[k], (int, float)))]
        c.check(not changed, f"{line.split()[0]}: old keys keep their JSON type", changed)


def t_report(c):
    """集計スクリプト（Fast 移行の判定）: 実績が足りれば eligible。異常・未検証の世代・読めない行・欠けた測定値・決められない label は不適格。"""
    script = Path(__file__).resolve().parents[2] / "scripts" / "fast_migration_report.py"
    import datetime
    start = datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc)
    now = "2026-02-01T00:00:00Z"   # 320 世代（2時間おき）の最後の行は 01-27。そこから 5 日後

    PIDS = {"book1": 101, "book2": 102, "book3": 103}   # label ごとの常駐プロセス（pid）
    def line(i, status="identical", label="book1", fast="aaaa", positions=1000, seq=None, pid=None, source=None, peak=1 << 30, edit=None):
        t = (start + datetime.timedelta(hours=2 * i)).strftime("%Y-%m-%dT%H:%M:%SZ")
        ok = status == "identical"
        x = {"schema": 1, "time_utc": t, "label": label, "fast_solver": fast,
             "daemon": {"pid": PIDS.get(label, 1) if pid is None else pid, "started_utc": "2026-01-01T00:00:00Z", "seq": (i + 1) if seq is None else seq},
             "build": {"version": "v", "git": "g", "git_state": "clean"},
             "snapshot": {"source": source or f"C:/books/{label}/backup/s{i}.ybb", "positions": positions, "edges": 3 * positions,
                          "graph_fingerprint": f"{label}-{i:08x}", "file_fingerprint": f"f{i:08x}"},
             "ref": {"ok": True, "solve_s": 10.0, "output_fingerprint": f"o{i:08x}"},
             "fast": {"status": status, "identical": ok, "verified": status in ("identical", "mismatch"), "total_s": 3.0, "compared_positions": positions if ok else 0,
                      "mismatched_positions": 0, "size_mismatch": False, "output_fingerprint": f"o{i:08x}" if ok else None,
                      "worker": {"solve_s": 2.0, "peak_memory": peak}},
             "memory": {"peak_commit": 5 << 30}, "cumulative": {}}
        if edit:
            edit(x)
        return json.dumps(x)

    def run(name, files, *args, code_only=False):
        d = c.run / "report" / name
        d.mkdir(parents=True)
        for label, lines in files.items():
            (d / f"ledger-{label}.jsonl").write_text("\n".join(lines) + "\n", encoding="utf-8")
        r = subprocess.run([sys.executable, str(script), str(d), "--json", "--now", now] + list(args), capture_output=True, timeout=120)
        return r.returncode, json.loads(r.stdout.decode())

    def group(j, label):
        return [x for x in j["groups"] if x["label"] == label and x.get("current")][0]
    req = ("--require-labels", "book1,book2,book3")
    good = {x: [line(i, label=x, pid=PIDS[x]) for i in range(320)] for x in ("book1", "book2", "book3")}
    code, j = run("good", good, *req)
    c.check(code == 0 and j["overall_eligible"] is True and all(g["eligible"] and g["consecutive_identical_unique_graphs"] == 320 and g["verified_positions"] == 320000
                                                                and g["speedup_median"] == 5.0 for g in j["groups"]), "320 identical generations over 26 days for all three labels: eligible", j["groups"][0])
    code, j = run("missing_label", {"book1": good["book1"], "book2": good["book2"]}, *req)
    c.check(code == 1 and j["overall_eligible"] is False and j["missing_labels"] == ["book3"], "a required label without a ledger: not eligible")
    for status in ("mismatch", "crash", "timeout", "fast_error", "out_of_memory"):
        bad = dict(good)
        bad["book2"] = [line(0, status, "book2", pid=PIDS["book2"])] + [line(i, label="book2", pid=PIDS["book2"]) for i in range(1, 400)]
        code, j = run("old_" + status, bad, *req, "--now", "2026-02-05T00:00:00Z")
        g = group(j, "book2")
        c.check(code == 1 and g["eligible"] is False and g[status] == 1 and g["consecutive_identical"] == 399, f"one {status} long ago still disqualifies that fast solver", g["reasons"])
    for status in ("skipped", "setup_failed", "ref_failed"):
        bad = dict(good)
        bad["book3"] = [line(i, label="book3", pid=PIDS["book3"]) for i in range(300)] + [line(300, status, "book3", pid=PIDS["book3"])] + [line(i, label="book3", pid=PIDS["book3"]) for i in range(301, 400)]
        code, j = run("gap_" + status, bad, *req, "--now", "2026-02-05T00:00:00Z")
        g = group(j, "book3")
        c.check(code == 1 and g["eligible"] is False and g["consecutive_identical"] == 99, f"an unverified generation ({status}) resets the consecutive count", g["reasons"])
    code, j = run("short_period", {"book1": [line(i // 100, label="book1", seq=i + 1, edit=lambda x, i=i: x["snapshot"].update(graph_fingerprint=f"g{i}")) for i in range(400)]})
    c.check(code == 1 and "日" in " ".join(j["groups"][0]["reasons"]), "400 generations within a few hours: the period criterion fails", j["groups"][0]["reasons"])
    code, j = run("repeats", {"book1": [line(i, label="book1", edit=lambda x: x["snapshot"].update(graph_fingerprint="same")) for i in range(400)]}, "--now", "2026-02-05T00:00:00Z")
    c.check(code == 1 and j["groups"][0]["consecutive_identical_unique_graphs"] == 1, "re-solving the same graph does not count as new evidence", j["groups"][0]["reasons"])
    code, j = run("new_fast", {"book1": good["book1"] + [line(321 + i, label="book1", fast="bbbb", pid=9, seq=i + 1) for i in range(5)]})
    cur = [g for g in j["groups"] if g["current"]]
    c.check(code == 1 and len(cur) == 1 and cur[0]["fast_solver"] == "bbbb" and cur[0]["generations"] == 5, "a new fast solver build starts from zero (the old record does not carry over)", cur)
    code, j = run("incomplete", {"book1": [line(i, label="book1") for i in range(319)] + [line(319, label="book1", edit=lambda x: x["fast"].update(compared_positions=999))]})
    c.check(code == 1 and j["groups"][0]["identical_but_incomplete"] == 1, "an identical line that did not compare every position disqualifies", j["groups"][0]["reasons"])

    # ---- ここからは「分からないものを合格にしない」ことの試験。
    one = {"book1": good["book1"]}
    code, j = run("one_good", one, "--require-labels", "book1")
    c.check(code == 0 and j["overall_eligible"] is True, "control: one label with 320 identical generations is eligible")
    # 読めない行（途中で切れた行・JSON でない行・項目の欠けた行）。
    for name, junk in (("torn", '{"schema":1,"time_utc":"2026-01-10T00:00:00Z","label":"book1","fa'), ("garbage", "not json at all"),
                       ("no_status", json.dumps({"schema": 1, "time_utc": "2026-01-10T00:00:00Z", "label": "book1", "fast_solver": "aaaa", "fast": {}, "snapshot": {}})),
                       ("no_time", line(5, label="book1", seq=9001, edit=lambda x: x.pop("time_utc"))),
                       ("no_daemon", line(5, label="book1", edit=lambda x: x.pop("daemon")))):
        lines = good["book1"][:100] + [junk] + good["book1"][100:]
        code, j = run("bad_line_" + name, {"book1": lines}, "--require-labels", "book1")
        g = group(j, "book1")
        c.check(code == 1 and g["eligible"] is False and g["unparsable_lines"] == 1, f"an unreadable line ({name}) in the label's own file: not eligible", g["reasons"])
    # label をパスから決めるとき: 3つの book が1つのファイルに混ざっている。
    mixed = []
    for i in range(320):
        for k, x in enumerate(("book1", "book2", "book3")):
            mixed.append(line(i, label="default", pid=7, seq=3 * i + k + 1, edit=lambda v, x=x, i=i: v["snapshot"].update(source=f"C:/books/{x}/backup/s{i}.ybb", graph_fingerprint=f"{x}-{i}")))
    lfs = ("--label-from-source", r"books/(book[1-3])")
    code, j = run("lfs_good", {"default": mixed}, *req, *lfs)
    c.check(code == 0 and j["overall_eligible"] is True and group(j, "book3")["consecutive_identical_unique_graphs"] == 320, "labels from the snapshot path: three books in one file, all eligible")
    code, j = run("lfs_torn", {"default": mixed[:500] + ['{"schema":1,"time_utc":"2026-01-10T'] + mixed[500:]}, *req, *lfs)
    c.check(code == 1 and j["overall_eligible"] is False and all(group(j, x)["unparsable_lines"] == 1 and not group(j, x)["eligible"] for x in ("book1", "book2", "book3")),
            "labels from the snapshot path: an unreadable line counts against every label in that file (it cannot be attributed)", [group(j, x)["reasons"] for x in ("book1", "book2", "book3")])
    code, j = run("lfs_only_garbage_file", {"default": mixed, "other": ["garbage", "more garbage"]}, *req, *lfs)
    c.check(code == 1 and j["overall_eligible"] is False and j["unattributed_unparsable_lines"] == 2 and j["blockers"],
            "labels from the snapshot path: a file with only unreadable lines blocks the overall verdict", j["blockers"])
    stray = mixed + [line(400, "mismatch", label="default", pid=7, seq=961, source="C:/somewhere/else/s.ybb")]
    code, j = run("lfs_unmatched_mismatch", {"default": stray}, *req, *lfs)
    c.check(code == 1 and j["overall_eligible"] is False and any("当たらない" in b for b in j["blockers"]),
            "labels from the snapshot path: a mismatch on a path the pattern does not match is not hidden", j["blockers"])
    code, j = run("lfs_ambiguous", {"default": mixed + [line(400, label="default", pid=7, seq=961, source="C:/books/book1/copy_of_books/book2/s.ybb")]}, *req, *lfs)
    c.check(code == 1 and any("複数" in b for b in j["blockers"]), "labels from the snapshot path: a path matching two different labels blocks the verdict", j["blockers"])
    code, j = run("lfs_stray_label", {"default": mixed}, *req, "--label-from-source", r"books/(book)\d")
    c.check(code == 1 and j["overall_eligible"] is False, "labels from the snapshot path: a pattern that yields labels outside --require-labels is not accepted", j["blockers"])
    # 既定の label の決め方で、行の label とファイル名が合わない。
    code, j = run("label_differs", {"book1": good["book1"][:319] + [line(319, "mismatch", label="book2")]}, "--require-labels", "book1")
    c.check(code == 1 and group(j, "book1")["unparsable_lines"] == 1, "a line whose label differs from its file name is not silently dropped", group(j, "book1")["reasons"])
    # メモリの上限を指定したとき。
    code, j = run("mem_ok", one, "--require-labels", "book1", "--max-fast-memory-gb", "2")
    c.check(code == 0, "memory limit given and every line measured below it: eligible")
    code, j = run("mem_over", {"book1": good["book1"][:319] + [line(319, label="book1", peak=3 << 30)]}, "--require-labels", "book1", "--max-fast-memory-gb", "2")
    c.check(code == 1 and "超える" in " ".join(group(j, "book1")["reasons"]), "memory limit given and one line above it: not eligible", group(j, "book1")["reasons"])
    for name, edit in (("missing", lambda x: x["fast"]["worker"].pop("peak_memory")), ("zero", lambda x: x["fast"]["worker"].update(peak_memory=0)),
                       ("null", lambda x: x["fast"]["worker"].update(peak_memory=None)), ("no_worker", lambda x: x["fast"].pop("worker")),
                       ("text", lambda x: x["fast"]["worker"].update(peak_memory="1073741824"))):
        code, j = run("mem_all_" + name, {"book1": [line(i, label="book1", edit=edit) for i in range(320)]}, "--require-labels", "book1", "--max-fast-memory-gb", "2")
        g = group(j, "book1")
        c.check(code == 1 and g["consecutive_identical_without_memory_measurement"] == 320, f"memory limit given but no measurement on any line ({name}): not eligible", g["reasons"])
        code2, _ = run("mem_all_" + name + "_nolimit", {"book1": [line(i, label="book1", edit=edit) for i in range(320)]}, "--require-labels", "book1")
        c.check(code2 == 0, f"control: the same ledger without a memory limit is eligible ({name})")
    code, j = run("mem_one_missing", {"book1": good["book1"][:200] + [line(200, label="book1", edit=lambda x: x["fast"]["worker"].pop("peak_memory"))] + good["book1"][201:]},
                  "--require-labels", "book1", "--max-fast-memory-gb", "2")
    c.check(code == 1 and group(j, "book1")["consecutive_identical_without_memory_measurement"] == 1, "memory limit given and one line without a measurement: not eligible")
    # 「一致」と書いてあるが、中身が一致の記録になっていない行。
    for name, edit in (("flag_false", lambda x: x["fast"].update(identical=False)), ("verified_false", lambda x: x["fast"].update(verified=False)),
                       ("mismatched_1", lambda x: x["fast"].update(mismatched_positions=1)), ("size_mismatch", lambda x: x["fast"].update(size_mismatch=True)),
                       ("positions_text", lambda x: (x["snapshot"].update(positions="1000"), x["fast"].update(compared_positions="1000"))),
                       ("positions_zero", lambda x: (x["snapshot"].update(positions=0), x["fast"].update(compared_positions=0))),
                       ("no_positions", lambda x: (x["snapshot"].pop("positions"), x["fast"].pop("compared_positions"))),
                       ("ref_not_ok", lambda x: x["ref"].update(ok=False)), ("fingerprint_differs", lambda x: x["fast"].update(output_fingerprint="other")),
                       ("no_fingerprint", lambda x: (x["ref"].pop("output_fingerprint"), x["fast"].pop("output_fingerprint"))),
                       ("no_graph_fingerprint", lambda x: x["snapshot"].pop("graph_fingerprint")), ("by_field", lambda x: x["fast"].update(mismatch_by_field={"selected": 1}))):
        code, j = run("inconsistent_" + name, {"book1": good["book1"][:10] + [line(10, label="book1", edit=edit)] + good["book1"][11:]}, "--require-labels", "book1")
        g = group(j, "book1")
        c.check(code == 1 and g["identical_but_incomplete"] == 1 and g["consecutive_identical"] == 309, f"an 'identical' line that is not a complete identical record ({name}): not eligible", g["reasons"])
    code, j = run("unknown_status", {"book1": good["book1"][:10] + [line(10, "mystery", label="book1")] + good["book1"][11:]}, "--require-labels", "book1")
    c.check(code == 1 and group(j, "book1").get("unknown_status") == 1, "an unknown status is not treated as success")
    # 記録の抜け: 通し番号が飛んでいる（その世代の結果は分からない）。
    code, j = run("seq_gap", {"book1": good["book1"][:300] + good["book1"][301:] + [line(i, label="book1") for i in range(320, 400)]}, "--require-labels", "book1", "--now", "2026-02-05T00:00:00Z")
    g = group(j, "book1")
    c.check(code == 1 and g["missing_sequence_numbers"] == 1 and g["consecutive_identical"] == 99, "a missing sequence number (a solve that left no record) resets the consecutive count", g["reasons"])
    code, j = run("seq_gap_old", {"book1": good["book1"][:10] + good["book1"][11:] + [line(i, label="book1") for i in range(320, 400)]}, "--require-labels", "book1", "--now", "2026-02-05T00:00:00Z")
    c.check(code == 0 and group(j, "book1")["consecutive_identical"] == 389, "control: a gap long ago leaves 389 consecutive generations after it, which is enough")
    # 累積欄のほうが異常を多く数えている（行が消えた・書けなかった）。
    code, j = run("cumulative_more", {"book1": good["book1"][:319] + [line(319, label="book1", edit=lambda x: x.update(cumulative={"mismatch": 1, "timeout": 0}))]}, "--require-labels", "book1")
    g = group(j, "book1")
    c.check(code == 1 and g["fast_faults_only_in_cumulative"] == {"mismatch": 1}, "a mismatch that only the cumulative counters remember still disqualifies", g["reasons"])
    # 古い記録・未来の記録。
    code, j = run("stale", one, "--require-labels", "book1", "--now", "2026-03-15T00:00:00Z")
    c.check(code == 1 and "古い" in " ".join(group(j, "book1")["reasons"]), "the last record is weeks old: not eligible", group(j, "book1")["reasons"])
    code, j = run("future", one, "--require-labels", "book1", "--now", "2026-01-20T00:00:00Z")
    c.check(code == 1 and "未来" in " ".join(group(j, "book1")["reasons"]), "the last record is in the future: not eligible", group(j, "book1")["reasons"])
    # 同じフォルダの写しを重ねて渡しても、実績は増えない。
    d = c.run / "report" / "dup"
    d.mkdir(parents=True)
    half = good["book1"][:160]
    (d / "ledger-book1.jsonl").write_text("\n".join(half) + "\n", encoding="utf-8")
    (d / "ledger-book1.20260101T000000Z.jsonl").write_text("\n".join(half) + "\n", encoding="utf-8")
    r = subprocess.run([sys.executable, str(script), str(d), "--json", "--now", "2026-01-15T00:00:00Z", "--require-labels", "book1"], capture_output=True, timeout=120)
    j = json.loads(r.stdout.decode())
    c.check(r.returncode == 1 and group(j, "book1")["generations"] == 160 and j["duplicate_lines_ignored"] == 160, "the same lines read twice are counted once", group(j, "book1")["reasons"])
    r = subprocess.run([sys.executable, str(script), str(c.run / "report" / "nothing-here"), "--json"], capture_output=True, timeout=120)
    c.check(r.returncode == 2, "no ledger files: exit code 2")


def t_hardening(c):
    """公開前の修正の回帰: 記録の準備の例外、設定値の検査（inf・nan・余分な文字・環境変数）、手数の申告が大きすぎる snapshot。"""
    snaps = c.gen(f"mem-{c.positions}", positions=c.positions, generations=2, add=300, delete=300, modify=300, depth=1, cycles=10, seed=21)
    good = snaps[0]

    # ---- 記録の準備が例外を投げても、solve は成功のまま（常駐は落ちない）。記録できなかった世代の件数は、後で引き継いだ累積に足される。
    led = c.run / "ledger" / "hardening-shared"
    with c.session("hardening", ledger=led, env={"PETAD_ENABLE_TEST_HOOKS": "1"}) as d:
        d.ok(f"load {good}")
        for i in range(2):
            fc = d.ok("solve")["fast_check"]
        c.check(fc["ledger"]["ok"] is True and fc["cumulative"]["generations"] == 2, "ledger works before the fault", fc["ledger"])
    with c.session("hardening", ledger=led, env={"PETAD_ENABLE_TEST_HOOKS": "1"}) as d:
        d.ok(f"load {good}")
        d.ok("test-ledger-fault on")
        r = d.cmd("solve")
        fc = r.get("fast_check") or {}
        c.check(r.get("ok") is True and fc.get("status") == "identical" and fc.get("identical") is True and (fc.get("ledger") or {}).get("ok") is False
                and "injected ledger failure" in (fc.get("ledger") or {}).get("error", ""),
                "an exception while preparing the ledger leaves solve ok:true with ledger.ok:false", json.dumps(fc)[:400])
        c.check(d.alive() and fc.get("cumulative", {}).get("generations") == 1 and fc.get("session", {}).get("generations") == 1,
                "the daemon is alive and counted the unrecorded generation in memory", fc.get("cumulative"))
        out = c.out("hardening")
        d.ok(f"write {out}")
        c.check(sha256(out) == c.oracle_sha(good), "the ref result is still written correctly after the ledger exception")
        out.unlink()
        d.ok("test-ledger-fault off")
        fc = d.ok("solve")["fast_check"]
        cum = fc["cumulative"]
        c.check(fc["ledger"]["ok"] is True and cum["generations"] == 4 and cum["identical_generations"] == 4 and cum["consecutive_identical"] == 4 and fc["session"]["generations"] == 2,
                "a late resume adds the generations counted before the ledger became available (2 on file + 1 unrecorded + 1)", cum)
        c.check("added" in d.ok("config")["ledger"].get("note", ""), "config notes that unrecorded generations were added", d.ok("config")["ledger"])
        lines = c.ledger_lines(d)
        c.check(len(lines) == 3 and lines[-1]["cumulative"]["generations"] == 4, "the ledger line carries the merged cumulative counters", len(lines))

    # ---- 設定の命令: 数でないもの・inf・nan・あふれ・余分な文字は拒否し、設定を変えない。応答は必ず JSON。
    with c.session("hardening-cmd") as d:
        before = d.ok("config")
        bad = ["fast-timeout inf", "fast-timeout nan", "fast-timeout infinity", "fast-timeout 1e999", "fast-timeout 5x", "fast-timeout 0x10", "fast-timeout 1 2",
               "fast-timeout -0", "fast-timeout +5", "fast-timeout 1e", "fast-timeout .", "fast-timeout 2000000000",
               "solve-budget inf", "solve-budget -inf", "solve-budget nan", "solve-budget nan(1)", "solve-budget 1e999", "solve-budget 1e100", "solve-budget 10s", "solve-budget 10 20",
               "fast-memory-limit inf", "fast-memory-limit nan", "fast-memory-limit 1e999", "fast-memory-limit 12abc", "fast-memory-limit 0.5", "fast-memory-limit 1e3",
               "fast-memory-limit -1", "fast-memory-limit 99999999999999999999", "fast-memory-limit AUTO", "fast-memory-limit"]
        for cmd in bad:
            r = d.cmd(cmd)
            c.check(r.get("ok") is False and isinstance(r.get("error"), str), f"setting {cmd!r} is rejected", r)
        after = d.ok("config")
        keys = ("fast_timeout_s", "fast_memory_limit", "solve_budget_s")
        c.check(all(after.get(k) == before.get(k) for k in keys) and after.get("fast_memory_limit") == before.get("fast_memory_limit"),
                "rejected settings change nothing", {k: after.get(k) for k in keys})
        c.check(d.ok("fast-timeout 2.5").get("fast_timeout_s") == 2.5 and d.ok("fast-timeout 1e2").get("fast_timeout_s") == 100 and d.ok("fast-timeout 0").get("fast_timeout_s") == 0,
                "fast-timeout accepts plain decimals and a small exponent")
        c.check(d.ok("solve-budget 900 ").get("solve_budget_s") == 900 and d.ok("solve-budget default").get("solve_budget_s") == 1500, "solve-budget accepts a number with trailing blanks")
        c.check(d.ok("fast-memory-limit 256").get("fast_memory_limit") == 256 << 20 and d.ok("config").get("fast_memory_limit") == 256 << 20
                and d.ok("fast-memory-limit auto").get("fast_memory_limit") == "auto", "fast-memory-limit accepts whole megabytes and auto")
        c.check(d.ok("config").get("warnings") == [] and "config_warnings" not in d.ready, "no configuration warnings without bad environment values", d.ready)

    # ---- 環境変数: auto は自動。読めない値は既定値（メモリ上限は自動）のままにして警告を出す。「上限なし」にはならない。
    with c.session("hardening-env-auto", env={"PETAD_FAST_MEM_LIMIT_MB": "auto"}) as d:
        cfg = d.ok("config")
        c.check(cfg.get("fast_memory_limit") == "auto" and cfg.get("warnings") == [] and "config_warnings" not in d.ready, "PETAD_FAST_MEM_LIMIT_MB=auto means the automatic limit", cfg.get("fast_memory_limit"))
        if c.memory_limit:
            d.ok(f"load {good}")
            fc = d.ok("solve")["fast_check"]
            c.check(fc["identical"] is True and fc["memory_limit"] > 0 and fc["worker"]["memory_limited"] is c.linux_native, "with auto the worker runs under a memory limit", fc.get("memory_limit"))
    with c.session("hardening-env-num", env={"PETAD_FAST_MEM_LIMIT_MB": "300", "PETAD_FAST_TIMEOUT_S": "7.5", "PETAD_SOLVE_BUDGET_S": "1e3"}) as d:
        cfg = d.ok("config")
        c.check(cfg.get("fast_memory_limit") == 300 << 20 and cfg.get("fast_timeout_s") == 7.5 and cfg.get("solve_budget_s") == 1000 and cfg.get("warnings") == [],
                "valid environment values are used", {k: cfg.get(k) for k in ("fast_memory_limit", "fast_timeout_s", "solve_budget_s", "warnings")})
    for value in ("inf", "nan", "1e999", "12abc", "-5", "0.5", "0x100", " ", "none", "99999999999999999999"):
        env = {"PETAD_FAST_MEM_LIMIT_MB": value, "PETAD_FAST_TIMEOUT_S": value, "PETAD_SOLVE_BUDGET_S": value if value != "0.5" else "abc",
               "PETAD_FAST_BREAKER": value, "PETAD_MAX_GRAPH_DUMPS": value, "PETAD_AUDIT_EVERY": value}
        with c.session("hardening-env-bad", env=env) as d:
            cfg = d.ok("config")
            warned = cfg.get("warnings") or []
            c.check(cfg.get("fast_memory_limit") == "auto" and any("PETAD_FAST_MEM_LIMIT_MB" in w for w in warned),
                    f"PETAD_FAST_MEM_LIMIT_MB={value!r} keeps the automatic limit (never 'no limit') and is reported", (cfg.get("fast_memory_limit"), warned))
            c.check(cfg.get("solve_budget_s") == 1500 and cfg.get("breaker_threshold") == 2 and cfg.get("max_graph_dumps") == 2 and cfg.get("audit_every") == 0
                    and (cfg.get("fast_timeout_s") == (0.5 if value == "0.5" else 0)),
                    f"other settings given {value!r} keep their defaults", {k: cfg.get(k) for k in ("solve_budget_s", "breaker_threshold", "max_graph_dumps", "audit_every", "fast_timeout_s")})
            c.check(d.ready.get("ok") is True and len(d.ready.get("config_warnings") or []) == len(warned) >= 5, "the ready line carries the same warnings", d.ready)
            if c.memory_limit and value == "inf":
                d.ok(f"load {good}")
                fc = d.ok("solve")["fast_check"]
                c.check(fc["identical"] is True and fc["memory_limit"] > 0, "after an invalid environment value the worker still runs under the automatic memory limit", fc.get("memory_limit"))

    # ---- 手数の申告が大きすぎる snapshot: 小さなファイルで数 GB の確保を頼む形。確保の前に拒否する。
    data = bytearray(good.read_bytes())
    magic, n, flags = HEADER.unpack_from(data, 0)
    ms = 6 if flags & 1 else 4
    base = HEADER.size + n * INDEX.size
    for i in range(n):
        packed, off, ply, cnt = INDEX.unpack_from(data, HEADER.size + i * INDEX.size)
        INDEX.pack_into(data, HEADER.size + i * INDEX.size, packed, 0, ply, 0xffff)   # どの局面も、同じ場所の 65535 手を指す
    if len(data) < base + 0xffff * ms:
        data += bytes(base + 0xffff * ms - len(data))
    crafted = c.run / "out" / "huge-move-count.ybb"
    crafted.write_bytes(data)
    c.note("crafted_file_bytes", len(data))
    c.note("crafted_declared_moves", n * 0xffff)
    with c.session("hardening-moves") as d:
        for op in ("load", "apply"):
            if op == "apply":
                d.ok(f"load {good}")
            t = time.time()
            r = d.cmd(f"{op} {crafted}", 300)
            c.check(r.get("ok") is False and "the records declare more than" in r.get("error", ""), f"{op}: a snapshot declaring {n * 0xffff} moves in {len(data)} bytes is rejected", r)
            c.check(time.time() - t < 60, f"{op}: the rejection is quick", f"{time.time() - t:.1f}s")
            c.check(d.cmd("solve").get("ok") is False, f"{op}: solve is refused after the rejected snapshot")
        if c.linux_native and not c.sanitizer:
            peak = d.ok("stats").get("peak_working_set", 0)
            c.check(0 < peak < 1 << 30, "no huge allocation was made for the declared move count", f"peak working set {peak >> 20} MB for {n * 0xffff * 4 >> 20} MB of declared moves")
        d.ok(f"load {good}")
        c.solve_write(d, good, "after the crafted snapshot")


TESTS = [("report", t_report), ("modes", t_modes), ("chain", t_chain), ("stale", t_stale), ("ref_failure", t_ref_failure), ("faults", t_faults), ("budget", t_budget), ("breaker", t_breaker),
         ("ledger", t_ledger), ("ledger_off", t_ledger_off), ("corrupt", t_corrupt), ("disk_full", t_disk_full),
         ("kill_write", t_kill_write), ("kill_solve", t_kill_solve), ("two_daemons", t_two_daemons), ("commands", t_commands), ("protocol", t_protocol),
         ("hardening", t_hardening), ("memory", t_memory)]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin")
    ap.add_argument("--work")
    ap.add_argument("--variant", default="release", choices=["release", "asan", "tsan", "mingw"])
    ap.add_argument("--only", default="")
    ap.add_argument("--skip", default="")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--chain", type=int, default=0)
    ap.add_argument("--baseline", default="", help="unmodified petad (Linux build) for the protocol comparison")
    ap.add_argument("--wineprefix", default="")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    if a.list:
        for name, fn in TESTS:
            print(f"{name:12} {fn.__doc__.strip().splitlines()[0]}")
        return 0
    if not a.bin or not a.work:
        ap.print_usage()
        return 2
    c = Ctx(a)
    c.baseline = a.baseline
    only = [x for x in a.only.split(",") if x]
    skip = [x for x in a.skip.split(",") if x]
    unknown = [x for x in only + skip if x not in dict(TESTS)]
    if unknown:
        print("unknown test: " + ", ".join(unknown))
        return 2
    summary = []
    for name, fn in TESTS:
        if (only and name not in only) or name in skip:
            summary.append((name, "NOT RUN", "not selected", 0, 0))
            continue
        c.test = name
        before = len(c.results)
        t = time.time()
        print(f"[{name}] {fn.__doc__.strip().splitlines()[0]}", flush=True)
        status, why = "PASS", ""
        try:
            fn(c)
        except Skip as e:
            status, why = "SKIPPED", str(e)
        except Exception as e:  # noqa: BLE001
            c.check(False, "test ran to the end", f"{type(e).__name__}: {e}\n{traceback.format_exc()[-1500:]}")
        mine = c.results[before:]
        failed = [r for r in mine if not r["ok"]]
        if failed:
            status = "FAIL"
        elif status == "PASS" and not mine:
            status, why = "SKIPPED", "no checks ran"
        summary.append((name, status, why, len(mine), len(failed)))
        print(f"  -> {status} ({len(mine) - len(failed)}/{len(mine)} checks, {time.time() - t:.1f}s) {why}", flush=True)
    print("\n== summary (" + a.variant + ") ==")
    for name, status, why, n, f in summary:
        print(f"{name:12} {status:8} checks {n - f}/{n} {why}")
    failed = sum(1 for s in summary if s[1] == "FAIL")
    result = {"variant": a.variant, "petad": str(c.petad), "petad_sha256": sha256(c.petad), "quick": c.quick, "positions": c.positions, "chain": c.chain,
              "summary": [dict(test=s[0], status=s[1], note=s[2], checks=s[3], failed=s[4]) for s in summary],
              "failed_checks": [r for r in c.results if not r["ok"]], "info": c.info}
    (c.run / "results.json").write_text(json.dumps(result, indent=1, ensure_ascii=False), encoding="utf-8")
    print(f"results: {c.run / 'results.json'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
