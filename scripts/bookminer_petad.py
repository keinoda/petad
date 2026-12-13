"""BookMinerCpp が保存した最新の定跡を、Enter を押すたびに petad でペタショック化する補助スクリプト。

  py scripts\\bookminer_petad.py C:\\...\\BookMiner\\book\\backup [--petad build\\petad_checked.exe] [--threads N]

起動すると petad を1つ立ち上げ、最新の book_miner-<日時>_<局面数>.ybb を読み込んで待つ。
Enter を押すと、その時点の最新の保存を反映し、同じ日時と局面数の peta_book-….ybb に書き出す。q で終了する。

既にあるファイルの上書き・削除はしない。BookMiner には何も送らない（保存と読み込みは BookMiner の側で行う）。
"""
import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SAVED = re.compile(r"book_miner-(\d{14})_(\d+)\.ybb")


class PetadError(Exception):
    """petad が命令に失敗した（petad は動いたまま）。"""


class PetadGone(Exception):
    """petad が終了していて、続けられない。"""


class Petad:
    def __init__(self, exe, folder):
        # 定跡のフォルダーで動かし、ファイル名だけを渡す（フォルダー名の空白や日本語に左右されない）。
        self.p = subprocess.Popen([str(exe)], cwd=str(folder), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  encoding="utf-8", errors="replace", bufsize=1)

    def reply(self):
        line = self.p.stdout.readline()
        if not line:
            raise PetadGone(f"petad が終了しました（終了コード {self.p.wait()}）。")
        r = json.loads(line)
        if not r.get("ok"):
            raise PetadError(f"petad の {r.get('cmd')} が失敗しました: {r.get('error')}")
        return r

    def run(self, command):
        t = time.monotonic()
        try:
            self.p.stdin.write(command + "\n")
            self.p.stdin.flush()
        except OSError:
            pass  # petad が終了している。reply が終了コードを示す
        r = self.reply()
        print(f"  {command}  … {time.monotonic() - t:.1f} 秒", flush=True)
        return r

    def close(self):
        try:
            self.p.stdin.write("quit\n")
            self.p.stdin.close()
        except (OSError, ValueError):
            pass
        try:
            self.p.wait(10)
        except subprocess.TimeoutExpired:
            self.p.kill()


def newest_saved(folder):
    """最新の保存の (ファイル名, 書き出し先の名前)。無ければ None。手数を絞った保存（_ply 付き）は対象にしない。"""
    found = [m for m in (SAVED.fullmatch(p.name) for p in folder.iterdir()) if m]
    if not found:
        return None
    m = max(found, key=lambda m: (m[1], int(m[2])))
    return m[0], f"peta_book-{m[1]}_{m[2]}.ybb"


class Converter:
    def __init__(self, petad, folder):
        self.petad, self.folder = petad, folder
        self.current = None  # petad が反映済みの保存。失敗したら None に戻し、次は load からやり直す

    def take(self, name):
        if name == self.current:
            return
        command, self.current = ("apply" if self.current else "load"), None
        r = self.petad.run(f"{command} {name}")
        self.current = name
        print(f"  {r['positions']} 局面" + (f"（追加 {r['added']}、変更 {r['modified']}、削除 {r['deleted']}）" if command == "apply" else ""))

    def preload(self):
        saved = newest_saved(self.folder)
        if saved:
            print("最新の保存を読み込みます。")
            self.take(saved[0])

    def convert(self):
        saved = newest_saved(self.folder)
        if not saved:
            print("book_miner-<日時>_<局面数>.ybb がありません。BookMinerCpp で保存してください。")
            return
        name, target = saved
        if (self.folder / target).exists():
            print(f"最新の保存は変換済みです: {target}")
            return
        self.take(name)
        r = self.petad.run("solve")
        if "fast_check" in r and (r["fast_check"] or {}).get("identical") is not True:
            print("  注意: Fast との一致を確かめられませんでした。書き出すのは Ref の結果です（docs/checked-solver.md）。")
        self.petad.run(f"write {target}")
        print(f"できました: {target}\nBookMiner の peta_read（r）で読み込めます。")


def main():
    ap = argparse.ArgumentParser(description="BookMinerCpp の最新の保存を、Enter を押すたびに petad でペタショック化する。")
    ap.add_argument("backup", type=Path, help="BookMiner の book\\backup フォルダー")
    ap.add_argument("--petad", type=Path, default=REPO / "build" / "petad_checked.exe", help="petad の実行ファイル（既定: build\\petad_checked.exe）")
    ap.add_argument("--threads", type=int, help="petad のスレッド数（既定は petad の既定値）")
    args = ap.parse_args()
    folder, exe = args.backup.resolve(), args.petad.resolve()
    if not folder.is_dir():
        ap.error(f"フォルダーがありません: {folder}")
    if not exe.is_file():
        ap.error(f"petad がありません: {exe}")

    petad = Petad(exe, folder)
    try:
        petad.reply()  # 起動直後の1行
        if args.threads is not None:
            petad.run(f"threads {args.threads}")
        converter = Converter(petad, folder)
        step = converter.preload
        while True:
            try:
                step()
            except PetadError as e:
                print(e)
            step = converter.convert
            if input("\nBookMiner で保存してから Enter（q で終了）: ").strip().lower() == "q":
                return 0
    except PetadGone as e:
        print(e)
        return 1
    except (EOFError, KeyboardInterrupt):
        print()
        return 0
    finally:
        petad.close()


if __name__ == "__main__":
    sys.exit(main())
