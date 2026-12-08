"""petad.exeへコマンド列を順に送り、各結果JSONを表示する。失敗した時点で終了code 1。
例: drive.py "threads 8" "load a.ybb" solve "write out.ybb"
"""
import json, subprocess, sys
from pathlib import Path

EXE = Path(__file__).resolve().parents[2] / "runtime/petad/petad.exe"

def main(commands):
    p = subprocess.Popen([str(EXE)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                         creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    json.loads(p.stdout.readline())
    ok = True
    for c in commands:
        p.stdin.write(c + "\n"); p.stdin.flush()
        line = p.stdout.readline()
        print(line.strip(), flush=True)
        if not line or not json.loads(line).get("ok"):
            ok = False
            break
    p.stdin.write("quit\n"); p.stdin.close(); p.wait()
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
