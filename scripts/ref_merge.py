#!/usr/bin/env python3
"""参照実装: 仕様 4.1-4.3 のアルゴリズムで「統合後 projects」を算出する。
ネイティブ各版(Swift/C/C#)の出力検証用。集計は assistant+usage 行のみ、
seenIds(メッセージID)で全フォルダ横断 dedup。

既定では統合後 projects の配列(folders 付き)だけを出力する。
--snapshot を付けると、ネイティブの snapshotJson() と同一形状のスナップショット全体
(total/models/projects/daily/lastActivity/...)を出力する。scripts/parity_check.py で
ネイティブの --dump-snapshot 出力と突き合わせる用途。

走査順は「プロジェクトディレクトリを辞書順 → その配下の *.jsonl を再帰 glob して辞書順」で、
これが正となる走査順(canonical scan order)。ネイティブ側もこの順に揃える。"""
import argparse, json, glob, os, re, sys
from datetime import datetime, timedelta, timezone

# スナップショットには日本語のプロジェクト名が含まれる。Windows の既定 stdout は cp1252 なので、
# print すると UnicodeEncodeError で落ちる。プラットフォームによらず UTF-8 で出力する。
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

BASE = os.environ.get("CLAUDE_PROJECTS_DIR") or os.path.expanduser("~/.claude/projects")
HOME = os.path.expanduser("~")

DAILY_DAYS = 371          # snapshot の daily 系列の日数(ネイティブ dailySeries(371) と同じ)
DEFAULT_INTERVAL_MS = 3000

PRICING = [
    ("claude-fable-5", 10, 50), ("claude-mythos-5", 10, 50),
    ("claude-opus-4-8", 5, 25), ("claude-opus-4-7", 5, 25),
    ("claude-opus-4-6", 5, 25), ("claude-opus-4-5", 5, 25),
    ("claude-opus-4-1", 15, 75), ("claude-opus-4-0", 15, 75),
    ("claude-sonnet-5", 3, 15),
    ("claude-sonnet-4-6", 3, 15), ("claude-sonnet-4-5", 3, 15),
    ("claude-sonnet-4-0", 3, 15), ("claude-haiku-4-5", 1, 5),
    ("claude-3-5-haiku", 0.8, 4), ("claude-3-haiku", 0.25, 1.25),
]
CACHE_WRITE_5M_MULT = 1.25
CACHE_WRITE_1H_MULT = 2.0
CACHE_READ_MULT = 0.1


def price_for(m):
    for k, i, o in PRICING:
        if m == k or m.startswith(k):
            return i, o
    return 5, 25

def encode(s):  # Claude Code: [^A-Za-z0-9] -> '-'
    return re.sub(r'[^A-Za-z0-9]', '-', s)

def basename(p):
    p = p.rstrip('/')
    i = p.rfind('/')
    return p[i+1:] if i >= 0 else p

def display_path(p):
    if p == HOME:
        return "~"
    if p.startswith(HOME + "/"):
        return "~" + p[len(HOME):]
    return p

def get_int(d, k):
    v = d.get(k)
    # 整数以外(float の 100.0 / 1e5、bool、null、文字列)は 0。bool は int の
    # サブクラスなので明示的に除く。トークン数として妥当なのは「0 以上・int64 に
    # 収まる整数」だけ。負・範囲外は 0 とみなし、ネイティブ3版(int64)と揃える。
    if not isinstance(v, int) or isinstance(v, bool):
        return 0
    if v < 0 or v >= 2 ** 63:
        return 0
    return v


# --- タイムスタンプ ---------------------------------------------------------
# ネイティブは ISO8601(小数秒あり/なし)を受け、ローカルタイムゾーンで日付キーを作る。
# Python 3.10 の fromisoformat は 'Z' を解釈しないため自前で分解する。
_TS_RE = re.compile(
    r'^(\d{4})-(\d{2})-(\d{2})[T ](\d{2}):(\d{2}):(\d{2})(?:\.(\d+))?(Z|[+-]\d{2}:?\d{2})?$'
)

def parse_timestamp(ts):
    """ISO8601 文字列を aware な datetime へ。解釈できなければ None。"""
    if not isinstance(ts, str):
        return None
    m = _TS_RE.match(ts.strip())
    if not m:
        return None
    y, mo, d, hh, mm, ss, frac, tz = m.groups()
    micro = int((frac or "")[:6].ljust(6, "0")) if frac else 0
    if tz is None:
        tzinfo = None                      # タイムゾーン無しはローカル時刻とみなす
    elif tz in ("Z", "z"):
        tzinfo = timezone.utc
    else:
        sign = 1 if tz[0] == "+" else -1
        body = tz[1:].replace(":", "")
        tzinfo = timezone(sign * timedelta(hours=int(body[:2]), minutes=int(body[2:4])))
    try:
        dt = datetime(int(y), int(mo), int(d), int(hh), int(mm), int(ss), micro, tzinfo)
    except ValueError:
        return None
    return dt.astimezone() if tzinfo is None else dt


# --- バケット ---------------------------------------------------------------
def bucket():
    return dict(input=0, output=0, cw5=0, cw1=0, cread=0, messages=0, cost=0.0)

def tokens(b):
    return b["input"] + b["output"] + b["cw5"] + b["cw1"] + b["cread"]

def add(b, inp, out, w5, w1, cread, cost):
    b["input"] += inp
    b["output"] += out
    b["cw5"] += w5
    b["cw1"] += w1
    b["cread"] += cread
    b["cost"] += cost
    b["messages"] += 1

def dto(b, name=None):
    """ネイティブ Stats.dto() と同じキー構成の bucket DTO。"""
    return {
        "input": b["input"], "output": b["output"],
        "cacheWrite5m": b["cw5"], "cacheWrite1h": b["cw1"],
        "cacheRead": b["cread"], "cost": b["cost"],
        "messages": b["messages"], "tokens": tokens(b),
        "name": name,
    }


# --- 集計 -------------------------------------------------------------------
def aggregate():
    """全 jsonl を canonical scan order で読み、集計結果一式を返す。"""
    seen = set()
    total = bucket()
    by_project = {}          # folder -> bucket
    by_model = {}            # model  -> bucket
    by_day = {}              # "yyyy-MM-dd"(ローカル日付) -> bucket
    canonical = {}           # folder -> cwd
    canon_match = {}         # folder -> bool
    last_dt = None           # lastActivity: 集計対象行の timestamp の「最大値」(順序非依存)
    last_ts = None

    for d in sorted(glob.glob(os.path.join(BASE, "*"))):
        if not os.path.isdir(d):
            continue
        folder = os.path.basename(d)
        for fp in sorted(glob.glob(os.path.join(d, "**", "*.jsonl"), recursive=True)):
            try:
                f = open(fp, encoding="utf-8", errors="replace")
            except OSError:
                continue
            with f:
                # 末尾が改行で終わっていない最終行も読む。ネイティブ 3 版も、その行が完全な
                # JSON オブジェクトとして読める場合だけ処理する（読めなければ書きかけとみなして
                # 次回へ持ち越す）。壊れた行はここでも json.loads が失敗して飛ばされるので、
                # 両者の結果は一致する。
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        o = json.loads(line)
                    except json.JSONDecodeError:
                        continue
                    if not isinstance(o, dict):
                        continue
                    # --- canonical 捕捉(全 early return より前, type 不問) ---
                    c = o.get("cwd")
                    if isinstance(c, str) and c:
                        m = (encode(c) == folder)
                        if folder not in canonical:
                            canonical[folder] = c; canon_match[folder] = m
                        else:
                            cm = canon_match[folder]
                            if m and not cm:
                                canonical[folder] = c; canon_match[folder] = True
                            elif m == cm and c < canonical[folder]:
                                canonical[folder] = c
                    # --- 集計 ---
                    if o.get("type") != "assistant":
                        continue
                    msg = o.get("message")
                    if not isinstance(msg, dict):
                        continue
                    usage = msg.get("usage")
                    if not isinstance(usage, dict):
                        continue
                    model = msg.get("model")
                    if not model or model == "<synthetic>":
                        continue
                    mid = msg.get("id")
                    if isinstance(mid, str) and mid:
                        if mid in seen:
                            continue
                        seen.add(mid)
                    inp = get_int(usage, "input_tokens")
                    out = get_int(usage, "output_tokens")
                    cread = get_int(usage, "cache_read_input_tokens")
                    ccreate = get_int(usage, "cache_creation_input_tokens")
                    w5 = w1 = 0
                    cc = usage.get("cache_creation")
                    if isinstance(cc, dict):
                        w5 = get_int(cc, "ephemeral_5m_input_tokens")
                        w1 = get_int(cc, "ephemeral_1h_input_tokens")
                    else:
                        w5 = ccreate
                    ip, op = price_for(model)
                    cost = (inp/1e6*ip + out/1e6*op
                            + w5/1e6*ip*CACHE_WRITE_5M_MULT
                            + w1/1e6*ip*CACHE_WRITE_1H_MULT
                            + cread/1e6*ip*CACHE_READ_MULT)
                    add(total, inp, out, w5, w1, cread, cost)
                    add(by_model.setdefault(model, bucket()), inp, out, w5, w1, cread, cost)
                    add(by_project.setdefault(folder, bucket()), inp, out, w5, w1, cread, cost)

                    # 日次はローカル日付キー。timestamp が読めない行は daily にも入らない。
                    ts = o.get("timestamp")
                    dt = parse_timestamp(ts)
                    if dt is not None:
                        key = dt.astimezone().strftime("%Y-%m-%d")
                        add(by_day.setdefault(key, bucket()), inp, out, w5, w1, cread, cost)
                        if last_dt is None or dt > last_dt:
                            last_dt, last_ts = dt, ts

    # canonical 未設定(=cwd皆無)のフォルダはフォールバック
    for folder in by_project:
        canonical.setdefault(folder, folder)

    return dict(total=total, by_project=by_project, by_model=by_model, by_day=by_day,
                canonical=canonical, last_activity=last_ts)


# --- グルーピング & ghost-fold ---------------------------------------------
def merged_rows(by_project, canonical):
    """basename(真のルート) でグルーピングし、移動(存在1+消滅n)だけを1行へ統合。
    tokens 降順に並べた (display名, bucket, 元フォルダ一覧) を返す。"""
    groups = {}
    for folder in by_project:
        groups.setdefault(basename(canonical[folder]), []).append(folder)

    rows = []
    for key, folders in groups.items():
        existing = [f for f in folders if os.path.isdir(canonical[f])]
        gone = [f for f in folders if not os.path.isdir(canonical[f])]
        if len(existing) == 1 and len(gone) >= 1:
            target = existing[0]
            merged = bucket()
            for f in folders:
                b = by_project[f]
                for k in merged:
                    merged[k] += b[k]
            rows.append((display_path(canonical[target]), merged, sorted(folders)))
        else:
            for f in folders:
                rows.append((display_path(canonical[f]), by_project[f], [f]))

    rows.sort(key=lambda r: tokens(r[1]), reverse=True)
    return rows


def daily_series(by_day, days):
    """直近 days 日分の日別系列(データの無い日も0埋め、古い→新しい順、ローカル日付)。"""
    today = datetime.now().astimezone().date()
    out = []
    for i in range(days - 1, -1, -1):
        key = (today - timedelta(days=i)).strftime("%Y-%m-%d")
        b = by_day.get(key)
        if b:
            out.append({"date": key, "tokens": tokens(b), "cost": b["cost"],
                        "messages": b["messages"]})
        else:
            out.append({"date": key, "tokens": 0, "cost": 0.0, "messages": 0})
    return out


def build_snapshot(agg):
    """ネイティブの snapshotJson() と同一形状のスナップショットを組み立てる。"""
    rows = merged_rows(agg["by_project"], agg["canonical"])
    models = sorted((dto(b, m) for m, b in agg["by_model"].items()),
                    key=lambda d: d["tokens"], reverse=True)
    now = datetime.now().astimezone().isoformat()
    return {
        "total": dto(agg["total"], None),
        "models": models,
        "projects": [dto(b, name) for name, b, _ in rows],
        "daily": daily_series(agg["by_day"], DAILY_DAYS),
        "lastActivity": agg["last_activity"],
        # 以下は比較対象外(parity_check が無視する volatile フィールド)。形だけ揃える。
        "startedAt": now,
        "projectsDir": BASE,
        "intervalMs": DEFAULT_INTERVAL_MS,
        "pricing": [{"key": k, "in": i, "out": o} for k, i, o in PRICING],
        "ui": None,
        "now": now,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--snapshot", action="store_true",
                    help="ネイティブの snapshotJson() と同一形状のスナップショット全体を出力する")
    args = ap.parse_args()

    agg = aggregate()

    if args.snapshot:
        print(json.dumps(build_snapshot(agg), ensure_ascii=False, indent=2))
        return

    # 既定: 統合後 projects の配列だけ(従来どおり)
    rows = merged_rows(agg["by_project"], agg["canonical"])
    out = [{"name": n, "tokens": tokens(b), "messages": b["messages"],
            "cost": round(b["cost"], 6), "folders": fs} for n, b, fs in rows]
    print(json.dumps(out, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
