"""差分テスト用に、YBB snapshotから局面を間引き・改変した別snapshotを作る(petadとは独立した経路)。

改変は合法性を保つものだけ: 指し手の並べ替え、評価値の変更、末尾の指し手の削除、plyの変更。
入力の並び(PackedSfen昇順)は保つ。乱数seedで再現できる。
例: make_variant.py in.ybb out.ybb --drop 20000 --drop-seed 1 --modify 5000 --modify-seed 2
"""
import argparse, hashlib, json, random, struct
from pathlib import Path

HEADER = struct.Struct("<16sQQ")
INDEX = struct.Struct("<32sQHH")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("source", type=Path)
    ap.add_argument("target", type=Path)
    ap.add_argument("--drop", type=int, default=0)
    ap.add_argument("--drop-seed", type=int, default=1)
    ap.add_argument("--modify", type=int, default=0)
    ap.add_argument("--modify-seed", type=int, default=2)
    args = ap.parse_args()
    if args.target.exists():
        raise SystemExit("target exists")
    data = args.source.read_bytes()
    magic, n, flags = HEADER.unpack_from(data, 0)
    assert magic == b"YANE-BINBOOK-V1\0" and flags in (0, 1)
    ms = 6 if flags & 1 else 4
    base = HEADER.size + n * INDEX.size
    dropped = set(random.Random(args.drop_seed).sample(range(n), args.drop))
    rng = random.Random(args.modify_seed)
    modified = {i: rng.randrange(4) for i in rng.sample(range(n), args.modify) if i not in dropped}
    kinds = {}
    index = bytearray()
    moves = bytearray()
    kept = 0
    for i in range(n):
        if i in dropped:
            continue
        packed, off, ply, cnt = INDEX.unpack_from(data, HEADER.size + i * INDEX.size)
        rec = [bytearray(data[base + off + k * ms: base + off + (k + 1) * ms]) for k in range(cnt)]
        kind = modified.get(i)
        if kind == 0 and cnt >= 2:                      # 順序だけ変更
            rec[0], rec[1] = rec[1], rec[0]
        elif kind == 1 and cnt >= 1:                    # 評価値の変更
            k = rng.randrange(cnt)
            v = struct.unpack_from("<h", rec[k], 2)[0]
            struct.pack_into("<h", rec[k], 2, max(-32000, min(32000, v + rng.choice((-150, -40, -1, 1, 40, 150)))))
        elif kind == 2 and cnt >= 2:                    # 末尾の手を削除
            rec.pop()
        elif kind == 3:                                 # plyだけ変更
            ply = (ply % 500) + 1
        else:
            kind = None
        if kind is not None:
            kinds[kind] = kinds.get(kind, 0) + 1
        index += INDEX.pack(packed, len(moves), ply, len(rec))
        for r in rec:
            moves += r
        kept += 1
    with open(args.target, "wb") as f:
        f.write(HEADER.pack(magic, kept, flags))
        f.write(index)
        f.write(moves)
    report = {"source": str(args.source), "target": str(args.target), "positions": kept, "dropped": len(dropped),
              "modified": {["order", "value", "remove_move", "ply"][k]: v for k, v in sorted(kinds.items())},
              "sha256": hashlib.sha256(args.target.read_bytes()).hexdigest()}
    print(json.dumps(report, ensure_ascii=False))


if __name__ == "__main__":
    main()
