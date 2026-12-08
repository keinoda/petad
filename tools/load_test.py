"""採掘12worker＋対局相当1thread＋petad 1周期の同時負荷試験。

作業用コピーのBookMinerCppだけを使う(本番runtime/minerは触らない)。対局はfloodgateへ接続せず、
採掘と同じ水匠を Threads1 で go infinite させてCPU負荷だけを再現する。
流れ: 起動→w(S_a)→petad load S_a→r(peta)→sd/pn→対局相当開始→e→MINE秒採掘→w(S_b)
      →採掘継続中に petad apply S_b / solve / write →採掘停止(!)。
結果はloadtest.log(全行)とloadtest-summary.json。
"""
import argparse, ctypes, json, queue, re, subprocess, sys, threading, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PETAD = ROOT / "runtime/petad/petad.exe"
BELOW = subprocess.BELOW_NORMAL_PRIORITY_CLASS


class MEMORYSTATUSEX(ctypes.Structure):
    _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong),
                ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


def memory():
    m = MEMORYSTATUSEX(); m.dwLength = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.ullAvailPhys, m.ullTotalPageFile - m.ullAvailPageFile


class Log:
    def __init__(self, path):
        self.f = open(path, "a", encoding="utf-8"); self.t0 = time.time(); self.lock = threading.Lock()

    def __call__(self, tag, text, echo=False):
        line = f"{time.time() - self.t0:9.1f} [{tag}] {text}"
        with self.lock:
            self.f.write(line + "\n"); self.f.flush()
        if echo:
            print(line, flush=True)


class Proc:
    """標準出力を行ごとに記録し、パターン待ちができる子プロセス。"""
    def __init__(self, name, args, cwd, log):
        self.name, self.log, self.q = name, log, queue.Queue()
        self.p = subprocess.Popen(args, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, creationflags=BELOW)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.p.stdout:
            line = raw.decode("utf-8", "replace").rstrip()
            self.log(self.name, line)
            self.q.put(line)
        self.q.put(None)

    def send(self, text):
        self.log(self.name + ">", text)
        self.p.stdin.write((text + "\n").encode()); self.p.stdin.flush()

    def wait(self, pattern, timeout):
        end = time.time() + timeout
        while True:
            try:
                line = self.q.get(timeout=max(0.1, end - time.time()))
            except queue.Empty:
                line = ""
            if line is None:
                raise RuntimeError(f"{self.name} exited while waiting for {pattern}")
            if line and re.search(pattern, line):
                return line
            if time.time() > end:
                raise TimeoutError(f"{self.name}: {pattern}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("workdir", type=Path, help="miner/ と engines/ を置いた作業用コピー")
    ap.add_argument("--mine-seconds", type=int, default=1800)
    ap.add_argument("--petad-threads", type=int, default=3)
    args = ap.parse_args()
    w = args.workdir.resolve()
    log = Log(w / "loadtest.log")
    summary = {"mine_seconds": args.mine_seconds, "petad_threads": args.petad_threads}
    samples = []
    stop = threading.Event()

    def sampler():
        while not stop.is_set():
            avail, commit = memory(); samples.append((time.time(), avail, commit))
            stop.wait(5)
    threading.Thread(target=sampler, daemon=True).start()

    miner = Proc("miner", [str(w / "miner/BookMinerCpp.exe"), "--from_gui"], w / "miner", log)
    game = petad = None
    try:
        t = time.time(); miner.wait(r"\[CommandReady\]", 3600); summary["miner_startup_s"] = time.time() - t
        log("main", f"miner ready {summary['miner_startup_s']:.1f}s", True)
        t = time.time(); miner.send("w"); s_a = miner.wait(r"\[ManualBackupDone\] path=", 3600).split("path=", 1)[1]
        summary["save_a_s"] = time.time() - t; summary["snapshot_a"] = str(w / "miner" / s_a)
        log("main", f"S_a {s_a} {summary['save_a_s']:.1f}s", True)

        petad = subprocess.Popen([str(PETAD)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, creationflags=BELOW)
        petad.stdout.readline()

        def petad_cmd(c):
            petad.stdin.write(c + "\n"); petad.stdin.flush()
            r = json.loads(petad.stdout.readline()); log("petad", json.dumps(r), True)
            if not r.get("ok"):
                raise RuntimeError(r)
            return r
        petad_cmd(f"threads {args.petad_threads}")
        summary["petad_load"] = petad_cmd(f"load {w / 'miner' / s_a}")

        t = time.time(); miner.send("r"); miner.wait(r"\[PetaReadDone\]", 3600); summary["peta_read_s"] = time.time() - t
        miner.send("sd 30 99999 200 6 400"); miner.wait(r"\[DefaultSettings\]", 60)
        t = time.time(); miner.send("pn 30 9999"); line = miner.wait(r"\[PetaNextDone\]", 3600)
        summary["peta_next_s"] = time.time() - t; summary["think_sfens"] = line
        log("main", line, True)

        eng = w / "engines/suisho11plus"
        game = Proc("game", [str(eng / "YaneuraOu_SFNN_halfka2_1024_7_64_k3k3-V980DEV_AVX512VNNI.exe")], eng, log)
        game.send("usi"); game.wait("usiok", 60); game.send("isready"); game.wait("readyok", 120)
        game.send("usinewgame"); game.send("position startpos moves 7g7f 3c3d 2g2f"); game.send("go infinite")

        miner.send("e"); t_mine = time.time()
        log("main", "mining started", True)
        while time.time() - t_mine < args.mine_seconds:
            time.sleep(30)
        t = time.time(); miner.send("w"); s_b = miner.wait(r"\[ManualBackupDone\] path=", 3600).split("path=", 1)[1]
        summary["save_b_s"] = time.time() - t; summary["snapshot_b"] = str(w / "miner" / s_b)
        log("main", f"S_b {s_b} {summary['save_b_s']:.1f}s (mining continues)", True)

        out = w / "out"; out.mkdir(exist_ok=True)
        t = time.time()
        summary["petad_apply"] = petad_cmd(f"apply {w / 'miner' / s_b}")
        summary["petad_solve"] = petad_cmd("solve")
        summary["petad_write"] = petad_cmd(f"write {out / 'petad_b.ybb'}")
        summary["petad_cycle_s"] = time.time() - t
        log("main", f"petad cycle under load {summary['petad_cycle_s']:.1f}s", True)
    finally:
        if game:
            try: game.send("stop"); game.send("quit")
            except Exception: pass
        try: miner.send("!"); miner.p.wait(600)
        except Exception: miner.p.kill()
        if petad:
            try: petad.stdin.write("quit\n"); petad.stdin.close(); petad.wait(60)
            except Exception: petad.kill()
        stop.set()
        if samples:
            summary["min_avail_phys_gib"] = min(s[1] for s in samples) / 2**30
            summary["max_commit_charge_gib"] = max(s[2] for s in samples) / 2**30
        (w / "loadtest-summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
        log("main", json.dumps(summary, ensure_ascii=False), True)


if __name__ == "__main__":
    main()
