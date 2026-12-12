"""checked 方式の記録（petad_checked_log/ledger-*.jsonl）を集計し、高速版（Fast）単独へ移れるだけの実績があるかを判定する。

  python scripts/fast_migration_report.py LOG_DIR [LOG_DIR ...] [--require-labels book1,book2,book3] [--json]
        [--min-generations 300] [--min-days 14] [--fast-solver ID] [--max-fast-memory-gb G] [--label-from-source REGEX]

これは報告するだけで、何も切り替えない（Fast への切り替えは人が判断して、別の exe を検証・配備する作業）。
数字は petad が書いた累積欄を信用せず、1行ずつ数え直す（累積欄との食い違いも報告する）。

判定（label と高速版の識別子の組ごと。すべて満たしたときだけ eligible）:
  1. その高速版の記録の全期間で、食い違い・高速版の例外・異常終了・時間切れ・メモリ不足が 0 件
  2. 直近の連続一致（一致以外が1件でも入ると 0 に戻る。検査を休んだ世代・起動失敗・ref の失敗も「一致」ではない）が、
     別々のグラフで --min-generations 世代以上
  3. その連続一致の期間が --min-days 日以上にわたる
  4. 連続一致の全行で、突き合わせた局面数が snapshot の局面数と同じ
  5. 読めない行が無い
  6. （指定したとき）高速版の子プロセスの最大メモリが --max-fast-memory-gb 以下
--require-labels を指定すると、挙げた label がすべて eligible のときだけ全体を eligible とする。
--fast-solver を指定しなければ、label ごとに最後に記録された識別子を判定の対象にする。

終了コード: 0 = 全体が eligible / 1 = そうでない / 2 = 記録が読めない。
基準の考え方と、これだけでは足りない点は docs/checked-solver.md の「Fast 単独移行の判定基準」。
"""
import argparse
import datetime
import json
import statistics
import sys
from pathlib import Path

ANOMALIES = ("mismatch", "fast_error", "crash", "timeout", "out_of_memory", "setup_failed", "skipped", "ref_failed")
FAST_FAULTS = ("mismatch", "fast_error", "crash", "timeout", "out_of_memory")  # 高速版そのものの異常（1件でも不適格）


def parse_time(text):
    try:
        return datetime.datetime.strptime(text, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=datetime.timezone.utc)
    except (TypeError, ValueError):
        return None


def spread(values):
    values = sorted(v for v in values if isinstance(v, (int, float)))
    if not values:
        return None
    return {"median": statistics.median(values), "p95": values[min(len(values) - 1, int(len(values) * 0.95))], "max": values[-1], "count": len(values)}


def read_ledgers(dirs, label_from_source=None):
    """(label, fast_solver) → 行の並び（時刻順）。label → 読めなかった行数。
    label_from_source（正規表現）があれば、snapshot のパスに当てて、最初の括弧の中身を label にする。"""
    groups, unparsable, files = {}, {}, []
    for d in dirs:
        for p in sorted(Path(d).glob("ledger-*.jsonl")):
            files.append(str(p))
            file_label = p.name[len("ledger-"):].split(".")[0]
            with open(p, encoding="utf-8", errors="replace") as f:
                for raw in f:
                    raw = raw.strip()
                    if not raw:
                        continue
                    try:
                        line = json.loads(raw)
                        status = line["fast"]["status"]
                        if not isinstance(status, str) or not isinstance(line.get("snapshot"), dict):
                            raise ValueError("missing fields")
                    except (ValueError, KeyError, TypeError):
                        unparsable[file_label] = unparsable.get(file_label, 0) + 1
                        continue
                    label = str(line.get("label", file_label))
                    if label_from_source:
                        m = label_from_source.search(str(line["snapshot"].get("source", "")))
                        label = (m.group(1) if m.groups() else m.group(0)) if m else "unmatched"
                    key = (label, str(line.get("fast_solver", "unknown")))
                    groups.setdefault(key, []).append(line)
    for lines in groups.values():
        lines.sort(key=lambda x: (str(x.get("time_utc", "")), (x.get("daemon") or {}).get("seq", 0)))
    return groups, unparsable, files


def summarize(label, fast_id, lines, unparsable, a):
    g = {"label": label, "fast_solver": fast_id, "generations": len(lines), "verified_generations": 0, "identical_generations": 0,
         "consecutive_identical": 0, "verified_positions": 0, "verified_edges": 0, "unparsable_lines": unparsable}
    for k in ANOMALIES:
        g[k] = 0
    run = []           # 直近の連続一致の行
    incomplete = 0     # 「一致」なのに全局面を突き合わせていない行（あってはならない）
    for x in lines:
        fast, snap = x["fast"], x["snapshot"]
        status = fast["status"]
        positions, edges = snap.get("positions", 0), snap.get("edges", 0)
        if status in ("identical", "mismatch"):
            g["verified_generations"] += 1
            g["verified_positions"] += positions
            g["verified_edges"] += edges
        if status == "identical":
            g["identical_generations"] += 1
            if fast.get("identical") is not True or fast.get("compared_positions") != positions or fast.get("mismatched_positions") != 0 or fast.get("size_mismatch") is not False:
                incomplete += 1
            run.append(x)
        else:
            run = []
            if status in ANOMALIES:
                g[status] += 1
            else:
                g.setdefault("unknown_status", 0)
                g["unknown_status"] += 1
    g["consecutive_identical"] = len(run)
    g["consecutive_identical_unique_graphs"] = len({x["snapshot"].get("graph_fingerprint") for x in run})
    g["unique_snapshots"] = len({x["snapshot"].get("file_fingerprint") for x in lines})
    g["identical_but_incomplete"] = incomplete
    times = [t for t in (parse_time(x.get("time_utc")) for x in lines) if t]
    g["first_time_utc"] = min(times).strftime("%Y-%m-%dT%H:%M:%SZ") if times else None
    g["last_time_utc"] = max(times).strftime("%Y-%m-%dT%H:%M:%SZ") if times else None
    run_times = [t for t in (parse_time(x.get("time_utc")) for x in run) if t]
    g["consecutive_identical_days"] = round((max(run_times) - min(run_times)).total_seconds() / 86400, 2) if run_times else 0.0
    g["daemon_sessions"] = len({((x.get("daemon") or {}).get("pid"), (x.get("daemon") or {}).get("started_utc")) for x in lines})
    g["builds"] = sorted({f"{(x.get('build') or {}).get('version')}/{str((x.get('build') or {}).get('git'))[:12]}/{(x.get('build') or {}).get('git_state')}" for x in lines})
    ok_lines = [x for x in lines if x["fast"]["status"] == "identical"]
    g["positions"] = spread(x["snapshot"].get("positions") for x in lines)
    g["ref_solve_s"] = spread((x.get("ref") or {}).get("solve_s") for x in ok_lines)
    g["fast_solve_s"] = spread((x["fast"].get("worker") or {}).get("solve_s") for x in ok_lines)
    g["fast_check_total_s"] = spread(x["fast"].get("total_s") for x in ok_lines)
    g["fast_worker_peak_memory"] = spread((x["fast"].get("worker") or {}).get("peak_memory") for x in ok_lines)
    g["daemon_peak_commit"] = spread((x.get("memory") or {}).get("peak_commit") for x in lines)
    if g["ref_solve_s"] and g["fast_solve_s"] and g["fast_solve_s"]["median"]:
        g["speedup_median"] = round(g["ref_solve_s"]["median"] / g["fast_solve_s"]["median"], 2)
    # petad が書いた累積欄と、数え直した値の突き合わせ（記録の入れ替えで古い行が消えた後は合わなくてよい。報告だけする）。
    last = lines[-1].get("cumulative") or {}
    keys = ("generations", "verified_generations", "identical_generations", "consecutive_identical", "verified_positions", "verified_edges") + ANOMALIES
    g["cumulative_field_differs"] = {k: {"ledger": last.get(k), "recounted": g[k]} for k in keys if last.get(k) != g[k]}

    reasons = []
    for k in FAST_FAULTS:
        if g[k]:
            reasons.append(f"{k} が {g[k]} 件ある")
    if g.get("unknown_status"):
        reasons.append(f"知らない判定が {g['unknown_status']} 件ある")
    if g["consecutive_identical_unique_graphs"] < a.min_generations:
        reasons.append(f"連続一致（別々のグラフ）が {g['consecutive_identical_unique_graphs']} 世代で、{a.min_generations} 世代に足りない")
    if g["consecutive_identical_days"] < a.min_days:
        reasons.append(f"連続一致の期間が {g['consecutive_identical_days']} 日で、{a.min_days} 日に足りない")
    if incomplete:
        reasons.append(f"一致と記録されているのに全局面を突き合わせていない行が {incomplete} 件ある")
    if unparsable:
        reasons.append(f"読めない行が {unparsable} 件ある")
    if a.max_fast_memory_gb and g["fast_worker_peak_memory"] and g["fast_worker_peak_memory"]["max"] > a.max_fast_memory_gb * 2**30:
        reasons.append(f"高速版の子プロセスの最大メモリ {g['fast_worker_peak_memory']['max'] / 2**30:.2f}GB が上限 {a.max_fast_memory_gb}GB を超える")
    g["eligible"] = not reasons
    g["reasons"] = reasons
    return g


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    ap = argparse.ArgumentParser(description="checked 方式の記録を集計し、Fast 単独へ移れる実績があるかを報告する（切り替えはしない）。")
    ap.add_argument("dirs", nargs="+", help="petad_checked_log フォルダ（複数可）")
    ap.add_argument("--require-labels", default="", help="すべて eligible でなければならない label（例: book1,book2,book3）")
    ap.add_argument("--label-from-source", default="", help="snapshot のパスから label を決める正規表現（例: \"(book[1-3])\"）。PETAD_LABEL を設定していないとき用")
    ap.add_argument("--fast-solver", default="", help="判定する高速版の識別子（既定は label ごとに最後に記録されたもの）")
    ap.add_argument("--min-generations", type=int, default=300)
    ap.add_argument("--min-days", type=float, default=14.0)
    ap.add_argument("--max-fast-memory-gb", type=float, default=0.0)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    import re
    groups, unparsable, files = read_ledgers(a.dirs, re.compile(a.label_from_source) if a.label_from_source else None)
    if not files:
        print("記録（ledger-*.jsonl）が見つからない: " + ", ".join(a.dirs))
        return 2
    # label ごとに、判定の対象にする識別子を決める。
    latest = {}
    for (label, fast_id), lines in groups.items():
        t = str(lines[-1].get("time_utc", ""))
        if label not in latest or t > latest[label][0]:
            latest[label] = (t, fast_id)
    out = []
    for (label, fast_id), lines in sorted(groups.items()):
        g = summarize(label, fast_id, lines, unparsable.get(label, 0), a)
        g["current"] = (fast_id == a.fast_solver) if a.fast_solver else (latest[label][1] == fast_id)
        out.append(g)
    for label, count in unparsable.items():
        if not any(g["label"] == label for g in out):
            out.append({"label": label, "fast_solver": None, "generations": 0, "unparsable_lines": count, "eligible": False, "current": True,
                        "reasons": [f"読める行が無い（読めない行 {count} 件）"]})
    required = [x for x in a.require_labels.split(",") if x]
    current = {g["label"]: g for g in out if g.get("current")}
    labels = required or sorted(current)
    missing = [x for x in required if x not in current]
    overall = bool(labels) and not missing and all(current[x]["eligible"] for x in labels)
    result = {"files": files, "criteria": {"min_generations": a.min_generations, "min_days": a.min_days, "max_fast_memory_gb": a.max_fast_memory_gb,
                                           "fast_solver": a.fast_solver or "latest per label", "require_labels": required},
              "groups": out, "missing_labels": missing, "overall_eligible": overall,
              "note": "この報告は何も切り替えない。eligible でも、Fast 単独の exe は別に全量検証してから人が配備を判断する。"}
    if a.json:
        print(json.dumps(result, ensure_ascii=False, indent=1))
        return 0 if overall else 1

    def fmt(s, scale=1.0, unit=""):
        return "—" if not s else f"{s['median'] * scale:.2f}{unit} / {s['p95'] * scale:.2f}{unit} / {s['max'] * scale:.2f}{unit}"
    print(f"記録 {len(files)} ファイル。基準: 連続一致 {a.min_generations} 世代以上・{a.min_days} 日以上・高速版の異常 0 件。")
    for g in out:
        print(f"\n== label {g['label']} / 高速版 {g['fast_solver']}" + ("" if g.get("current") else "（判定の対象外: 古い識別子）"))
        if not g["generations"]:
            print("  " + "; ".join(g["reasons"]))
            continue
        print(f"  期間 {g['first_time_utc']} 〜 {g['last_time_utc']} / 常駐の起動 {g['daemon_sessions']} 回 / ビルド {', '.join(g['builds'])}")
        print(f"  世代 {g['generations']}（突き合わせ完了 {g['verified_generations']}・一致 {g['identical_generations']}）/ 別々の snapshot {g['unique_snapshots']}")
        print(f"  突き合わせた局面 累計 {g['verified_positions']:,} / 手 累計 {g['verified_edges']:,}")
        print(f"  直近の連続一致 {g['consecutive_identical']} 世代（別々のグラフ {g['consecutive_identical_unique_graphs']}・{g['consecutive_identical_days']} 日）")
        print("  異常: " + " / ".join(f"{k} {g[k]}" for k in ANOMALIES) + f" / 読めない行 {g['unparsable_lines']}")
        print(f"  solve 秒（中央 / 95% / 最大）: ref {fmt(g['ref_solve_s'], 1, 's')} ・ 高速版 {fmt(g['fast_solve_s'], 1, 's')} ・ 検査全体 {fmt(g['fast_check_total_s'], 1, 's')}"
              + (f" ・ 速度比（中央） {g['speedup_median']}倍" if g.get("speedup_median") else ""))
        print(f"  メモリ（中央 / 95% / 最大）: 高速版の子 {fmt(g['fast_worker_peak_memory'], 1 / 2**30, 'GB')} ・ 常駐の peak commit {fmt(g['daemon_peak_commit'], 1 / 2**30, 'GB')}")
        if g["cumulative_field_differs"]:
            print(f"  注意: petad が書いた累積欄と数え直しが合わない: {json.dumps(g['cumulative_field_differs'], ensure_ascii=False)}")
        print("  判定: " + ("eligible（基準を満たす）" if g["eligible"] else "不適格 — " + "; ".join(g["reasons"])))
    if missing:
        print("\n記録が無い label: " + ", ".join(missing))
    print("\n全体: " + ("eligible。Fast 単独の exe を別に全量検証してから、人が配備を判断すること（この報告は何も切り替えない）。" if overall else "まだ移行できない。"))
    return 0 if overall else 1


if __name__ == "__main__":
    sys.exit(main())
