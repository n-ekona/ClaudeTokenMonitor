#!/usr/bin/env python3
"""スナップショット JSON 2 本の数値パリティを検査する。

  usage: python3 scripts/parity_check.py <a.json> <b.json>

入力はネイティブの --dump-snapshot 出力か、scripts/ref_merge.py --snapshot 出力。
実行ごとに変わるフィールド(now / startedAt / intervalMs / ui / projectsDir / pricing / scan)
は比較しない。整数(トークン各種・messages・tokens)は完全一致、cost は相対誤差 1e-9 まで許容。
models / projects は name をキーにした集合として比較しつつ、各ファイル内で
「tokens 降順」不変条件が保たれているかも個別に検査する。差分があれば非 0 で終了する。"""
import json, sys

# 差分出力に日本語のプロジェクト名が含まれる。Windows の既定 stdout は cp1252 のため、
# 失敗時の diff 表示が UnicodeEncodeError で落ちて本当の原因が隠れる。UTF-8 に固定する。
for _s in (sys.stdout, sys.stderr):
    if hasattr(_s, "reconfigure"):
        _s.reconfigure(encoding="utf-8")

IGNORED = ("now", "startedAt", "intervalMs", "ui", "projectsDir", "pricing", "scan")
INT_FIELDS = ("input", "output", "cacheWrite5m", "cacheWrite1h", "cacheRead",
              "messages", "tokens")
COST_TOL = 1e-9          # cost の相対許容誤差(浮動小数の加算順序差を吸収する)
TOP_OFFENDERS = 10       # projects/models の差分表示件数


def rel_delta(a, b):
    """相対差。両方 0 なら 0。"""
    scale = max(abs(a), abs(b))
    return 0.0 if scale == 0 else abs(a - b) / scale


def num(v):
    return v if isinstance(v, (int, float)) and not isinstance(v, bool) else 0


def fmt_int_delta(a, b):
    d = a - b
    return f"A={a:,}  B={b:,}  Δ(A-B)={d:+,}  (rel {rel_delta(a, b):.3e})"


def fmt_cost_delta(a, b):
    return (f"A={a!r}  B={b!r}  Δ(A-B)={a - b:+.10g}  "
            f"(rel {rel_delta(a, b):.3e}, tol {COST_TOL:g})")


def cmp_bucket(a, b, label, diffs):
    """bucket DTO 1 組を比較し、差分行を diffs へ積む。"""
    local = []
    for k in INT_FIELDS:
        av, bv = num(a.get(k)), num(b.get(k))
        if av != bv:
            local.append(f"    {k:<13} {fmt_int_delta(av, bv)}")
    av, bv = float(num(a.get("cost"))), float(num(b.get("cost")))
    if rel_delta(av, bv) > COST_TOL:
        local.append(f"    {'cost':<13} {fmt_cost_delta(av, bv)}")
    if local:
        diffs.append(f"  [{label}]")
        diffs.extend(local)
    return bool(local)


def token_delta(a, b):
    return num(a.get("tokens")) - num(b.get("tokens"))


def check_order(items, kind, side, diffs):
    """ファイル内の「tokens 降順」不変条件を検査する。"""
    ok = True
    for i in range(1, len(items)):
        prev, cur = num(items[i - 1].get("tokens")), num(items[i].get("tokens"))
        if prev < cur:
            ok = False
            diffs.append(
                f"  [{side}:{kind}] ordering invariant violated at index {i}: "
                f"{items[i-1].get('name')!r}({prev:,}) < {items[i].get('name')!r}({cur:,})")
    return ok


def cmp_named_lists(a_list, b_list, kind, diffs):
    """models / projects を name をキーにした集合として比較する。"""
    bad = False
    bad |= not check_order(a_list, kind, "A", diffs)
    bad |= not check_order(b_list, kind, "B", diffs)

    a_map, b_map = {}, {}
    for items, m, side in ((a_list, a_map, "A"), (b_list, b_map, "B")):
        for it in items:
            name = it.get("name")
            if name in m:
                diffs.append(f"  [{side}:{kind}] duplicate name {name!r}")
                bad = True
            m[name] = it

    only_a = sorted(set(a_map) - set(b_map), key=lambda n: -num(a_map[n].get("tokens")))
    only_b = sorted(set(b_map) - set(a_map), key=lambda n: -num(b_map[n].get("tokens")))
    for n in only_a:
        diffs.append(f"  [{kind}] only in A: {n!r} (tokens {num(a_map[n].get('tokens')):,})")
    for n in only_b:
        diffs.append(f"  [{kind}] only in B: {n!r} (tokens {num(b_map[n].get('tokens')):,})")
    bad |= bool(only_a or only_b)

    # 共通 name のうち差のあるものを |Δtokens| 降順(次点で name)で並べ、上位のみ詳細表示。
    shared = set(a_map) & set(b_map)
    differing = []
    for n in shared:
        probe = []
        if cmp_bucket(a_map[n], b_map[n], "probe", probe):
            differing.append(n)
    differing.sort(key=lambda n: (-abs(token_delta(a_map[n], b_map[n])), str(n)))

    if differing:
        bad = True
        diffs.append(f"  [{kind}] {len(differing)}/{len(shared)} shared entries differ "
                     f"(top {min(TOP_OFFENDERS, len(differing))} by |Δtokens|):")
        for n in differing[:TOP_OFFENDERS]:
            cmp_bucket(a_map[n], b_map[n], f"{kind}: {n}", diffs)
        if len(differing) > TOP_OFFENDERS:
            diffs.append(f"    ... and {len(differing) - TOP_OFFENDERS} more")
    return not bad


def cmp_daily(a_list, b_list, diffs):
    bad = False
    a_map = {d.get("date"): d for d in a_list}
    b_map = {d.get("date"): d for d in b_list}
    if len(a_map) != len(a_list) or len(b_map) != len(b_list):
        diffs.append("  [daily] duplicate date keys present")
        bad = True
    only_a = sorted(set(a_map) - set(b_map))
    only_b = sorted(set(b_map) - set(a_map))
    for d in only_a:
        diffs.append(f"  [daily] date only in A: {d} (tokens {num(a_map[d].get('tokens')):,})")
    for d in only_b:
        diffs.append(f"  [daily] date only in B: {d} (tokens {num(b_map[d].get('tokens')):,})")
    bad |= bool(only_a or only_b)

    for d in sorted(set(a_map) & set(b_map)):
        da, db = a_map[d], b_map[d]
        local = []
        for k in ("tokens", "messages"):
            av, bv = num(da.get(k)), num(db.get(k))
            if av != bv:
                local.append(f"    {k:<13} {fmt_int_delta(av, bv)}")
        av, bv = float(num(da.get("cost"))), float(num(db.get("cost")))
        if rel_delta(av, bv) > COST_TOL:
            local.append(f"    {'cost':<13} {fmt_cost_delta(av, bv)}")
        if local:
            bad = True
            diffs.append(f"  [daily: {d}]")
            diffs.extend(local)
    return not bad


def main():
    args = sys.argv[1:]
    # --min-tokens N: A 側の総トークンが N 未満なら失敗させる。CLAUDE_PROJECTS_DIR が
    # 無視されて両者とも空になった場合に、空同士の比較が素通りするのを防ぐ(CI 用)。
    min_tokens = 0
    if "--min-tokens" in args:
        i = args.index("--min-tokens")
        try:
            min_tokens = int(args[i + 1])
        except (IndexError, ValueError):
            print("error: --min-tokens requires an integer", file=sys.stderr)
            return 2
        del args[i:i + 2]
    if len(args) != 2:
        print(f"usage: {sys.argv[0]} <a.json> <b.json> [--min-tokens N]", file=sys.stderr)
        return 2
    paths = args[:2]
    snaps = []
    for p in paths:
        try:
            with open(p, encoding="utf-8") as f:
                snaps.append(json.load(f))
        except (OSError, json.JSONDecodeError) as e:
            print(f"error: cannot read {p}: {e}", file=sys.stderr)
            return 2
    a, b = snaps

    diffs = []
    ok = True

    print(f"A = {paths[0]}")
    print(f"B = {paths[1]}")
    print(f"(ignored: {', '.join(IGNORED)})")

    ta_tokens = num((a.get("total") or {}).get("tokens"))
    if ta_tokens < min_tokens:
        print(f"\nFAIL: total tokens {ta_tokens:,} < required minimum {min_tokens:,} "
              f"(CLAUDE_PROJECTS_DIR が空/無視された可能性)", file=sys.stderr)
        return 1

    if cmp_bucket(a.get("total") or {}, b.get("total") or {}, "total", diffs):
        ok = False
    if not cmp_named_lists(a.get("models") or [], b.get("models") or [], "models", diffs):
        ok = False
    if not cmp_named_lists(a.get("projects") or [], b.get("projects") or [], "projects", diffs):
        ok = False
    if not cmp_daily(a.get("daily") or [], b.get("daily") or [], diffs):
        ok = False

    la, lb = a.get("lastActivity"), b.get("lastActivity")
    if la != lb:
        ok = False
        diffs.append(f"  [lastActivity]\n    A={la!r}\n    B={lb!r}")

    if ok:
        t = a.get("total") or {}
        print(f"OK  tokens={num(t.get('tokens')):,}  cost={float(num(t.get('cost')))!r}  "
              f"messages={num(t.get('messages')):,}  models={len(a.get('models') or [])}  "
              f"projects={len(a.get('projects') or [])}  daily={len(a.get('daily') or [])}")
        return 0

    print("\nDIFF")
    for line in diffs:
        print(line)
    ta, tb = num((a.get("total") or {}).get("tokens")), num((b.get("total") or {}).get("tokens"))
    print(f"\nSUMMARY  total tokens A={ta:,} B={tb:,} "
          f"Δ={ta - tb:+,} (rel {rel_delta(ta, tb):.3e})")
    print("FAIL: snapshots differ")
    return 1


if __name__ == "__main__":
    sys.exit(main())
