"""petad を子プロセスとして動かす試験用の部品。標準ライブラリだけを使う（Linux・Windows 共通）。

Daemon は GUI と同じやり方（1行の命令 → 1行の JSON）で petad と話す。応答が来なければ時間切れで強制終了する。
"""
import hashlib
import json
import os
import queue
import struct
import subprocess
import threading
import time
from pathlib import Path


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 22), b""):
            h.update(block)
    return h.hexdigest()


class DaemonError(Exception):
    pass


class Daemon:
    """petad の常駐プロセス1つ。cmd() は応答の JSON を返す。応答停止・異常終了は DaemonError。"""

    def __init__(self, exe, env=None, cwd=None, stderr_path=None, prefix=None, ready_timeout=120, base_env=None, preexec_fn=None):
        self.exe = str(exe)
        self.args = list(prefix or []) + [self.exe]
        # base_env を渡すと、いまの環境変数を引き継がずにそれだけで起動する（wine 用）。
        full_env = dict(os.environ if base_env is None else base_env)
        full_env.update({k: str(v) for k, v in (env or {}).items()})
        self.stderr_path = stderr_path
        self._stderr = open(stderr_path, "ab") if stderr_path else subprocess.DEVNULL
        self.p = subprocess.Popen(self.args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self._stderr, cwd=cwd, env=full_env,
                                  preexec_fn=preexec_fn)
        self.q = queue.Queue()
        self.t = threading.Thread(target=self._read, daemon=True)
        self.t.start()
        self.log = []
        self.ready = self._response("(startup)", ready_timeout)

    def _read(self):
        try:
            for raw in self.p.stdout:
                self.q.put(raw)
        finally:
            self.q.put(None)

    def _response(self, command, timeout):
        try:
            raw = self.q.get(timeout=timeout)
        except queue.Empty:
            self.kill()
            raise DaemonError(f"no response to {command!r} within {timeout}s (process killed)")
        if raw is None:
            code = self.p.wait()
            raise DaemonError(f"process exited (code {code}) instead of answering {command!r}")
        try:
            r = json.loads(raw.decode("utf-8"))
        except Exception as e:  # noqa: BLE001
            raise DaemonError(f"response to {command!r} is not JSON: {raw[:200]!r} ({e})")
        if not isinstance(r, dict) or "ok" not in r:
            raise DaemonError(f"response to {command!r} has no 'ok': {raw[:200]!r}")
        return r

    def send(self, command):
        self.p.stdin.write((command + "\n").encode("utf-8"))
        self.p.stdin.flush()

    def cmd(self, command, timeout=600):
        self.send(command)
        r = self._response(command, timeout)
        self.log.append((command, r))
        return r

    def ok(self, command, timeout=600):
        r = self.cmd(command, timeout)
        if not r.get("ok"):
            raise DaemonError(f"{command!r} failed: {r.get('error')}")
        return r

    def alive(self):
        return self.p.poll() is None

    def kill(self):
        try:
            self.p.kill()
        except OSError:
            pass
        self.p.wait()
        self._close()

    def quit(self, timeout=60):
        """quit を送り、終了コードを返す。終わらなければ強制終了して DaemonError。"""
        try:
            self.p.stdin.write(b"quit\n")
            self.p.stdin.close()
        except OSError:
            pass
        try:
            code = self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            self.kill()
            raise DaemonError("process did not exit after quit")
        self._close()
        return code

    def _close(self):
        if self._stderr not in (None, subprocess.DEVNULL):
            try:
                self._stderr.close()
            except OSError:
                pass
            self._stderr = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        if self.alive():
            try:
                self.quit(30)
            except DaemonError:
                pass
        else:
            self._close()


# ---------------------------------------------------------------- YBB の読み書き（試験で snapshot を壊すため）

HEADER = struct.Struct("<16sQQ")
INDEX = struct.Struct("<32sQHH")
MAGIC = b"YANE-BINBOOK-V1\0"


def read_ybb(path):
    """(flags, [(packed, ply, [move bytes...])...]) を返す。"""
    data = Path(path).read_bytes()
    magic, n, flags = HEADER.unpack_from(data, 0)
    assert magic == MAGIC
    ms = 6 if flags & 1 else 4
    base = HEADER.size + n * INDEX.size
    out = []
    for i in range(n):
        packed, off, ply, cnt = INDEX.unpack_from(data, HEADER.size + i * INDEX.size)
        out.append((packed, ply, [data[base + off + k * ms: base + off + (k + 1) * ms] for k in range(cnt)]))
    return flags, out


def write_ybb(path, flags, records):
    index = bytearray()
    moves = bytearray()
    for packed, ply, recs in records:
        index += INDEX.pack(packed, len(moves), ply, len(recs))
        for r in recs:
            moves += r
    with open(path, "wb") as f:
        f.write(HEADER.pack(MAGIC, len(records), flags))
        f.write(index)
        f.write(moves)


def run_oracle(oracle, work, name_in, name_out, threads=2, timeout=3600):
    """upstream の makebook peta_shock（scripts/validate_on_shogi.py と同じ命令列）。成功なら True。"""
    work = Path(work)
    commands = (f"usi\nsetoption name BookDir value {work.as_posix()}\n"
                "setoption name BookFile value no_book\nsetoption name FlippedBook value true\n"
                "setoption name USI_Hash value 1\nsetoption name Threads value 1\n"
                f"makebook peta_shock {name_in} {name_out} threads {threads}\nquit\n")
    out = work / name_out
    if out.exists():
        out.unlink()
    with open(work / (name_out + ".oracle.log"), "wb") as f:
        r = subprocess.run([str(oracle)], cwd=work, input=commands.encode(), stdout=f, stderr=subprocess.STDOUT, timeout=timeout)
    return r.returncode == 0 and out.exists()
