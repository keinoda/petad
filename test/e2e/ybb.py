"""e2e 試験用: 文章で書いた定跡（fixture）を YBB にする。やねうら王にも petad にも依らない独立した経路。

fixture の書式（1行ずつ。# で始まる行は注記）:
  sfen <盤面> <手番 b|w> <持ち駒> <手数>     局面
   <USI の指し手> <評価値>                    その局面の指し手（行頭に空白）
小さな局面の試験では、1つのファイルに snapshot の組をいくつも書く:
  case <名前>                                 ここから別の組
  expect <項目>=<数> ...                      a を load して b を apply したときの応答の値（added など）
  snapshot a / snapshot b                     ここからその snapshot の局面
注記のうち `# ybb_sha256 <16進>` は、ファイル中の全局面をやねうら王の sfen_pack で1つの YBB にしたときの
SHA-256。この符号化がやねうら王と同じ結果になることを、実行のたびに確かめるために使う。

PackedSfen（やねうら王 extra/sfen_packer.cpp と同じ。cshogi 互換）は 256 ビットで、下位ビットから
  手番1、先手玉の升7、後手玉の升7、盤上の玉以外の駒（升の番号順、ハフマン符号＋成り＋先後）、
  持ち駒（先手・後手の順、歩香桂銀金角飛の順）、駒箱（盤にも持ち駒にも無い残りの駒）
を詰める。升の番号は (筋-1)*9 + (段-1)。

使い方: python test/e2e/ybb.py FIXTURE.txt OUT.ybb [--depth]
"""
import hashlib
import struct
import sys
from pathlib import Path

HEADER = struct.Struct("<16sQQ")
INDEX = struct.Struct("<32sQHH")
MAGIC = b"YANE-BINBOOK-V1\0"

PAWN, LANCE, KNIGHT, SILVER, BISHOP, ROOK, GOLD, KING = range(1, 9)
LETTER = {"P": PAWN, "L": LANCE, "N": KNIGHT, "S": SILVER, "B": BISHOP, "R": ROOK, "G": GOLD, "K": KING}
BOARD_CODE = {PAWN: (0x01, 2), LANCE: (0x03, 4), KNIGHT: (0x0b, 4), SILVER: (0x07, 4), BISHOP: (0x1f, 6), ROOK: (0x3f, 6), GOLD: (0x0f, 5)}
BOX_CODE = {PAWN: (0x02, 2), LANCE: (0x09, 4), KNIGHT: (0x0d, 4), SILVER: (0x0b, 4), BISHOP: (0x2f, 6), ROOK: (0x3f, 6), GOLD: (0x1b, 5)}
HAND_ORDER = (PAWN, LANCE, KNIGHT, SILVER, GOLD, BISHOP, ROOK)
TOTAL = {PAWN: 18, LANCE: 4, KNIGHT: 4, SILVER: 4, BISHOP: 2, ROOK: 2, GOLD: 4}


class Bits:
    def __init__(self):
        self.value = 0
        self.count = 0

    def put(self, data, n):
        self.value |= (data & ((1 << n) - 1)) << self.count
        self.count += n


def parse_board(board):
    """盤面の文字列を {升: (駒種, 成り, 後手)} にする。"""
    squares = {}
    ranks = board.split("/")
    if len(ranks) != 9:
        raise ValueError(f"盤面が9段でない: {board}")
    for rank, row in enumerate(ranks):
        file, promoted = 8, False
        for ch in row:
            if ch == "+":
                promoted = True
            elif ch.isdigit():
                file -= int(ch)
            else:
                if ch.upper() not in LETTER or file < 0:
                    raise ValueError(f"盤面を読めない: {board}")
                squares[file * 9 + rank] = (LETTER[ch.upper()], promoted, ch.islower())
                file, promoted = file - 1, False
        if file != -1:
            raise ValueError(f"段の升の数が9でない: {board}")
    return squares


def parse_hand(hand):
    """持ち駒の文字列を {(後手, 駒種): 枚数} にする。"""
    counts = {}
    if hand == "-":
        return counts
    n = ""
    for ch in hand:
        if ch.isdigit():
            n += ch
        else:
            if ch.upper() not in LETTER or ch.upper() == "K":
                raise ValueError(f"持ち駒を読めない: {hand}")
            counts[(ch.islower(), LETTER[ch.upper()])] = counts.get((ch.islower(), LETTER[ch.upper()]), 0) + int(n or 1)
            n = ""
    return counts


def pack_sfen(board, turn, hand):
    squares = parse_board(board)
    hands = parse_hand(hand)
    kings = {white: sq for sq, (pt, _, white) in squares.items() if pt == KING}
    if set(kings) != {False, True} or turn not in ("b", "w"):
        raise ValueError(f"玉が双方に1枚ずつ無い、または手番が b/w でない: {board} {turn}")
    left = dict(TOTAL)
    bits = Bits()
    bits.put(turn == "w", 1)
    bits.put(kings[False], 7)
    bits.put(kings[True], 7)
    for sq in range(81):
        if sq not in squares:
            bits.put(0, 1)
            continue
        pt, promoted, white = squares[sq]
        if pt == KING:
            continue
        bits.put(*BOARD_CODE[pt])
        if pt != GOLD:
            bits.put(promoted, 1)
        bits.put(white, 1)
        left[pt] -= 1
    for white in (False, True):
        for pt in HAND_ORDER:
            code, width = BOARD_CODE[pt]
            for _ in range(hands.get((white, pt), 0)):
                bits.put(code >> 1, width - 1)
                if pt != GOLD:
                    bits.put(0, 1)
                bits.put(white, 1)
                left[pt] -= 1
    for pt in HAND_ORDER:
        if left[pt] < 0:
            raise ValueError(f"駒の枚数が多すぎる: {board} {hand}")
        for _ in range(left[pt]):
            bits.put(*BOX_CODE[pt])
            if pt != GOLD:
                bits.put(0, 1)
    if bits.count != 256:
        raise ValueError(f"256 ビットにならない（{bits.count}）: {board} {hand}")
    return bits.value.to_bytes(32, "little")


def square(text):
    if len(text) != 2 or not "1" <= text[0] <= "9" or not "a" <= text[1] <= "i":
        raise ValueError(f"升を読めない: {text}")
    return (ord(text[0]) - ord("1")) * 9 + ord(text[1]) - ord("a")


def move16(usi):
    """USI の指し手を、やねうら王の Move16（YBB に入る16ビット）にする。"""
    if usi[1:2] == "*":
        return square(usi[2:4]) + (LETTER[usi[0]] << 7) + (1 << 14)
    if len(usi) not in (4, 5) or (len(usi) == 5 and usi[4] != "+"):
        raise ValueError(f"指し手を読めない: {usi}")
    return square(usi[2:4]) + (square(usi[0:2]) << 7) + ((1 << 15) if len(usi) == 5 else 0)


class Record:
    def __init__(self, board, turn, hand, ply):
        self.board, self.turn, self.hand, self.ply = board, turn, hand, ply
        self.moves = []  # (USI の指し手, 評価値)
        self.packed = pack_sfen(board, turn, hand)

    def sfen(self):
        return f"{self.board} {self.turn} {self.hand} {self.ply}"


class Case:
    def __init__(self, name):
        self.name = name
        self.expect = {}                 # apply の応答で確かめる値
        self.snapshots = {}              # "a" / "b" → [Record, ...]

    def records(self):
        return [r for records in self.snapshots.values() for r in records]


def read_fixture(path):
    """fixture を読む。戻り値は (注記の辞書, [Case, ...])。case 行が無いファイルは、snapshot a だけの組が1つ。"""
    notes, cases, current = {}, [], None
    for number, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        try:
            if not line.strip():
                continue
            if line.startswith("#"):
                parts = line[1:].split()
                if len(parts) >= 2:
                    notes[parts[0]] = " ".join(parts[1:])
            elif line.startswith("case "):
                cases.append(Case(line.split(None, 1)[1].strip()))
                current = None
            elif line.startswith("expect "):
                cases[-1].expect.update((k, int(v)) for k, v in (item.split("=") for item in line.split()[1:]))
            elif line.startswith("snapshot "):
                current = cases[-1].snapshots.setdefault(line.split()[1], [])
            elif line.startswith("sfen "):
                _, board, turn, hand, ply = line.split()
                if current is None:
                    if cases:
                        raise ValueError("snapshot 行より前に局面がある")
                    cases.append(Case(""))
                    current = cases[-1].snapshots.setdefault("a", [])
                current.append(Record(board, turn, hand, int(ply)))
            elif line[0] in " \t":
                usi, value = line.split()
                move16(usi)
                current[-1].moves.append((usi, int(value)))
            else:
                raise ValueError("読めない行")
        except (ValueError, IndexError, KeyError, TypeError) as e:
            raise ValueError(f"{path}:{number}: {e}") from None
    return notes, cases


def build_ybb(records, with_depth=False, sort=True):
    """Record の並びを YBB にする。with_depth なら1手6バイト（depth は 0）。sort=False は入力順のまま（壊れた入力の試験用）。"""
    if sort:
        records = sorted(records, key=lambda r: r.packed)
    index, moves = bytearray(), bytearray()
    for r in records:
        index += INDEX.pack(r.packed, len(moves), r.ply, len(r.moves))
        for usi, value in r.moves:
            moves += struct.pack("<Hh", move16(usi), value)
            if with_depth:
                moves += b"\0\0"
    return HEADER.pack(MAGIC, len(records), 1 if with_depth else 0) + bytes(index) + bytes(moves)


def describe_difference(a, b):
    """2つの YBB（ペタショック化の出力）の最初の食い違いを、人が読める1行にする。"""
    if a == b:
        return "同一"
    if len(a) < HEADER.size or len(b) < HEADER.size:
        return f"大きさが違う（{len(a)} と {len(b)} バイト）"
    (_, na, fa), (_, nb, fb) = HEADER.unpack_from(a), HEADER.unpack_from(b)
    if (na, fa) != (nb, fb):
        return f"局面数またはフラグが違う（{na}/{fa} と {nb}/{fb}）"
    size = 6 if fa & 1 else 4
    base = HEADER.size + na * INDEX.size
    for i in range(na):
        ra, rb = INDEX.unpack_from(a, HEADER.size + i * INDEX.size), INDEX.unpack_from(b, HEADER.size + i * INDEX.size)
        ma, mb = a[base + ra[1]: base + ra[1] + ra[3] * size], b[base + rb[1]: base + rb[1] + rb[3] * size]
        if ra != rb or ma != mb:
            def moves(raw):
                return " ".join("%04x:%d:%d" % struct.unpack_from("<HhH", raw + b"\0\0", k) for k in range(0, len(raw), size))
            return f"{i} 番目の局面で違う。packed {ra[0].hex()} / ply {ra[2]},{rb[2]} / 手 [{moves(ma)}] と [{moves(mb)}]"
    return "索引と指し手は同じだが、末尾などが違う"


def main():
    args = [a for a in sys.argv[1:] if a != "--depth"]
    if len(args) != 2:
        sys.exit(__doc__)
    notes, cases = read_fixture(args[0])
    data = build_ybb([r for case in cases for r in case.records()], "--depth" in sys.argv)
    Path(args[1]).write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    print(f"{args[1]}: {HEADER.unpack_from(data)[1]} 局面, sha256 {digest}")
    if "--depth" not in sys.argv and "ybb_sha256" in notes and notes["ybb_sha256"] != digest:
        sys.exit("fixture の ybb_sha256 と一致しない")


if __name__ == "__main__":
    main()
