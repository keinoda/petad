"""checked 方式の記録（petad_checked_log/ledger-*.jsonl）を集計し、高速版（Fast）単独へ移れるだけの実績があるかを判定する。

  python scripts/fast_migration_report.py LOG_DIR [LOG_DIR ...] [--require-labels book1,book2,book3] [--json]
        [--min-generations 300] [--min-days 14] [--max-idle-days 7] [--fast-solver ID] [--max-fast-memory-gb G]
        [--label-from-source REGEX]

これは報告するだけで、何も切り替えない（Fast への切り替えは人が判断して、別の exe を検証・配備する作業）。
数字は petad が書いた累積欄を信用せず、1行ずつ数え直す。その上で、累積欄のほうが異常を多く数えていれば、そちらを採る
（記録から消えた・書けなかった世代に異常があった、という意味になるため）。

判定の方針: 分からないものは不合格にする。読めない行・項目の欠けた行・どの label のものか決められない行・測定値の無い行は、
「問題なし」とは扱わない。

判定（label と高速版の識別子の組ごと。すべて満たしたときだけ eligible）:
  1. その高速版の記録の全期間で、食い違い・高速版の例外・異常終了・時間切れ・メモリ不足が 0 件（数え直しと累積欄の大きいほう）
  2. 直近の連続一致（一致以外が1件でも入ると 0 に戻る。検査を休んだ世代・起動失敗・ref の失敗・記録の抜け（通し番号の飛び）・
     形式の正しくない行も「一致」ではない）が、別々のグラフで --min-generations 世代以上
  3. その連続一致の期間が --min-days 日以上にわたる
  4. 「一致」の全行で、突き合わせた局面数が snapshot の局面数と同じで、項目に矛盾が無い
  5. 読めない行・形式の正しくない行が無い（その label の行が入っているファイル全体で）
  6. 最後の記録が --max-idle-days 日以内で、未来の時刻でもない
  7. （--max-fast-memory-gb を指定したとき）連続一致の全行に高速版の子プロセスの最大メモリの測定値があり、どれも上限以下

全体の判定:
  --require-labels を指定すると、挙げた label がすべて eligible のときだけ全体を eligible とする（指定しなければ、記録にある label 全部）。
  それに加えて、どの label のものか決められない行（読めない行だけのファイル、--label-from-source に当たらない・複数に当たる行）が
  1件でもあれば、全体を不適格にする。
  --fast-solver を指定しなければ、label ごとに最後に記録された識別子を判定の対象にする。

終了コード: 0 = 全体が eligible / 1 = そうでない / 2 = 記録が見つからない。
基準の考え方と、これだけでは足りない点は docs/checked-solver.md の「Fast 単独移行の判定基準」。
"""
import argparse
import datetime
import json
import re
import statistics
import sys
from pathlib import Path

ANOMALIES = ("mismatch", "fast_error", "crash", "timeout", "out_of_memory", "setup_failed", "skipped", "ref_failed")
FAST_FAULTS = ("mismatch", "fast_error", "crash", "timeout", "out_of_memory")  # 高速版そのものの異常（1件でも不適格）
KNOWN_STATUSES = ("identical",) + ANOMALIES
UNMATCHED, AMBIGUOUS = "unmatched", "ambiguous"


def parse_time(text):
    try:
        return datetime.datetime.strptime(text, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=datetime.timezone.utc)
    except (TypeError, ValueError):
        return None


def is_count(v):
    """0 以上の整数（true / false や小数・文字列は数として扱わない）。"""
    return isinstance(v, int) and not isinstance(v, bool) and v >= 0


def is_number(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def spread(values):
    values = sorted(v for v in values if is_number(v))
    if not values:
        return None
    return {"median": statistics.median(values), "p95": values[min(len(values) - 1, int(len(values) * 0.95))], "max": values[-1], "count": len(values)}


def line_problem(line):
    """記録の1行として最低限そろっているべき項目。欠けていれば理由を返す（その行は「読めない行」に数える）。"""
    if not isinstance(line, dict):
        return "not an object"
    fast, snap, daemon = line.get("fast"), line.get("snapshot"), line.get("daemon")
    if not isinstance(fast, dict) or not isinstance(fast.get("status"), str):
        return "no fast.status"
    if not isinstance(snap, dict):
        return "no snapshot"
    if parse_time(line.get("time_utc")) is None:
        return "no valid time_utc"
    if not isinstance(line.get("fast_solver"), str) or not line["fast_solver"]:
        return "no fast_solver"
    if "label" in line and not isinstance(line["label"], str):
        return "label is not a string"
    if not isinstance(daemon, dict) or not is_count(daemon.get("pid")) or not isinstance(daemon.get("started_utc"), str) or not is_count(daemon.get("seq")):
        return "no daemon identification"
    return None


def identical_problem(line):
    """「一致」と書かれた行が、本当に全局面を突き合わせた一致の記録になっているか。なっていなければ理由を返す。"""
    fast, snap, ref = line["fast"], line["snapshot"], line.get("ref")
    positions = snap.get("positions")
    if not is_count(positions) or positions == 0:
        return "snapshot.positions is missing"
    if fast.get("identical") is not True or fast.get("verified") is not True:
        return "identical / verified flags are not true"
    if not is_count(fast.get("compared_positions")) or fast["compared_positions"] != positions:
        return "compared_positions differs from positions"
    if not is_count(fast.get("mismatched_positions")) or fast["mismatched_positions"] != 0:
        return "mismatched_positions is not 0"
    if fast.get("size_mismatch") is not False:
        return "size_mismatch is not false"
    by_field = fast.get("mismatch_by_field")
    if by_field is not None and (not isinstance(by_field, dict) or any(v != 0 or not is_count(v) for v in by_field.values())):
        return "mismatch_by_field is not all 0"
    if not isinstance(ref, dict) or ref.get("ok") is not True:
        return "ref.ok is not true"
    a, b = ref.get("output_fingerprint"), fast.get("output_fingerprint")
    if not isinstance(a, str) or not a or a != b:
        return "ref and fast output fingerprints are missing or differ"
    if not isinstance(snap.get("graph_fingerprint"), str) or not snap["graph_fingerprint"]:
        return "snapshot.graph_fingerprint is missing"
    return None


def read_ledgers(dirs, label_from_source=None):
    """行を読み、(label, fast_solver) ごとに分ける。

    返すもの:
      groups        (label, fast_solver) → 行の並び（時刻順）
      bad_by_label  label → 読めない・形式の正しくない行の数（その label の行が入っているファイルの分）
      unattributed  どの label にも結び付けられない読めない行の数
      files, examples（読めなかった行の例）
    """
    groups, files, examples = {}, [], []
    file_info = []   # (file_label, labels seen among valid lines, bad line count)
    seen_keys = {}   # 同じ行を2回読んだとき（同じフォルダを2回渡した・写しが混じった）に重ねて数えない
    duplicates = 0
    seen_paths = set()
    for d in dirs:
        for p in sorted(Path(d).glob("ledger-*.jsonl")):
            real = str(p.resolve())
            if real in seen_paths:
                continue
            seen_paths.add(real)
            files.append(str(p))
            file_label = p.name[len("ledger-"):].split(".")[0]
            labels_here, bad = set(), 0
            with open(p, encoding="utf-8", errors="replace") as f:
                for number, raw in enumerate(f, 1):
                    raw = raw.strip()
                    if not raw:
                        continue
                    try:
                        line = json.loads(raw)
                        problem = line_problem(line)
                    except ValueError:
                        line, problem = None, "not JSON"
                    if problem is None and not label_from_source and line.get("label", file_label) != file_label:
                        problem = "label differs from the file name"
                    if problem is not None:
                        bad += 1
                        if len(examples) < 10:
                            examples.append(f"{p.name}:{number}: {problem}")
                        continue
                    if label_from_source:
                        found = []
                        for m in label_from_source.finditer(str(line["snapshot"].get("source", ""))):
                            v = next((x for x in m.groups() if x is not None), m.group(0))
                            if v not in found:
                                found.append(v)
                        label = found[0] if len(found) == 1 else (AMBIGUOUS if found else UNMATCHED)
                    else:
                        label = file_label
                    daemon = line["daemon"]
                    key = (daemon["pid"], daemon["started_utc"], daemon["seq"], line["time_utc"])
                    if key in seen_keys:
                        if seen_keys[key] == raw:
                            duplicates += 1
                            continue
                        bad += 1   # 同じ通し番号で中身が違う行は、どちらが本物か分からない
                        if len(examples) < 10:
                            examples.append(f"{p.name}:{number}: same daemon/seq/time as another line but different content")
                        continue
                    seen_keys[key] = raw
                    line["_time"] = parse_time(line["time_utc"])
                    line["_label"] = label
                    labels_here.add(label)
                    groups.setdefault((label, line["fast_solver"]), []).append(line)
            file_info.append((file_label, labels_here, bad))
    bad_by_label, unattributed = {}, 0
    for file_label, labels_here, bad in file_info:
        if not bad:
            continue
        targets = set(labels_here)
        if not label_from_source:
            targets.add(file_label)
        if not targets:
            unattributed += bad   # 読める行が1つも無いファイル。label を決められない
        for x in targets:
            bad_by_label[x] = bad_by_label.get(x, 0) + bad
    for lines in groups.values():
        lines.sort(key=lambda x: (x["_time"], x["daemon"]["started_utc"], x["daemon"]["pid"], x["daemon"]["seq"]))
    return groups, bad_by_label, unattributed, files, examples, duplicates


def sequence_gaps(groups):
    """常駐の起動ごとに、通し番号（daemon.seq）の飛びを探す。飛びは「記録に残らなかった solve」で、結果が分からない世代である。

    返すのは (label, fast_solver) → 飛びの直後の行（の id）の集合と、飛んだ件数。
    1回の起動が複数の label の snapshot を扱っている場合（--label-from-source）、飛んだ世代がどの label のものかは分からないので、
    その起動が記録を残している label すべてで、その時点の連続一致を切る。
    """
    sessions = {}
    for key, lines in groups.items():
        for x in lines:
            sessions.setdefault((x["daemon"]["pid"], x["daemon"]["started_utc"]), []).append((x["daemon"]["seq"], key, x))
    breaks, missing = {}, {}
    for entries in sessions.values():
        entries.sort(key=lambda e: e[0])
        keys = {e[1] for e in entries}
        prev = 0   # 通し番号は 1 から始まる
        for seq, _, _ in entries:
            if seq > prev + 1:
                lost = seq - prev - 1
                for key in keys:
                    # その label で、飛びより後の最初の行の手前で連続一致を切る
                    later = [e for e in entries if e[1] == key and e[0] >= seq]
                    if later:
                        breaks.setdefault(key, set()).add(id(later[0][2]))
                    missing[key] = missing.get(key, 0) + lost
            prev = max(prev, seq)
    return breaks, missing


def summarize(label, fast_id, lines, bad_lines, breaks, missing, a, now):
    g = {"label": label, "fast_solver": fast_id, "generations": len(lines), "verified_generations": 0, "identical_generations": 0,
         "consecutive_identical": 0, "verified_positions": 0, "verified_edges": 0, "unparsable_lines": bad_lines,
         "missing_sequence_numbers": missing}
    for k in ANOMALIES:
        g[k] = 0
    run = []            # 直近の連続一致の行
    inconsistent = []   # 「一致」なのに、全局面を突き合わせた一致の記録になっていない行（あってはならない）
    for x in lines:
        fast, snap = x["fast"], x["snapshot"]
        status = fast["status"]
        positions = snap.get("positions") if is_count(snap.get("positions")) else 0
        edges = snap.get("edges") if is_count(snap.get("edges")) else 0
        if id(x) in breaks:
            run = []    # この行の前に、記録に残っていない solve がある
        if status in ("identical", "mismatch"):
            g["verified_generations"] += 1
            g["verified_positions"] += positions
            g["verified_edges"] += edges
        if status == "identical":
            g["identical_generations"] += 1
            problem = identical_problem(x)
            if problem:
                inconsistent.append(f"{x['time_utc']}: {problem}")
                run = []
            else:
                run.append(x)
        else:
            run = []
            if status in ANOMALIES:
                g[status] += 1
            else:
                g["unknown_status"] = g.get("unknown_status", 0) + 1
    g["consecutive_identical"] = len(run)
    g["consecutive_identical_unique_graphs"] = len({x["snapshot"]["graph_fingerprint"] for x in run})
    g["unique_snapshots"] = len({x["snapshot"].get("file_fingerprint") for x in lines})
    g["identical_but_incomplete"] = len(inconsistent)
    g["identical_but_incomplete_examples"] = inconsistent[:5]
    times = [x["_time"] for x in lines]
    g["first_time_utc"] = min(times).strftime("%Y-%m-%dT%H:%M:%SZ")
    g["last_time_utc"] = max(times).strftime("%Y-%m-%dT%H:%M:%SZ")
    g["days_since_last_record"] = round((now - max(times)).total_seconds() / 86400, 2)
    run_times = [x["_time"] for x in run]
    g["consecutive_identical_days"] = round((max(run_times) - min(run_times)).total_seconds() / 86400, 2) if run_times else 0.0
    g["daemon_sessions"] = len({(x["daemon"]["pid"], x["daemon"]["started_utc"]) for x in lines})
    g["builds"] = sorted({f"{(x.get('build') or {}).get('version')}/{str((x.get('build') or {}).get('git'))[:12]}/{(x.get('build') or {}).get('git_state')}"
                          for x in lines if isinstance(x.get("build"), dict)})
    ok_lines = [x for x in lines if x["fast"]["status"] == "identical"]

    def worker(x, name):
        w = x["fast"].get("worker")
        return w.get(name) if isinstance(w, dict) else None
    g["positions"] = spread(x["snapshot"].get("positions") for x in lines)
    g["ref_solve_s"] = spread((x.get("ref") or {}).get("solve_s") if isinstance(x.get("ref"), dict) else None for x in ok_lines)
    g["fast_solve_s"] = spread(worker(x, "solve_s") for x in ok_lines)
    g["fast_check_total_s"] = spread(x["fast"].get("total_s") for x in ok_lines)
    g["fast_worker_peak_memory"] = spread(worker(x, "peak_memory") for x in ok_lines)
    g["daemon_peak_commit"] = spread((x.get("memory") or {}).get("peak_commit") if isinstance(x.get("memory"), dict) else None for x in lines)
    g["budget_limited_timeouts"] = sum(1 for x in lines if x["fast"]["status"] == "timeout" and x["fast"].get("budget_limited") is True)
    g["skipped_for_time_budget"] = sum(1 for x in lines if x["fast"]["status"] == "skipped" and x["fast"].get("skip_reason") == "time_budget")
    if g["ref_solve_s"] and g["fast_solve_s"] and g["fast_solve_s"]["median"]:
        g["speedup_median"] = round(g["ref_solve_s"]["median"] / g["fast_solve_s"]["median"], 2)

    # petad が書いた累積欄との突き合わせ。累積欄は再起動をまたいで引き継がれ、記録の入れ替えで消えた行・書けなかった行の分も数えている。
    # 高速版の異常は、数え直しと累積欄の大きいほうを採る（累積欄のほうが多ければ、記録に残っていない異常があったことになる）。
    keys = ("generations", "verified_generations", "identical_generations", "consecutive_identical", "verified_positions", "verified_edges") + ANOMALIES
    last = lines[-1].get("cumulative") if isinstance(lines[-1].get("cumulative"), dict) else {}
    g["cumulative_field_differs"] = {k: {"ledger": last.get(k), "recounted": g[k]} for k in keys if last.get(k) != g[k]}
    unrecorded = {}
    for k in FAST_FAULTS:
        most = max((x["cumulative"].get(k) for x in lines if isinstance(x.get("cumulative"), dict) and is_count(x["cumulative"].get(k))), default=0)
        if most > g[k]:
            unrecorded[k] = most - g[k]
    g["fast_faults_only_in_cumulative"] = unrecorded

    reasons = []
    for k in FAST_FAULTS:
        if g[k]:
            reasons.append(f"{k} が {g[k]} 件ある")
    for k, v in unrecorded.items():
        reasons.append(f"累積欄には {k} がさらに {v} 件ある（記録の行には残っていない）")
    if g.get("unknown_status"):
        reasons.append(f"知らない判定が {g['unknown_status']} 件ある")
    if g["consecutive_identical_unique_graphs"] < a.min_generations:
        reasons.append(f"連続一致（別々のグラフ）が {g['consecutive_identical_unique_graphs']} 世代で、{a.min_generations} 世代に足りない")
    if g["consecutive_identical_days"] < a.min_days:
        reasons.append(f"連続一致の期間が {g['consecutive_identical_days']} 日で、{a.min_days} 日に足りない")
    if inconsistent:
        reasons.append(f"一致と記録されているのに、全局面を突き合わせた一致の記録になっていない行が {len(inconsistent)} 件ある（例: {inconsistent[0]}）")
    if bad_lines:
        reasons.append(f"読めない行・形式の正しくない行が {bad_lines} 件ある")
    if g["days_since_last_record"] > a.max_idle_days:
        reasons.append(f"最後の記録が {g['days_since_last_record']} 日前で、{a.max_idle_days} 日より古い（いま動いている exe の実績か確かめられない）")
    if g["days_since_last_record"] < -1:
        reasons.append("最後の記録の時刻が未来になっている（時計がずれていた可能性があり、期間を信用できない）")
    if a.max_fast_memory_gb:
        peaks = [worker(x, "peak_memory") for x in run]
        unmeasured = sum(1 for v in peaks if not is_number(v) or v <= 0)
        g["consecutive_identical_without_memory_measurement"] = unmeasured
        if not run:
            reasons.append("高速版の子プロセスの最大メモリを確かめられる連続一致の行が無い")
        elif unmeasured:
            reasons.append(f"連続一致のうち {unmeasured} 行に、高速版の子プロセスの最大メモリの測定値が無い（上限以下かどうか確かめられない）")
        measured = [v for v in (worker(x, "peak_memory") for x in ok_lines) if is_number(v) and v > 0]
        if measured and max(measured) > a.max_fast_memory_gb * 2**30:
            reasons.append(f"高速版の子プロセスの最大メモリ {max(measured) / 2**30:.2f}GB が上限 {a.max_fast_memory_gb}GB を超える")
    g["eligible"] = not reasons
    g["reasons"] = reasons
    return g


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    ap = argparse.ArgumentParser(description="checked 方式の記録を集計し、Fast 単独へ移れる実績があるかを報告する（切り替えはしない）。")
    ap.add_argument("dirs", nargs="+", help="petad_checked_log フォルダ（複数可）")
    ap.add_argument("--require-labels", default="", help="すべて eligible でなければならない label（例: book1,book2,book3）")
    ap.add_argument("--label-from-source", default="", help="snapshot のパスから label を決める正規表現（例: \"(book[1-3])\"）。PETAD_LABEL を設定していないとき用。"
                                                             "当たらない行・複数の違う値に当たる行が1件でもあれば不適格にする")
    ap.add_argument("--fast-solver", default="", help="判定する高速版の識別子（既定は label ごとに最後に記録されたもの）")
    ap.add_argument("--min-generations", type=int, default=300)
    ap.add_argument("--min-days", type=float, default=14.0)
    ap.add_argument("--max-idle-days", type=float, default=7.0, help="最後の記録がこの日数より古ければ不適格（既定 7）")
    ap.add_argument("--max-fast-memory-gb", type=float, default=0.0, help="指定すると、連続一致の全行に測定値があり、どれもこの値以下であることを要求する")
    ap.add_argument("--now", default="", help="現在時刻（UTC、2026-12-12T00:00:00Z の形）。試験用。既定は実際の現在時刻")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    if a.min_generations < 1 or a.min_days < 0 or a.max_idle_days < 0 or a.max_fast_memory_gb < 0:
        ap.error("基準の値が正しくない")
    now = parse_time(a.now) if a.now else datetime.datetime.now(datetime.timezone.utc)
    if now is None:
        ap.error("--now は 2026-12-12T00:00:00Z の形で指定する")

    pattern = re.compile(a.label_from_source) if a.label_from_source else None
    groups, bad_by_label, unattributed, files, examples, duplicates = read_ledgers(a.dirs, pattern)
    if not files:
        print("記録（ledger-*.jsonl）が見つからない: " + ", ".join(a.dirs))
        return 2
    breaks, missing = sequence_gaps(groups)
    # label ごとに、判定の対象にする識別子を決める。
    latest = {}
    for (label, fast_id), lines in groups.items():
        t = lines[-1]["_time"]
        if label not in latest or t > latest[label][0]:
            latest[label] = (t, fast_id)
    out = []
    for (label, fast_id), lines in sorted(groups.items()):
        g = summarize(label, fast_id, lines, bad_by_label.get(label, 0), breaks.get((label, fast_id), set()), missing.get((label, fast_id), 0), a, now)
        g["current"] = (fast_id == a.fast_solver) if a.fast_solver else (latest[label][1] == fast_id)
        out.append(g)
    for label, count in sorted(bad_by_label.items()):
        if not any(g["label"] == label for g in out):
            out.append({"label": label, "fast_solver": None, "generations": 0, "unparsable_lines": count, "eligible": False, "current": True,
                        "reasons": [f"読める行が無い（読めない行・形式の正しくない行 {count} 件）"]})
    required = [x for x in a.require_labels.split(",") if x]
    current = {g["label"]: g for g in out if g.get("current")}
    labels = required or sorted(current)
    missing_labels = [x for x in required if x not in current]
    # どの label のものか決められない行は、要求された label のどれかの異常を隠しているかもしれない。1件でもあれば全体を不適格にする。
    blockers = []
    if unattributed:
        blockers.append(f"どの label のものか決められない読めない行が {unattributed} 件ある（読める行が1つも無いファイル）")
    for special, text in ((UNMATCHED, "--label-from-source に当たらない"), (AMBIGUOUS, "--label-from-source が複数の違う値に当たる")):
        count = sum(g["generations"] for g in out if g["label"] == special)
        if pattern and count:
            blockers.append(f"{text}行が {count} 件ある（どの label のものか決められない）")
    if pattern and required:
        stray = sorted({g["label"] for g in out if g["label"] not in required and g["label"] not in (UNMATCHED, AMBIGUOUS)})
        if stray:
            blockers.append("--label-from-source が --require-labels に無い label を作った: " + ", ".join(stray) + "（正規表現を確かめること）")
    overall = bool(labels) and not missing_labels and not blockers and all(current[x]["eligible"] for x in labels)
    result = {"files": files, "criteria": {"min_generations": a.min_generations, "min_days": a.min_days, "max_idle_days": a.max_idle_days,
                                           "max_fast_memory_gb": a.max_fast_memory_gb, "fast_solver": a.fast_solver or "latest per label",
                                           "require_labels": required, "label_from_source": a.label_from_source,
                                           "now_utc": now.strftime("%Y-%m-%dT%H:%M:%SZ")},
              "groups": out, "missing_labels": missing_labels, "blockers": blockers, "unattributed_unparsable_lines": unattributed,
              "unparsable_examples": examples, "duplicate_lines_ignored": duplicates, "overall_eligible": overall,
              "note": "この報告は何も切り替えない。eligible でも、Fast 単独の exe は別に全量検証してから人が配備を判断する。"}
    if a.json:
        print(json.dumps(result, ensure_ascii=False, indent=1, default=str))
        return 0 if overall else 1

    def fmt(s, scale=1.0, unit=""):
        return "—" if not s else f"{s['median'] * scale:.2f}{unit} / {s['p95'] * scale:.2f}{unit} / {s['max'] * scale:.2f}{unit}"
    print(f"記録 {len(files)} ファイル。基準: 連続一致 {a.min_generations} 世代以上・{a.min_days} 日以上・最後の記録が {a.max_idle_days} 日以内・高速版の異常 0 件"
          + (f"・子の最大メモリ {a.max_fast_memory_gb}GB 以下" if a.max_fast_memory_gb else "") + "。")
    for g in out:
        print(f"\n== label {g['label']} / 高速版 {g['fast_solver']}" + ("" if g.get("current") else "（判定の対象外: 古い識別子）"))
        if not g["generations"]:
            print("  " + "; ".join(g["reasons"]))
            continue
        print(f"  期間 {g['first_time_utc']} 〜 {g['last_time_utc']}（最後の記録から {g['days_since_last_record']} 日）/ 常駐の起動 {g['daemon_sessions']} 回 / ビルド {', '.join(g['builds'])}")
        print(f"  世代 {g['generations']}（突き合わせ完了 {g['verified_generations']}・一致 {g['identical_generations']}）/ 別々の snapshot {g['unique_snapshots']}")
        print(f"  突き合わせた局面 累計 {g['verified_positions']:,} / 手 累計 {g['verified_edges']:,}")
        print(f"  直近の連続一致 {g['consecutive_identical']} 世代（別々のグラフ {g['consecutive_identical_unique_graphs']}・{g['consecutive_identical_days']} 日）")
        print("  異常: " + " / ".join(f"{k} {g[k]}" for k in ANOMALIES) + f" / 読めない行 {g['unparsable_lines']} / 記録の抜け（通し番号の飛び） {g['missing_sequence_numbers']}")
        if g["budget_limited_timeouts"] or g["skipped_for_time_budget"]:
            print(f"  時間枠: 時間枠で短くした制限時間での時間切れ {g['budget_limited_timeouts']} / 時間が残らず検査しなかった世代 {g['skipped_for_time_budget']}")
        print(f"  solve 秒（中央 / 95% / 最大）: ref {fmt(g['ref_solve_s'], 1, 's')} ・ 高速版 {fmt(g['fast_solve_s'], 1, 's')} ・ 検査全体 {fmt(g['fast_check_total_s'], 1, 's')}"
              + (f" ・ 速度比（中央） {g['speedup_median']}倍" if g.get("speedup_median") else ""))
        print(f"  メモリ（中央 / 95% / 最大）: 高速版の子 {fmt(g['fast_worker_peak_memory'], 1 / 2**30, 'GB')} ・ 常駐の peak commit {fmt(g['daemon_peak_commit'], 1 / 2**30, 'GB')}")
        if g["cumulative_field_differs"]:
            print(f"  注意: petad が書いた累積欄と数え直しが合わない: {json.dumps(g['cumulative_field_differs'], ensure_ascii=False)}")
        print("  判定: " + ("eligible（基準を満たす）" if g["eligible"] else "不適格 — " + "; ".join(g["reasons"])))
    if missing_labels:
        print("\n記録が無い label: " + ", ".join(missing_labels))
    for b in blockers:
        print("\n全体を不適格にする事柄: " + b)
    if examples:
        print("\n読めなかった行の例: " + " | ".join(examples[:5]))
    if duplicates:
        print(f"\n同じ行を重ねて読んだ分 {duplicates} 件は数えていない。")
    print("\n全体: " + ("eligible。Fast 単独の exe を別に全量検証してから、人が配備を判断すること（この報告は何も切り替えない）。" if overall else "まだ移行できない。"))
    return 0 if overall else 1


if __name__ == "__main__":
    sys.exit(main())
