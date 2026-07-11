#!/usr/bin/env python3
"""合成コーパス生成器（決定論的）。3版のネイティブ実装と参照実装 scripts/ref_merge.py の
数値一致を CI で検証するために使う。

実データにあった厄介なケースを意図的に仕込む:

- ファイルを跨いだ message.id の重複で、コピー間で usage の値が食い違うもの
  （走査順が金額を左右する。ここが 3 版でずれると総トークンが動く）
- フォルダ名が別のフォルダ名の接頭辞になっている組（worktree）
  （フルパスの平坦ソートだと `/`(0x2F) と `-`(0x2D) の比較で順序が逆転する）
- 1 ファイル内に複数の cwd
- usage を持たない行だけの cwd（前置フィルタが cwd を取りこぼさないかの検査）
- 文字列の中に "usage" や "cwd" という語を含むが実際にはキーではない行（偽陽性の経路）
- 末尾に改行が無いファイル、空ファイル、壊れた JSON 行、空行
- 移動統合（ghost-fold）: 存在するディレクトリ 1 つ + 消滅したディレクトリ n
- モデル名の接頭辞一致（claude-opus-4-8-20260101 が claude-opus-4-8 の単価に当たる）
- cache_creation の 2 形態（ephemeral オブジェクト / 平坦な cache_creation_input_tokens）
- <synthetic> モデル、message.id を持たない行、timestamp の無い行
- 非 ASCII のパスと cwd

使い方:
    python3 scripts/gen_test_corpus.py <出力ディレクトリ>
出力ディレクトリ配下に projects/ と live/ を作る。live/ は「今も存在するプロジェクト」の
実ディレクトリで、ghost-fold の判定に使う（cwd がそこを指す）。
"""
import json
import os
import shutil
import sys

# 出力パスに日本語が含まれることがある。Windows の既定 stdout(cp1252)で落ちないよう UTF-8 に固定。
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

# 固定の擬似乱数（seed 依存の実装差を避けるため、乱数は一切使わず全て決め打ちにする）
MODELS = [
    "claude-opus-4-8-20260101",   # 接頭辞一致で claude-opus-4-8 の単価に当たる
    "claude-sonnet-5",            # sonnet-5 が sonnet 単価(3,15)で課金されることを検査
    "claude-sonnet-4-5",
    "claude-haiku-4-5",
    "claude-3-5-haiku",
    "unknown-model-xyz",          # 表に無い = フォールバック単価 (5, 25)
]


def usage(i, o, cr=0, cw5=None, cw1=None, flat=None):
    u = {"input_tokens": i, "output_tokens": o, "cache_read_input_tokens": cr}
    if flat is not None:
        u["cache_creation_input_tokens"] = flat
    if cw5 is not None or cw1 is not None:
        u["cache_creation"] = {
            "ephemeral_5m_input_tokens": cw5 or 0,
            "ephemeral_1h_input_tokens": cw1 or 0,
        }
    return u


def asst(mid, model, ts, cwd, u):
    return {
        "type": "assistant",
        "cwd": cwd,
        "timestamp": ts,
        "message": {"id": mid, "model": model, "usage": u},
    }


def user(cwd, ts, text):
    return {"type": "user", "cwd": cwd, "timestamp": ts,
            "message": {"role": "user", "content": text}}


def write(path, records, trailing_newline=True, spaced=False):
    """spaced=False は実データ(Claude Code)と同じコンパクト JSON。
    spaced=True は `"cwd": "..."` のようにコロンの後ろに空白を入れる。JSON 仕様では合法なので、
    バイト列を決め打ちで探す実装がそれで壊れないことを確かめるために 1 ファイルだけ使う。"""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    sep = (", ", ": ") if spaced else (",", ":")
    body = "\n".join(json.dumps(r, ensure_ascii=False, separators=sep) if isinstance(r, dict) else r
                     for r in records)
    if trailing_newline and body:
        body += "\n"
    with open(path, "w", encoding="utf-8") as f:
        f.write(body)


def main():
    if len(sys.argv) < 2:
        print("usage: gen_test_corpus.py <outdir>", file=sys.stderr)
        return 2
    # パスは全プラットフォームで forward-slash に統一する。cwd は jsonl にそのまま書かれ、
    # 集計側は POSIX の `/` 区切りで basename を取る。os.path.join だと Windows で `\` が
    # 混ざり、3 版と参照実装で separator の扱いが割れて数値がずれる。os.makedirs / open /
    # os.path.isdir は Windows でも forward-slash を受け付けるので、生成も検査も `/` で通せる。
    out = os.path.abspath(sys.argv[1]).replace(os.sep, "/")
    projects = out + "/projects"
    live = out + "/live"
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(projects)
    os.makedirs(live)

    # ghost-fold 用: 「今も存在する」プロジェクトの実ディレクトリ
    for name in ("alpha", "worktree-host", "unicode-プロジェクト"):
        os.makedirs(live + "/" + name, exist_ok=True)

    cwd_alpha = live + "/alpha"
    cwd_alpha_old = "/nonexistent/old/alpha"          # 消滅済み = ghost
    cwd_alpha_old2 = "/nonexistent/older/alpha"       # 消滅済み = ghost
    cwd_host = live + "/worktree-host"
    cwd_uni = live + "/unicode-プロジェクト"

    def enc(p):
        import re
        return re.sub(r"[^A-Za-z0-9]", "-", p)

    # --- 1) 移動統合（存在 1 + 消滅 2 -> 1 行に畳まれる）------------------------
    write(os.path.join(projects, enc(cwd_alpha), "s1.jsonl"), [
        user(cwd_alpha, "2026-07-01T00:00:00.000Z", "hi"),
        asst("dup-A", MODELS[0], "2026-07-01T00:00:01.000Z", cwd_alpha,
             usage(100, 200, cr=1000, cw5=50, cw1=10)),
        asst("uniq-alpha-1", MODELS[1], "2026-07-01T00:00:02.000Z", cwd_alpha,
             usage(10, 20, flat=5)),
    ])
    write(os.path.join(projects, enc(cwd_alpha_old), "s1.jsonl"), [
        asst("uniq-oldalpha-1", MODELS[2], "2026-06-01T00:00:00.000Z", cwd_alpha_old,
             usage(7, 9)),
    ])
    write(os.path.join(projects, enc(cwd_alpha_old2), "s1.jsonl"), [
        asst("uniq-olderalpha-1", MODELS[3], "2026-05-01T00:00:00.000Z", cwd_alpha_old2,
             usage(3, 4)),
    ])

    # --- 2) 接頭辞フォルダ（worktree）+ 跨ファイル重複で usage が食い違う --------
    # フォルダ名: enc(cwd_host) と enc(cwd_host) + "--claude-worktrees-x"
    # 正準順序ではホスト側が先。フルパスの平坦ソートだと worktree 側が先になってしまう。
    host_folder = enc(cwd_host)
    wt_folder = host_folder + "--claude-worktrees-x"
    cwd_wt = cwd_host + "/.claude-worktrees/x"

    # 同じ id で usage が違う。先に読まれた方が勝つ（先勝ち dedup）。
    write(os.path.join(projects, host_folder, "a.jsonl"), [
        asst("dup-CONFLICT", MODELS[0], "2026-07-02T00:00:00.000Z", cwd_host,
             usage(1000, 2000, cr=3000)),          # ホスト側の値
        asst("uniq-host-1", MODELS[1], "2026-07-02T00:00:01.000Z", cwd_host,
             usage(11, 22)),
    ])
    write(os.path.join(projects, wt_folder, "a.jsonl"), [
        asst("dup-CONFLICT", MODELS[0], "2026-07-02T00:00:02.000Z", cwd_wt,
             usage(9999, 8888, cr=7777)),          # worktree 側の値（負けるはず）
        asst("uniq-wt-1", MODELS[2], "2026-07-02T00:00:03.000Z", cwd_wt,
             usage(33, 44)),
    ])

    # --- 3) dup-A の別コピー（別プロジェクト、usage も違う。先勝ちで alpha が勝つ）----
    write(os.path.join(projects, wt_folder, "b.jsonl"), [
        asst("dup-A", MODELS[0], "2026-07-01T00:00:01.000Z", cwd_wt,
             usage(500, 600, cr=700)),
    ])

    # --- 4) 1 ファイルに複数の cwd / usage 行の無いファイルの cwd -----------------
    write(os.path.join(projects, enc(cwd_uni), "multi-cwd.jsonl"), [
        user(cwd_uni, "2026-07-03T00:00:00.000Z", "start"),
        user(cwd_uni + "/sub", "2026-07-03T00:00:01.000Z", "moved"),
        asst("uniq-uni-1", MODELS[1], "2026-07-03T00:00:02.000Z", cwd_uni,
             usage(60, 70, cw5=80, cw1=90)),
    ])
    # usage を 1 行も持たないファイル（cwd だけを供給する）
    write(os.path.join(projects, enc(cwd_uni), "no-usage.jsonl"), [
        user("/aaa-earlier-lexicographically", "2026-07-03T00:00:03.000Z", "no usage here"),
    ])

    # --- 5) 前置フィルタの偽陽性・偽陰性の経路 ---------------------------------
    # 本文に "usage" / "cwd" という語を含むが、キーではない行
    tricky = os.path.join(projects, host_folder, "tricky.jsonl")
    write(tricky, [
        user(cwd_host, "2026-07-04T00:00:00.000Z",
             'the word "usage" appears escaped here, and so does \\"cwd\\":\\"/fake\\"'),
        # assistant だが usage 無し
        {"type": "assistant", "cwd": cwd_host, "timestamp": "2026-07-04T00:00:01.000Z",
         "message": {"id": "no-usage-id", "model": MODELS[0]}},
        # <synthetic> は除外
        asst("synthetic-1", "<synthetic>", "2026-07-04T00:00:02.000Z", cwd_host, usage(1, 1)),
        # 前置フィルタの偽陽性: 生バイトの `"usage"` を含むが assistant ではない行。
        # パースはされるが type で弾かれる。入れ子の usage を拾ってしまう実装はここで死ぬ。
        {"type": "user", "cwd": cwd_host, "timestamp": "2026-07-04T00:00:02.500Z",
         "message": {"role": "user", "content": [
             {"type": "tool_result", "content": {"usage": {"input_tokens": 999999999}}}]}},
        # message.id が無い（dedup 対象外。必ず集計される）
        {"type": "assistant", "cwd": cwd_host, "timestamp": "2026-07-04T00:00:03.000Z",
         "message": {"model": MODELS[4], "usage": usage(5, 5)}},
        # timestamp が無い（byDay に入らないが total には入る）
        {"type": "assistant", "cwd": cwd_host,
         "message": {"id": "no-ts-1", "model": MODELS[3], "usage": usage(2, 3)}},
        "",                                   # 空行
        "   ",                                # 空白のみ
        "{ this is not valid json",           # 壊れた行
    ])

    # --- 6) 末尾に改行の無いファイル ------------------------------------------
    write(os.path.join(projects, host_folder, "no-trailing-nl.jsonl"), [
        asst("uniq-notrail-1", MODELS[0], "2026-07-05T00:00:00.000Z", cwd_host,
             usage(123, 456, cr=789)),
    ], trailing_newline=False)

    # --- 7) 空ファイル ---------------------------------------------------------
    write(os.path.join(projects, host_folder, "empty.jsonl"), [])

    # --- 8) サブディレクトリ配下の jsonl（再帰列挙の検査）-----------------------
    write(os.path.join(projects, host_folder, "nested", "deep.jsonl"), [
        asst("uniq-deep-1", MODELS[1], "2026-07-06T00:00:00.000Z", cwd_host,
             usage(1, 2, cw5=3)),
    ])

    # --- 9) 空白入り JSON（`"cwd": "..."`）。バイト決め打ちの抽出器を壊す ---------
    write(os.path.join(projects, host_folder, "spaced.jsonl"), [
        user(cwd_host, "2026-07-08T00:00:00.000Z", "written with spaces after the colons"),
        asst("uniq-spaced-1", MODELS[0], "2026-07-08T00:00:01.000Z", cwd_host,
             usage(200, 300, cr=400, cw5=10, cw1=20)),
    ], spaced=True)

    # --- 10) タブ・バックスラッシュ・改行を含む cwd（キャッシュのエスケープ検査）---
    weird_cwd = "/tmp/we\\ird\tpath"
    write(os.path.join(projects, enc(weird_cwd), "w.jsonl"), [
        asst("uniq-weird-1", MODELS[2], "2026-07-07T00:00:00.000Z", weird_cwd,
             usage(8, 9)),
    ])

    n = sum(len(files) for _, _, files in os.walk(projects))
    print(f"projects dir : {projects}")
    print(f"live dir     : {live}")
    print(f"jsonl files  : {n}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
