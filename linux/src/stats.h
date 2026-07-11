#ifndef TOKENMONITOR_STATS_H
#define TOKENMONITOR_STATS_H

#include <glib.h>
#include <json-glib/json-glib.h>

// Claude Code のトランスクリプト(~/.claude/projects/**/*.jsonl)を集計する。
// windows 版 Stats.cs / mac 版 Stats.swift と同じ設計:
//   パース(ワーカスレッド・共有状態なし) -> Row 列 -> 畳み込み(メインスレッド・正準順序)
// 重複排除が message.id の先勝ちで、重複コピー間で usage が食い違う ID が存在するため、
// 畳み込みは必ず正準順序で直列に行う。並列化してよいのはパースだけである。
//
// スレッド規約: 集計状態を触る API はすべてメインスレッド(GLib の既定コンテキスト)から
// 呼ぶこと。ワーカはパースだけを行い、結果は g_idle_add でメインスレッドへ渡す。
// したがって Stats はロックを持たない。

typedef struct _Stats Stats;

// 集計が更新されたときに呼ばれる（メインスレッドから）。進捗更新でも呼ばれる。
typedef void (*StatsChangedFn)(gpointer user_data);

Stats      *stats_new(void);
void        stats_free(Stats *s);

// 更新通知の宛先を設定する（UI へのスナップショット配信に使う）。
void        stats_set_changed_cb(Stats *s, StatsChangedFn cb, gpointer user_data);

// 起動時の全スキャンをバックグラウンドで開始する（即座に戻る）。
// 完了・進捗は changed コールバックで通知される。
void        stats_start_scan(Stats *s);
// GUI を起動しない用途(--dump-snapshot)向けの同期スキャン。呼び出しスレッドで完結する。
void        stats_scan_once(Stats *s);
// 追記分のみ読み込み（タイマーから毎回呼ぶ）。列挙とパースはワーカで行い、即座に戻る。
void        stats_tick(Stats *s);
// 終了時にキャッシュを書き出し、走行中のワーカを回収する。
void        stats_stop(Stats *s);

// index.html が期待する形の JSON 文字列を返す（呼び出し側で g_free）
char       *stats_snapshot_json(Stats *s);

void        stats_set_interval(Stats *s, int ms);
int         stats_interval_ms(Stats *s);
const char *stats_projects_dir(Stats *s);

// 監視対象パスを変更して再スキャン。空/NULL なら既定へ戻す。
void        stats_set_projects_dir(Stats *s, const char *path);
// 全ファイルを読み直す（リセット）。キャッシュは一切信用しない。
void        stats_rescan(Stats *s);
// モデル単価を上書きする。Row からの再畳み込みだけで済むのでディスクは読み直さない。
// 空/NULL の JsonArray なら既定14件へ戻す。
void        stats_set_pricing(Stats *s, JsonArray *table);

// UI 設定（不透明な JSON オブジェクト）を保存する。集計に影響しないため再スキャンしない。
// settings の所有権は移さない（内部で複製して保持する）。
void        stats_set_ui(Stats *s, JsonNode *settings);

#endif // TOKENMONITOR_STATS_H
