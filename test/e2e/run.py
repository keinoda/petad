"""petad の e2e 回帰試験。小さな定跡（fixtures/*.txt）を petad に通し、出力を oracle と比べる。数十秒で終わる。
本番の全量検証（scripts/validate_full.py。1時間ほど）の前に、手元で壊れていないことを確かめるためのもの。
全量検証の代わりにはならない（局面は数千で、実際の採掘データではない）。

  python test/e2e/run.py --petad PETAD.exe [--oracle YO-MATERIAL.exe] [--wine 起動用スクリプト]

比べる相手:
  --oracle なし  expected.json に記録した oracle の出力の SHA-256（入力の SHA-256 ごと）
  --oracle あり  その場で oracle（makebook peta_shock）を動かした出力。expected.json の記録と違えば最後に注意を出す
                 （petad の失敗にはしない。記録は Linux でビルドした oracle のものなので、本番機の oracle が
                 基準になる。出力の同点の手の並びは std::sort の実装で決まるので、標準ライブラリが違えば変わり得る）
  --update       --oracle の結果で expected.json を書き直す（fixture や試験の中身を変えたとき）

確かめること:
  1. ybb.py の局面の符号化が、やねうら王の sfen_pack と同じ結果になること（fixture の ybb_sha256）。
  2. fixtures/small.txt の組ごとに、a を load → 4つの方式（ref / safe / fast / checked）で solve して write、
     b を apply（応答の added などが想定どおりか）→ verify-graph → write、a へ戻す apply → write。
     incremental でも a → b → a を解き、毎回 Ref の全出力配列と oracle の出力ファイルに照らす。
  3. 生成した定跡（循環・連続王手・合流・飽和する局面を含む）で同じことをする。差分は tools/make_variant.py で作る
     （削除と変更あり）。加えて、追加だけの差分を2回続ける経路（本番と同じ向き）、1手6バイトの入力、
     出力を入力に戻した場合。
  4. 失敗の経路: 壊れた入力や順序の違う命令を拒否すること、拒否のあとも state が変わらず、前の世代の出力を
     書き出さないこと、既にあるファイルへ write しないこと、.tmp を残さないこと。

Linux では、Linux 用にビルドした petad と oracle（test/linux/build_linux.sh）をそのまま渡せる。Windows 用の exe を
Linux で試すときは wine で動かす（--wine に、引数の exe を wine で起動するスクリプトを渡す。作り方は setup_linux.sh）。
作業フォルダー（--work。既定は build/e2e）の下に一時フォルダーを作り、成功したら消す。
--only が1つの試験にも当たらなければ失敗（終了コード 2）にする。
"""
import argparse
import os
import tempfile
import hashlib
import json
import shlex
import shutil
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(HERE))
import ybb  # noqa: E402

EXPECTED = HERE / "expected.json"
LOW = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)  # Windows では採掘の邪魔をしない優先度で動かす
MODES = ("ref", "safe", "fast", "checked")


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Petad:
    """petad を1つ起動し、命令を1行送って応答の JSON を1つ受け取る。"""

    def __init__(self, tester):
        self.tester = tester
        env = dict(os.environ, PETAD_LEDGER_DIR=str(tester.work / "ledger"), PETAD_LABEL="e2e")
        if tester.args.wine:
            env["PETAD_LEDGER_DIR"] = tester.pp(tester.work / "ledger")
        self.p = subprocess.Popen(tester.launch, stdin=subprocess.PIPE, stdout=subprocess.PIPE, creationflags=LOW, env=env)
        self.ready = self._read()
        self.default_solver = self.ready.get("solver", "ref")

    def _read(self):
        timer = threading.Timer(self.tester.args.timeout, self.p.kill)
        timer.start()
        try:
            line = self.p.stdout.readline()
        finally:
            timer.cancel()
        if not line.strip():
            return {"ok": False, "error": f"応答が無い（petad が終了した。終了コード {self.p.poll()}）"}
        try:
            return json.loads(line.decode("utf-8", "replace"))
        except ValueError:
            # ok を None にして、成功の確認（ok）でも拒否の確認（refused）でも失敗になるようにする。
            return {"ok": None, "error": "JSON として読めない応答: " + line.decode("utf-8", "replace").strip()[:300]}

    def cmd(self, text):
        try:
            self.p.stdin.write((text + "\n").encode("utf-8"))
            self.p.stdin.flush()
        except OSError:
            return {"ok": False, "error": "petad へ書けない（終了している）"}
        r = self._read()
        self.tester.trace.append((text, r))
        return r

    def close(self):
        try:
            self.p.stdin.write(b"quit\n")
            self.p.stdin.close()
        except OSError:
            pass
        try:
            self.p.wait(60)
        except subprocess.TimeoutExpired:
            self.p.kill()
        return self.p.returncode


class Tester:
    def __init__(self, args):
        self.args = args
        parent = (args.work or REPO / "build" / "e2e").resolve()
        parent.mkdir(parents=True, exist_ok=True)
        self.work = Path(tempfile.mkdtemp(prefix="run-", dir=parent))
        # --wine はスクリプトのパス（空白があってもよい）。ファイルでなければ「命令 引数...」として分ける。
        wine = [] if not args.wine else [args.wine] if Path(args.wine).is_file() else shlex.split(args.wine)
        self.launch = wine + [str(args.petad.resolve())]
        self.table = json.loads(EXPECTED.read_text(encoding="utf-8")) if EXPECTED.exists() else {"entries": {}}
        self.entries = {}       # 今回使った入力の SHA-256 → {name, positions, output}
        self.oracle_out = {}    # 入力の SHA-256 → oracle の出力（--oracle のとき）
        self.verified = {}      # 入力の SHA-256 → oracle と一致した petad の出力
        self.trace = []         # 直近の命令と応答（失敗の報告用）
        self.checks = 0
        self.failures = []
        self.selected = 0  # --only に当たった試験の数
        self.notes = []         # 失敗ではないが知らせること
        self.group = ""
        self.serial = 0

    # ---------------------------------------------------------------- 記録

    def begin(self, group):
        self.group = group
        self.group_checks, self.group_failures = self.checks, len(self.failures)

    def end(self):
        bad = len(self.failures) - self.group_failures
        print(f"{'NG' if bad else 'ok'}  {self.group}（{self.checks - self.group_checks} 項目{'、失敗 ' + str(bad) if bad else ''}）", flush=True)

    def check(self, ok, what, detail=""):
        self.checks += 1
        if not ok:
            self.failures.append(f"{self.group}: {what}")
            print(f"  NG  {self.group}: {what}" + (f"\n      {detail}" if detail else ""), flush=True)
        return bool(ok)

    def ok(self, r, what):
        return self.check(r.get("ok") is True, what, json.dumps(r, ensure_ascii=False)[:600])

    def refused(self, r, what, message):
        """命令が拒否され、エラー文に message が入っていること。"""
        return self.check(r.get("ok") is False and message in str(r.get("error", "")), f"{what} を拒否する（{message}）", json.dumps(r, ensure_ascii=False)[:600])

    # ---------------------------------------------------------------- ファイル

    def file(self, name, data):
        self.serial += 1
        path = self.work / f"{self.serial:03d}-{name}.ybb"
        path.write_bytes(data)
        return path

    def pp(self, path):
        """petad へ渡すパス。wine では Z: ドライブ経由にする。"""
        return "Z:" + str(path).replace("/", "\\") if self.args.wine else str(path)

    def variant(self, source, *options):
        """tools/make_variant.py で、局面を削ったり変えたりした snapshot を作る。"""
        self.serial += 1
        target = self.work / f"{self.serial:03d}-variant.ybb"
        r = subprocess.run([sys.executable, str(REPO / "tools" / "make_variant.py"), str(source), str(target)] + [str(o) for o in options],
                           capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError("make_variant.py が失敗した: " + r.stderr[-500:])
        return target.read_bytes()

    # ---------------------------------------------------------------- oracle

    def expected(self, name, data):
        """入力 data に対する oracle の出力の SHA-256。分からなければ None（失敗として記録する）。"""
        key = sha(data)
        if key in self.entries:
            return self.entries[key]["output"]
        known = self.table["entries"].get(key)
        output = None
        if self.args.oracle:
            source = self.file("oracle-in", data)
            target = source.with_name(source.stem + "-out.ybb")
            commands = (f"usi\nsetoption name BookDir value {self.work.as_posix()}\n"
                        "setoption name BookFile value no_book\nsetoption name FlippedBook value true\n"
                        "setoption name USI_Hash value 1\nsetoption name Threads value 1\n"
                        f"makebook peta_shock {source.name} {target.name} threads {self.args.threads}\nquit\n")
            r = subprocess.run([str(self.args.oracle.resolve())], cwd=self.work, input=commands.encode(), stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, creationflags=LOW)
            if not target.exists():
                self.check(False, f"{name}: oracle が出力を作らなかった", r.stdout.decode("utf-8", "replace")[-600:])
            else:
                self.oracle_out[key] = target.read_bytes()
                output = sha(self.oracle_out[key])
                if known and known["output"] != output and not self.args.update:
                    self.notes.append(f"{name}: oracle の出力が expected.json の記録と違う（記録 {known['output'][:16]}… / 今回 {output[:16]}…）")
                if not self.args.keep:
                    source.unlink()
                    target.unlink()
        elif known:
            output = known["output"]
        else:
            self.check(False, f"{name}: expected.json に記録が無い（--oracle を付けて確かめること）")
        self.entries[key] = {"name": name, "positions": struct.unpack_from("<Q", data, 16)[0] if len(data) >= 24 else 0, "output": output}
        return output

    def write(self, d, name, what, data):
        """write させ、出力が data に対する oracle の出力と一致するかを確かめる。"""
        self.serial += 1
        path = self.work / f"{self.serial:03d}-out.ybb"
        r = d.cmd("write " + self.pp(path))
        if not self.ok(r, f"{name}: write（{what}）"):
            return
        self.check(r.get("source") == d.source, f"{name}: write の source が今の snapshot（{what}）", f"{r.get('source')} / {d.source}")
        want = self.expected(name, data)
        got = path.read_bytes() if path.exists() else b""
        if want is not None:
            detail = f"oracle {want} / petad {sha(got)}"
            if sha(data) in self.oracle_out:
                detail += "\n      " + ybb.describe_difference(self.oracle_out[sha(data)], got)
            if self.check(sha(got) == want, f"{name}: 出力が oracle と一致（{what}）", detail):
                self.verified[sha(data)] = got
        self.check(not Path(str(path) + ".tmp").exists(), f"{name}: .tmp が残っていない（{what}）")
        if not self.args.keep and path.exists():
            path.unlink()

    # ---------------------------------------------------------------- 手順

    def load(self, d, name, path, data):
        r = d.cmd("load " + self.pp(path))
        d.source = self.pp(path)
        if self.ok(r, f"{name}: load"):
            self.check(r.get("positions") == struct.unpack_from("<Q", data, 16)[0], f"{name}: load の局面数", str(r.get("positions")))
        return r

    def solve(self, d, name, mode, what):
        """方式を指定して解く。fast・safe・incremental は ref とも突き合わせる（solve-compare）。"""
        self.ok(d.cmd("solver " + mode), f"{name}: solver {mode}")
        r = d.cmd("solve" if mode in ("ref", "checked") else "solve-compare")
        if not self.ok(r, f"{name}: solve {mode}（{what}）"):
            return r
        self.check(r.get("solver") == mode and r.get("source") == d.source, f"{name}: solve の solver と source（{mode}、{what}）", json.dumps(r)[:300])
        if mode == "checked":
            self.check(r.get("fast_check", {}).get("identical") is True, f"{name}: checked で fast が ref と一致（{what}）", json.dumps(r.get("fast_check"))[:600])
        if mode in ("fast", "safe", "incremental"):
            self.check(r.get("compared_with_ref") is True, f"{name}: {mode} を ref と突き合わせた（{what}）")
        return r

    def apply(self, d, name, path, what, expect=None):
        r = d.cmd("apply " + self.pp(path))
        if not self.ok(r, f"{name}: apply（{what}）"):
            return r
        d.source = self.pp(path)
        for key, value in (expect or {}).items():
            self.check(r.get(key) == value, f"{name}: apply（{what}）の {key} が {value}", f"応答は {r.get(key)}")
        self.ok(d.cmd("verify-graph"), f"{name}: verify-graph（{what}）")
        self.ok(d.cmd("check-retro"), f"{name}: check-retro（{what}）")
        return r

    def pair(self, d, name, a, b, expect):
        """a を load して全方式で確かめ、b を apply、a へ戻す。"""
        fa, fb = self.file("a", a), self.file("b", b)
        self.ok(d.cmd(f"threads {self.args.threads}"), f"{name}: threads")
        self.load(d, name, fa, a)
        self.ok(d.cmd("check-retro"), f"{name}: check-retro（a）")
        stats = None
        for mode in MODES:
            r = self.solve(d, name, mode, "a")
            keys = ("restricted_positions", "core_states", "propagated_edges", "local_calls", "local_edges", "finite_depth_nodes", "saturated_nodes")
            if r.get("ok"):
                now = [r.get(k) for k in keys]
                self.check(stats is None or now == stats, f"{name}: solve の統計が方式によらず同じ（{mode}）", f"{stats} / {now}")
                stats = now
            self.write(d, name, f"a、{mode}", a)
        self.apply(d, name, fb, "a→b", expect)
        self.solve(d, name, "fast", "a→b")
        self.write(d, name, "a→b、fast", b)
        back = {"added": expect["deleted"], "deleted": expect["added"], "modified": expect["modified"]} if {"added", "deleted", "modified"} <= set(expect) else None
        self.apply(d, name, fa, "b→a", back)
        self.solve(d, name, "ref", "b→a")
        self.write(d, name, "b→a、ref", a)

        first = self.solve(d, name, "incremental", "初回")
        self.check(first.get("incremental", {}).get("reused_positions") == 0, f"{name}: 初回は全量")
        for path, data, step in ((fb, b, "a→b"), (fa, a, "b→a")):
            self.apply(d, name, path, step)
            self.refused(d.cmd("write " + self.pp(self.work / "stale.ybb")), "前の解の書き出し", "write requires solve")
            r = self.solve(d, name, "incremental", step)
            stats = r.get("incremental", {})
            counts = [stats.get(k, -1) for k in ("affected_positions", "boundary_positions", "reused_positions")]
            self.check(min(counts) >= 0 and sum(counts) == r.get("positions"), f"{name}: 再計算と再利用の合計", str(stats))
            if name == "no-change":
                self.check(counts == [0, 0, 2], "変化のない非循環部分をすべて再利用", str(stats))
            if name == "depth-change" and step == "a→b":
                self.check(counts == [3, 0, 0], "値が同じでも孫を追加したら祖先の深さも更新", str(stats))
            self.write(d, name, step + "、incremental", data)

    def single(self, d, name, data):
        """起動時の既定の方式と1スレッドで、load → solve → write。そのあと fast でも。"""
        path = self.file("single", data)
        self.ok(d.cmd("threads 1"), f"{name}: threads 1")
        self.ok(d.cmd("solver " + d.default_solver), f"{name}: solver {d.default_solver}")
        self.load(d, name, path, data)
        self.ok(d.cmd("solve"), f"{name}: solve（既定の {d.default_solver}）")
        self.write(d, name, f"既定の {d.default_solver}", data)
        self.solve(d, name, "fast", "load")
        self.write(d, name, "fast", data)

    def chain(self, d, name, generations):
        """最初の世代を load し、あとは順に apply する。世代ごとに既定の方式で solve → write。"""
        self.ok(d.cmd("threads 5"), f"{name}: threads 5")
        self.ok(d.cmd("solver " + d.default_solver), f"{name}: solver {d.default_solver}")
        for k, data in enumerate(generations):
            path = self.file(f"generation{k}", data)
            if k == 0:
                self.load(d, name, path, data)
            else:
                r = self.apply(d, name, path, f"{k} 世代目")
                self.check(r.get("deleted") == 0 and r.get("modified") == 0 and r.get("added", 0) > 0, f"{name}: {k} 世代目の差分は追加だけ", json.dumps(r)[:300])
            self.ok(d.cmd("solve"), f"{name}: solve（{k} 世代目）")
            self.write(d, name, f"{k} 世代目", data)

    # ---------------------------------------------------------------- 試験

    def packer(self, path, notes, cases):
        data = ybb.build_ybb([r for case in cases for r in case.records()])
        self.check(notes.get("ybb_sha256") == sha(data), f"{path.name}: 局面の符号化がやねうら王の sfen_pack と同じ", f"fixture {notes.get('ybb_sha256')} / ybb.py {sha(data)}")

    def small(self, path):
        notes, cases = ybb.read_fixture(path)
        self.begin(f"{path.stem}: 符号化")
        self.packer(path, notes, cases)
        self.end()
        d = Petad(self)
        for case in cases:
            if self.args.only and self.args.only not in f"{path.stem}/{case.name}":
                continue
            self.selected += 1
            self.begin(f"{path.stem}/{case.name}")
            self.pair(d, case.name, ybb.build_ybb(case.snapshots["a"]), ybb.build_ybb(case.snapshots["b"]), case.expect)
            self.end()
        self.begin(f"{path.stem}: 終了")
        self.check(d.close() == 0, "quit で終了コード 0")
        self.end()
        return cases

    def generated(self, path):
        name = path.stem
        if self.args.only and self.args.only not in name:
            return
        self.selected += 1
        notes, cases = ybb.read_fixture(path)
        records = cases[0].records()
        a = ybb.build_ybb(records)
        n = len(records)
        self.begin(f"{name}: 符号化")
        self.packer(path, notes, cases)
        self.end()
        d = Petad(self)
        fa = self.file("base", a)
        self.begin(f"{name}: 削除と変更のある差分")
        self.pair(d, name, a, self.variant(fa, "--drop", n // 12, "--drop-seed", 1, "--modify", n // 10, "--modify-seed", 2), {})
        self.end()
        self.begin(f"{name}: 追加だけの差分を2回")
        middle = self.variant(fa, "--drop", n // 8, "--drop-seed", 3)
        first = self.variant(self.file("middle", middle), "--drop", n // 8, "--drop-seed", 4)
        self.chain(d, name, [first, middle, a])
        self.end()
        self.begin(f"{name}: 1手6バイトの入力")
        self.single(d, name, ybb.build_ybb(records, with_depth=True))
        self.end()
        if sha(a) in self.verified:
            self.begin(f"{name}: 出力を入力に戻す")
            self.single(d, name, self.verified[sha(a)])
            self.end()
        self.begin(f"{name}: 終了")
        self.check(d.close() == 0, "quit で終了コード 0")
        self.end()

    def failure_paths(self, cases):
        """壊れた入力・順序の違う命令。拒否することと、拒否のあとの state を確かめる。"""
        by_name = {c.name: c for c in cases}
        s1 = ybb.build_ybb(by_name["flip-swap"].snapshots["a"])
        s2 = ybb.build_ybb(by_name["value-limits"].snapshots["b"])
        n1, n2 = struct.unpack_from("<Q", s1, 16)[0], struct.unpack_from("<Q", s2, 16)[0]
        f1, f2 = self.file("s1", s1), self.file("s2", s2)
        index_end = ybb.HEADER.size + n2 * ybb.INDEX.size
        board = "lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL"
        black, white = ybb.Record(board, "b", "-", 1), ybb.Record(board, "w", "-", 1)
        black.moves, white.moves = [("7g7f", 100)], [("3c3d", 100)]
        twice = sorted(by_name["flip-swap"].snapshots["a"], key=lambda r: r.packed)
        broken = [  # (名前, データ, apply のエラー文, load のエラー文)
            ("局面が0個", s2[:16] + struct.pack("<QQ", 0, 0), "snapshot has no positions", "snapshot has no positions"),
            ("昇順でない", ybb.build_ybb(sorted(by_name["value-limits"].snapshots["b"], key=lambda r: r.packed)[::-1], sort=False), "strictly sorted", None),
            ("同じ局面が2回", ybb.build_ybb([twice[0], twice[0], twice[1]], sort=False), "strictly sorted", "duplicate position key"),
            ("反転形の重複", ybb.build_ybb([black, white]), "duplicate position key", "duplicate position key"),
            ("指し手の末尾が欠けている", s2[:-3], "ybb moves out of range", "ybb moves out of range"),
            ("索引の途中で切れている", s2[:index_end - 10], "bad ybb record count", "bad ybb record count"),
            ("ヘッダーが短い", s2[:20], "bad ybb magic", "bad ybb magic"),
            ("magic が違う", b"X" + s2[1:], "bad ybb magic", "bad ybb magic"),
            ("知らない flags", s2[:24] + struct.pack("<Q", 2) + s2[32:], "unknown ybb flags", "unknown ybb flags"),
            ("局面数が大きすぎる", s2[:16] + struct.pack("<Q", 1 << 40) + s2[24:], "bad ybb record count", "bad ybb record count"),
            ("指し手の位置が範囲外", s2[:ybb.HEADER.size + 32] + struct.pack("<Q", 1 << 40) + s2[ybb.HEADER.size + 40:], "ybb moves out of range", "ybb moves out of range"),
        ]
        d = Petad(self)
        d.source = ""

        self.begin("失敗の経路: 起動直後")
        self.check(d.ready.get("ok") is True and d.ready.get("cmd") == "ready" and d.ready.get("solver") in MODES, "起動時の ready 行", json.dumps(d.ready))
        self.refused(d.cmd("solve"), "load 前の solve", "solve requires a loaded state")
        self.refused(d.cmd("apply " + self.pp(f1)), "load 前の apply", "apply requires a loaded state")
        self.refused(d.cmd("write " + self.pp(self.work / "never.ybb")), "solve 前の write", "write requires solve")
        self.refused(d.cmd("verify-graph"), "load 前の verify-graph", "requires a loaded state")
        self.refused(d.cmd("check-retro"), "load 前の check-retro", "requires a loaded state")
        self.refused(d.cmd("frobnicate now"), "知らない命令", "unknown command")
        self.refused(d.cmd("solver turbo"), "知らない方式", "solver must be")
        self.refused(d.cmd("threads many"), "数でない threads", "")
        self.refused(d.cmd("load " + self.pp(self.work / "missing.ybb")), "無いファイルの load", "cannot open")
        self.refused(d.cmd("load " + self.pp(self.work / "tab\there.ybb")), "制御文字（タブ）の入ったパスの load（応答が JSON として読める）", "cannot open")
        r = d.cmd("stats")
        self.check(r.get("ok") is True and r.get("positions") == 0 and r.get("solved") is False, "stats は空の state を返す", json.dumps(r)[:300])
        self.check(not (self.work / "never.ybb").exists(), "拒否した write はファイルを作らない")
        self.end()

        self.begin("失敗の経路: apply の失敗（state は元のまま）")
        self.ok(d.cmd(f"threads {self.args.threads}"), "threads")
        self.load(d, "s1", f1, s1)
        self.solve(d, "s1", "ref", "s1")
        self.write(d, "s1", "s1", s1)
        self.refused(d.cmd("apply " + self.pp(self.work / "missing.ybb")), "無いファイルの apply", "cannot open")
        self.refused(d.cmd("write " + self.pp(self.work / "stale.ybb")), "apply 失敗後の write（前の世代を書かない）", "write requires solve")
        self.check(not (self.work / "stale.ybb").exists(), "前の世代の出力ができていない")
        for label, data, apply_error, _ in broken:
            self.refused(d.cmd("apply " + self.pp(self.file("broken", data))), f"apply: {label}", apply_error)
            r = d.cmd("stats")
            self.check(r.get("source") == d.source and r.get("positions") == n1 and r.get("solved") is False, f"apply 失敗後も state は s1 のまま（{label}）", json.dumps(r)[:300])
            self.check(r.get("solve_blocked") is True, f"apply 失敗後は solve を禁止（{label}）")
            self.refused(d.cmd("solve"), f"旧世代の再計算を拒否（{label}）", "solve refused")
            self.refused(d.cmd("write " + self.pp(self.work / "stale.ybb")), f"旧世代の書き出しを拒否（{label}）", "write requires solve")
        self.check(not (self.work / "stale.ybb").exists(), "再計算を拒否したあとも出力なし")
        self.apply(d, "s2", f2, "失敗のあとの正常な apply")
        self.solve(d, "s2", "fast", "失敗のあとの正常な apply")
        self.write(d, "s2", "失敗のあとの正常な apply", s2)
        self.end()

        self.begin("失敗の経路: write")
        keep = self.file("existing", b"keep me")
        self.refused(d.cmd("write " + self.pp(keep)), "既にあるファイルへの write", "output already exists")
        self.check(keep.read_bytes() == b"keep me", "既にあるファイルは元のまま")
        self.refused(d.cmd("write " + self.pp(self.work / "no-such-dir" / "out.ybb")), "無いフォルダーへの write", "cannot create")
        self.write(d, "s2", "拒否のあとの write", s2)
        self.check(not list(self.work.glob("*.tmp")), ".tmp が残っていない", str(list(self.work.glob("*.tmp"))))
        self.end()

        self.begin("失敗の経路: incremental の旧世代の破棄")
        self.solve(d, "s2", "incremental", "初回")
        for label in ("連続 apply", "方式切り替え", "load", "apply 失敗"):
            self.apply(d, "s2", f2, label)
            if label == "方式切り替え":
                self.ok(d.cmd("solver ref"), label)
            elif label == "load":
                self.load(d, "s2", f2, s2)
            else:
                if label == "apply 失敗":
                    self.refused(d.cmd("apply " + self.pp(self.work / "missing.ybb")), label, "cannot open")
                    self.refused(d.cmd("solve"), label, "solve refused")
                self.apply(d, "s2", f2, label)
            r = self.solve(d, "s2", "incremental", label)
            self.check(r.get("incremental", {}).get("reused_positions") == 0, f"{label} 後は全量", str(r))
        self.ok(d.cmd("solver fast"), "方式を戻す")
        self.end()

        self.begin("失敗の経路: load の失敗（state は空になる）")
        for label, data, _, load_error in broken:
            if load_error is None:
                continue
            self.load(d, "s1", f1, s1)
            self.ok(d.cmd("solve"), "solve")
            self.refused(d.cmd("load " + self.pp(self.file("broken", data))), f"load: {label}", load_error)
            r = d.cmd("stats")
            self.check(r.get("positions") == 0 and r.get("solved") is False, f"load 失敗後の state は空（{label}）", json.dumps(r)[:300])
            self.refused(d.cmd("solve"), f"load 失敗後の solve（{label}）", "solve requires a loaded state")
            self.refused(d.cmd("write " + self.pp(self.work / "stale.ybb")), f"load 失敗後の write（{label}）", "write requires solve")
        self.end()

        self.begin("失敗の経路: 昇順でない snapshot")
        unsorted = broken[1][1]
        path = self.file("unsorted", unsorted)
        r = self.load(d, "unsorted", path, unsorted)
        self.check(r.get("sorted") is False, "load は通り、sorted が false", json.dumps(r)[:300])
        self.solve(d, "unsorted", "fast", "昇順でない")
        self.write(d, "unsorted", "昇順でない", unsorted)
        self.refused(d.cmd("apply " + self.pp(f2)), "昇順でない state への apply", "apply requires the loaded snapshot to be strictly sorted")
        r = d.cmd("stats")
        self.check(r.get("source") == d.source and r.get("positions") == n2, "拒否のあとも state は元のまま", json.dumps(r)[:300])
        self.check(d.close() == 0, "quit で終了コード 0")
        self.end()


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")  # cp932 の画面で表せない字で落ちないように
    ap = argparse.ArgumentParser(description="petad の e2e 回帰試験（詳しくはこのファイルの冒頭）")
    ap.add_argument("--petad", type=Path, required=True, help="試験する petad の exe")
    ap.add_argument("--oracle", type=Path, help="YO-MATERIAL の実行ファイル。指定すると、その場の出力と比べる")
    ap.add_argument("--wine", help="petad.exe を wine で起動するスクリプト（Linux 用）")
    ap.add_argument("--update", action="store_true", help="--oracle の結果で expected.json を書き直す")
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--work", type=Path, help="試験ごとの一時フォルダーを作る親（既定は build/e2e）")
    ap.add_argument("--keep", action="store_true", help="作業フォルダーの出力を残す")
    ap.add_argument("--only", help="名前にこの文字列を含む試験だけ動かす")
    ap.add_argument("--timeout", type=float, default=600, help="1つの命令の応答を待つ秒数")
    args = ap.parse_args()
    if args.update and (not args.oracle or args.only):
        sys.exit("--update には --oracle が要る。--only とは一緒に使えない。")
    if not args.petad.exists():
        sys.exit(f"petad が無い: {args.petad}")
    t0 = time.monotonic()
    t = Tester(args)
    cases = t.small(HERE / "fixtures" / "small.txt")
    for path in sorted((HERE / "fixtures").glob("*.txt")):
        if path.name != "small.txt":
            t.generated(path)
    if not args.only or args.only in "失敗の経路":
        t.selected += 1
        t.failure_paths(ybb.read_fixture(HERE / "fixtures" / "small.txt")[1] if args.only else cases)
    if args.update:
        if any(e["output"] is None for e in t.entries.values()):
            sys.exit("oracle の出力が取れなかった入力があるので、expected.json は書き直さない。")
        t.table = {"note": "入力 YBB の SHA-256 ごとの、oracle（makebook peta_shock）の出力の SHA-256。run.py --oracle ... --update で作る。",
                   "entries": {k: t.entries[k] for k in sorted(t.entries, key=lambda k: (t.entries[k]["name"], k))}}
        EXPECTED.write_text(json.dumps(t.table, ensure_ascii=False, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(f"expected.json を書き直した（{len(t.entries)} 件）")
    if not args.keep and not t.failures:
        shutil.rmtree(t.work, ignore_errors=True)
    against = "その場の oracle" if args.oracle else "expected.json"
    print(f"\n{t.checks} 項目、失敗 {len(t.failures)}。比べた相手: {against}。{time.monotonic() - t0:.0f} 秒。")
    if t.notes:
        print(f"注意（{len(t.notes)} 件。この oracle を基準にするなら --update で記録を書き直す）:")
        for note in t.notes[:10]:
            print("  " + note)
    if args.only and not t.selected:
        print(f"--only {args.only!r} に当たる試験が無い（名前は「small/<組の名前>」・fixtures の名前・「失敗の経路」）。何も確かめていない。")
        sys.exit(2)
    if t.failures:
        print("失敗した項目:")
        for f in t.failures:
            print("  " + f)
        print(f"作業フォルダー: {t.work}")
        sys.exit(1)


if __name__ == "__main__":
    main()
