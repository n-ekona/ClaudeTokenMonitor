#define _GNU_SOURCE   // memmem / timegm / localtime_r / tm_gmtoff の宣言を有効化

#include "stats.h"

#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>

// ---- 環境差の吸収 ----------------------------------------------------------
// mtime のナノ秒フィールドは綴りが分かれる（Linux: st_mtim / macOS: st_mtimespec）。
#if defined(__APPLE__)
#  define CTM_MTIMESPEC(st) ((st).st_mtimespec)
#else
#  define CTM_MTIMESPEC(st) ((st).st_mtim)
#endif

// memmem は glibc では _GNU_SOURCE、macOS/BSD では既定で宣言される。
// それ以外の libc(musl 等)では素朴な実装へフォールバックする（挙動は同一）。
#if defined(__GLIBC__) || defined(__APPLE__) || defined(__FreeBSD__) || \
    defined(__NetBSD__) || defined(__OpenBSD__)
#  define CTM_HAVE_MEMMEM 1
#endif

static const char *mem_find(const char *hay, gsize hlen, const char *ned, gsize nlen) {
    if (nlen == 0) return hay;
    if (hlen < nlen) return NULL;
#ifdef CTM_HAVE_MEMMEM
    return (const char *)memmem(hay, hlen, ned, nlen);
#else
    const char *p = hay;
    gsize left = hlen;
    while (left >= nlen) {
        const char *q = (const char *)memchr(p, ned[0], left - nlen + 1);
        if (!q) return NULL;
        if (memcmp(q, ned, nlen) == 0) return q;
        left -= (gsize)(q - p) + 1;
        p = q + 1;
    }
    return NULL;
#endif
}

// ---- 料金表 (per MTok: input, output) ------------------------------------
// 既定14件（不変）。実効テーブルは config / UI で上書き可能（s->pricing）。
typedef struct { const char *key; double in_p; double out_p; } Price;
static const Price DEFAULT_PRICING[] = {
    {"claude-fable-5", 10, 50},
    {"claude-mythos-5", 10, 50},
    {"claude-opus-4-8", 5, 25},
    {"claude-opus-4-7", 5, 25},
    {"claude-opus-4-6", 5, 25},
    {"claude-opus-4-5", 5, 25},
    {"claude-opus-4-1", 15, 75},
    {"claude-opus-4-0", 15, 75},
    {"claude-sonnet-5", 3, 15},
    {"claude-sonnet-4-6", 3, 15},
    {"claude-sonnet-4-5", 3, 15},
    {"claude-sonnet-4-0", 3, 15},
    {"claude-haiku-4-5", 1, 5},
    {"claude-3-5-haiku", 0.8, 4},
    {"claude-3-haiku", 0.25, 1.25},
};

// 実効テーブルの1要素（key は所有・g_free 対象）
typedef struct { char *key; double in_p; double out_p; } PriceEntry;

#define CACHE_WRITE_5M_MULT 1.25
#define CACHE_WRITE_1H_MULT 2.0
#define CACHE_READ_MULT 0.1

#define CACHE_SCHEMA_VERSION 1
#define READ_CHUNK (1 << 20)      // 1MiB
#define TAIL_BYTES 512
#define PROGRESS_INTERVAL_US 200000   // 進捗通知の間引き(200ms)
#define CACHE_SAVE_INTERVAL_US 30000000  // ティック中のキャッシュ書き戻し間隔(30s)

typedef struct {
    gint64 input, output, cw5, cw1, cread, messages;
    double cost;
} Bucket;

// 集計に寄与する 1 行から抜き出した最小限の事実。コストは持たない
// （単価変更のたびに 1.5GB を読み直さずに済むよう、コストは畳み込み時に計算する）。
typedef struct {
    char *id;        // message.id（無ければ NULL）
    char *model;     // 非 NULL
    char *ts;        // timestamp 文字列（無ければ NULL）
    double epoch;    // UTC エポック秒。timestamp が無い/壊れている場合は NAN
    gint64 input, output, cw5, cw1, cread;
} Row;

// ファイル単位の状態。s->files の要素であり、ワーカの成果物でもある。
// （ワーカが作って所有権ごとメインスレッドへ渡す。共有はしない。）
//
// size / mtime_ns は「その内容を読んだときに観測した値」でなければならない。読まずに
// stat し直した新しい値を古い行データと組にして記録すると、次回起動の再利用判定
// (size, mtime が一致) が通ってしまい、その間に追記された分を永久に読まなくなる。
enum { PLAN_FULL = 0, PLAN_APPEND, PLAN_REUSE };

typedef struct {
    char *path;          // 絶対パス
    char *rel;           // projects_dir からの相対パス（キャッシュのキー）
    char *project;       // rel の先頭要素（プロジェクトフォルダ名）
    guint8 *skey;        // 正準順ソート鍵: フォルダ + 0x00 + 残り
    gsize skey_len;
    gint64 size, mtime_ns;   // 内容を読んだ時点で観測した値
    gint64 consumed;     // 先頭から数えて処理済みのバイト数
    guint64 tail_hash;   // consumed 直前 512B の FNV-1a-64
    GArray *rows;        // Row
    GPtrArray *cwds;     // char*（出現順。update_canonical は順序非依存なので順不同で可）
    int plan;            // 内部用（ワーカ→メインの受け渡し中のみ意味を持つ）
    gint64 base;         // append の起点オフセット
    gboolean failed;     // 開けなかった: 状態を記録しない（読めていない値でキャッシュを汚さない）
} FileState;

struct _Stats {
    char *projects_dir;
    char *default_projects_dir;  // 既定の監視ルート(空指定で戻す先)
    char *home_dir;          // displayPath の ~ 短縮基準(projects_dir 上書きと無関係に実 home)
    char *config_path;       // config.json の絶対パス
    int interval_ms;
    GArray *pricing;         // PriceEntry の動的配列（実効の料金表）

    // ---- 正本となる事実（取り込みだけが更新する。メインスレッド専有）----
    GPtrArray *files;        // FileState*（正準順序）
    GHashTable *by_path;     // char* path -> FileState*（借用。files の索引）

    // ---- 導出される集計（refold() が Row 列から作り直す。正本ではない）----
    Bucket total;
    GHashTable *by_model;    // char* -> Bucket*
    GHashTable *by_project;  // char* -> Bucket*
    GHashTable *by_day;      // "yyyy-MM-dd" -> Bucket*
    GHashTable *by_project_canonical;        // char* folder -> char* cwd
    GHashTable *by_project_canonical_match;  // char* folder -> gboolean
    char *last_activity;
    double last_activity_epoch;

    char *started_at;
    JsonNode *ui;            // UI 設定の不透明な JSON（config.json の ui ブロック）

    // ---- スキャン進捗（メインスレッド専有。snapshot の scan に出す）----
    gboolean scanning;
    gint files_done, files_total;
    gint64 bytes_done, bytes_total;
    gboolean from_cache;

    // ---- ワーカ管理（メインスレッド専有）----
    GThread *worker;         // 走行中のワーカ（1本まで）
    gboolean busy;           // ワーカ走行中はモデルを触らせない
    gboolean abandoned;      // 終了処理中: 到着した結果は捨てる
    guint scan_gen;          // 世代。古いジョブの進捗/結果を捨てるために使う
    gboolean pending_scan;   // busy 中に来た再スキャン要求
    gboolean pending_no_cache;
    gboolean cache_dirty;
    gint64 last_cache_save_us;

    StatsChangedFn changed_cb;
    gpointer changed_data;
};

static gint64 bucket_tokens(const Bucket *b) {
    return b->input + b->output + b->cw5 + b->cw1 + b->cread;
}

static void notify_changed(Stats *s) {
    if (s->changed_cb) s->changed_cb(s->changed_data);
}

// ---- FNV-1a 64 -------------------------------------------------------------
static guint64 fnv1a64(const void *data, gsize len) {
    guint64 h = 0xcbf29ce484222325ULL;
    const guint8 *p = data;
    for (gsize i = 0; i < len; i++) {
        h ^= (guint64)p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

// consumed 直前の最大 512 バイトのハッシュ。サイズと mtime が同じまま中身を
// 書き換えられた場合や、追記だと思った前半が実は書き換わっていた場合を検知する。
static guint64 tail_hash_of(FILE *f, gint64 consumed) {
    if (consumed <= 0 || !f) return 0;
    gint64 n = MIN((gint64)TAIL_BYTES, consumed);
    if (fseeko(f, (off_t)(consumed - n), SEEK_SET) != 0) return 0;
    guint8 buf[TAIL_BYTES];
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) return 0;
    return fnv1a64(buf, (gsize)n);
}

static guint64 tail_hash_path(const char *path, gint64 consumed) {
    if (consumed <= 0) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    guint64 h = tail_hash_of(f, consumed);
    fclose(f);
    return h;
}

// ---- 時刻 ------------------------------------------------------------------
// ISO8601 (yyyy-MM-ddTHH:mm:ss[.fff][Z|±HH:MM]) を UTC エポック秒へ。失敗時 NAN。
// mac 版 Stats.swift の parseEpoch と同じ解釈をする（Z/無指定は UTC 扱い）。
static int iso_num(const char *b, gsize len, gsize i, gsize n) {
    if (i + n > len) return -1;
    int v = 0;
    for (gsize k = i; k < i + n; k++) {
        unsigned char c = (unsigned char)b[k];
        if (c < '0' || c > '9') return -1;
        v = v * 10 + (c - '0');
    }
    return v;
}

// Howard Hinnant の days_from_civil。1970-01-01 からの日数。
static gint64 days_from_civil(int y, int m, int d) {
    int yy = y - (m <= 2 ? 1 : 0);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    int yoe = yy - era * 400;                                    // [0, 399]
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;    // [0, 365]
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;             // [0, 146096]
    return (gint64)era * 146097 + doe - 719468;
}

static void civil_from_days(gint64 z0, int *y, int *m, int *d) {
    gint64 z = z0 + 719468;
    gint64 era = (z >= 0 ? z : z - 146096) / 146097;
    gint64 doe = z - era * 146097;
    gint64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    gint64 yy = yoe + era * 400;
    gint64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    gint64 mp = (5 * doy + 2) / 153;
    gint64 dd = doy - (153 * mp + 2) / 5 + 1;
    gint64 mm = mp + (mp < 10 ? 3 : -9);
    *y = (int)(yy + (mm <= 2 ? 1 : 0));
    *m = (int)mm;
    *d = (int)dd;
}

static double parse_epoch(const char *b, gsize len) {
    if (len < 19) return NAN;
    int y = iso_num(b, len, 0, 4);
    int mo = iso_num(b, len, 5, 2);
    int d = iso_num(b, len, 8, 2);
    int h = iso_num(b, len, 11, 2);
    int mi = iso_num(b, len, 14, 2);
    int se = iso_num(b, len, 17, 2);
    if (y < 0 || mo < 0 || d < 0 || h < 0 || mi < 0 || se < 0) return NAN;
    if (b[4] != '-' || b[7] != '-' || (b[10] != 'T' && b[10] != ' ') ||
        b[13] != ':' || b[16] != ':') return NAN;

    // 値域を検査する。壊れた 1 行の timestamp("9999-99-99T99:99:99Z" など)が lastActivity を
    // 乗っ取り、日別グラフに幻の日を作るのを防ぐ。60 秒は閏秒。
    if (y < 1970 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        h > 23 || mi > 59 || se > 60) return NAN;

    gsize i = 19;
    double frac = 0.0;
    if (i < len && b[i] == '.') {            // 小数秒
        i++;
        double scale = 0.1;
        while (i < len && b[i] >= '0' && b[i] <= '9') {
            frac += (b[i] - '0') * scale;
            scale /= 10;
            i++;
        }
    }

    int tz_offset = 0;                        // 秒。Z/無指定は UTC 扱い。
    if (i < len && (b[i] == '+' || b[i] == '-')) {
        int sign = (b[i] == '-') ? -1 : 1;
        int oh = iso_num(b, len, i + 1, 2);
        if (oh < 0) return NAN;
        int om;
        if (i + 4 < len && b[i + 3] == ':') om = iso_num(b, len, i + 4, 2);
        else om = iso_num(b, len, i + 3, 2);
        if (om < 0) om = 0;
        tz_offset = sign * (oh * 3600 + om * 60);
    }

    gint64 days = days_from_civil(y, mo, d);
    return (double)(days * 86400 + h * 3600 + mi * 60 + se) + frac - (double)tz_offset;
}

// UTC エポック秒 -> ローカル日付の通し番号（1970-01-01 を 0 とする）。
// その瞬間の実効 GMT オフセット(localtime_r の tm_gmtoff)を使うので DST も正しい。
// オフセットは 15 分バケットで memo する（実在する UTC オフセットも DST の切替時刻も
// 15 分の倍数なので、バケット内でオフセットが変わることはない）。
static gint64 local_day_index(double epoch, GHashTable *off_cache) {
    gint64 bucket = (gint64)floor(epoch / 900.0);
    gpointer key = GSIZE_TO_POINTER((gsize)bucket);
    gpointer v;
    long off;
    if (g_hash_table_lookup_extended(off_cache, key, NULL, &v)) {
        off = (long)GPOINTER_TO_SIZE(v);
    } else {
        time_t t = (time_t)floor(epoch);
        struct tm lt;
        memset(&lt, 0, sizeof(lt));
        localtime_r(&t, &lt);
        off = lt.tm_gmtoff;
        g_hash_table_insert(off_cache, key, GSIZE_TO_POINTER((gsize)off));
    }
    return (gint64)floor((epoch + (double)off) / 86400.0);
}

// ローカル日付の通し番号 -> "yyyy-MM-dd"。日付は高々 371 種類なので memo する。
static const char *day_key_string(gint64 di, GHashTable *cache) {
    gpointer key = GSIZE_TO_POINTER((gsize)di);
    const char *hit = g_hash_table_lookup(cache, key);
    if (hit) return hit;
    int y, m, d;
    civil_from_days(di, &y, &m, &d);
    char *s = g_strdup_printf("%04d-%02d-%02d", y, m, d);
    g_hash_table_insert(cache, key, s);
    return s;
}

static char *iso_now(void) {
    GDateTime *dt = g_date_time_new_now_utc();
    char *frac = g_date_time_format(dt, "%Y-%m-%dT%H:%M:%S");
    char *out = g_strdup_printf("%s.%03dZ", frac, g_date_time_get_microsecond(dt) / 1000);
    g_free(frac);
    g_date_time_unref(dt);
    return out;
}

// ---- Row / FileState の解放 ------------------------------------------------
static void row_clear(gpointer p) {
    Row *r = p;
    g_free(r->id);
    g_free(r->model);
    g_free(r->ts);
}

static GArray *rows_new(void) {
    GArray *a = g_array_new(FALSE, FALSE, sizeof(Row));
    g_array_set_clear_func(a, row_clear);
    return a;
}

static void file_state_free(gpointer p) {
    FileState *fs = p;
    if (!fs) return;
    g_free(fs->path);
    g_free(fs->rel);
    g_free(fs->project);
    g_free(fs->skey);
    if (fs->rows) g_array_free(fs->rows, TRUE);
    if (fs->cwds) g_ptr_array_free(fs->cwds, TRUE);
    g_free(fs);
}

// ---- 料金表 ----------------------------------------------------------------
static void price_for(Stats *s, const char *model, double *in_p, double *out_p) {
    for (guint i = 0; i < s->pricing->len; i++) {
        const PriceEntry *e = &g_array_index(s->pricing, PriceEntry, i);
        if (g_strcmp0(model, e->key) == 0 || g_str_has_prefix(model, e->key)) {
            *in_p = e->in_p;
            *out_p = e->out_p;
            return;
        }
    }
    *in_p = 5;  // フォールバック
    *out_p = 25;
}

static void price_entry_clear(gpointer p) {
    PriceEntry *e = p;
    g_free(e->key);
    e->key = NULL;
}

static void pricing_set_defaults(Stats *s) {
    g_array_set_size(s->pricing, 0); // clear_func が既存 key を解放
    for (gsize i = 0; i < G_N_ELEMENTS(DEFAULT_PRICING); i++) {
        PriceEntry e = { g_strdup(DEFAULT_PRICING[i].key),
                         DEFAULT_PRICING[i].in_p, DEFAULT_PRICING[i].out_p };
        g_array_append_val(s->pricing, e);
    }
}

// JSON オブジェクトから数値メンバを double で取得（int でも double でも可）
static double get_double(JsonObject *obj, const char *name) {
    if (!json_object_has_member(obj, name)) return 0;
    JsonNode *n = json_object_get_member(obj, name);
    if (!JSON_NODE_HOLDS_VALUE(n)) return 0;
    GType t = json_node_get_value_type(n);
    if (t == G_TYPE_INT64) return (double)json_node_get_int(n);
    if (t == G_TYPE_DOUBLE) return json_node_get_double(n);
    return 0;
}

static gboolean pricing_set_from_array(Stats *s, JsonArray *arr) {
    if (!arr) return FALSE;
    guint n = json_array_get_length(arr);
    GArray *tmp = g_array_new(FALSE, FALSE, sizeof(PriceEntry));
    for (guint i = 0; i < n; i++) {
        JsonNode *node = json_array_get_element(arr, i);
        if (!node || !JSON_NODE_HOLDS_OBJECT(node)) continue;
        JsonObject *o = json_node_get_object(node);
        const char *key = json_object_get_string_member_with_default(o, "key", NULL);
        if (!key || !*key) continue;
        PriceEntry e = { g_strdup(key), get_double(o, "in"), get_double(o, "out") };
        g_array_append_val(tmp, e);
    }
    if (tmp->len == 0) { g_array_free(tmp, TRUE); return FALSE; }

    g_array_set_size(s->pricing, 0); // clear_func が既存 key を解放
    for (guint i = 0; i < tmp->len; i++) {
        PriceEntry *e = &g_array_index(tmp, PriceEntry, i);
        g_array_append_val(s->pricing, *e); // key の所有権を移譲
    }
    g_array_free(tmp, TRUE);
    return TRUE;
}

static void add_pricing_array(JsonBuilder *b, Stats *s) {
    json_builder_begin_array(b);
    for (guint i = 0; i < s->pricing->len; i++) {
        const PriceEntry *e = &g_array_index(s->pricing, PriceEntry, i);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "key"); json_builder_add_string_value(b, e->key);
        json_builder_set_member_name(b, "in");  json_builder_add_double_value(b, e->in_p);
        json_builder_set_member_name(b, "out"); json_builder_add_double_value(b, e->out_p);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
}

// ---- 設定ファイル(config.json)の読み書き ----------------------------------
static void load_config(Stats *s) {
    if (!g_file_test(s->config_path, G_FILE_TEST_EXISTS)) return;
    JsonParser *p = json_parser_new();
    if (json_parser_load_from_file(p, s->config_path, NULL)) {
        JsonNode *rn = json_parser_get_root(p);
        if (rn && JSON_NODE_HOLDS_OBJECT(rn)) {
            JsonObject *o = json_node_get_object(rn);
            // CLAUDE_PROJECTS_DIR が指定されているときは config.json で上書きしない。
            // 上書きすると、パリティ検証が意図したディレクトリではなく実データを見てしまい、
            // 「一致した」という結果自体が無意味になる。
            const char *env_dir = g_getenv("CLAUDE_PROJECTS_DIR");
            const char *pd = json_object_get_string_member_with_default(o, "projectsDir", NULL);
            if ((!env_dir || !*env_dir) && pd && *pd) {
                g_free(s->projects_dir);
                s->projects_dir = g_strdup(pd);
            }
            if (json_object_has_member(o, "intervalMs")) {
                JsonNode *iv = json_object_get_member(o, "intervalMs");
                if (JSON_NODE_HOLDS_VALUE(iv))
                    s->interval_ms = CLAMP((int)json_node_get_int(iv), 500, 600000);
            }
            if (json_object_has_member(o, "pricing")) {
                JsonNode *pr = json_object_get_member(o, "pricing");
                if (JSON_NODE_HOLDS_ARRAY(pr))
                    pricing_set_from_array(s, json_node_get_array(pr)); // 空なら既定のまま
            }
            if (json_object_has_member(o, "ui")) {
                JsonNode *un = json_object_get_member(o, "ui");
                if (un && JSON_NODE_HOLDS_OBJECT(un)) {
                    if (s->ui) json_node_free(s->ui);
                    s->ui = json_node_copy(un);
                }
            }
        }
    }
    g_object_unref(p);
}

static void save_config(Stats *s) {
    char *dir = g_path_get_dirname(s->config_path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);

    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "projectsDir"); json_builder_add_string_value(b, s->projects_dir);
    json_builder_set_member_name(b, "intervalMs");  json_builder_add_int_value(b, s->interval_ms);
    json_builder_set_member_name(b, "pricing");     add_pricing_array(b, s);
    if (s->ui) {
        json_builder_set_member_name(b, "ui");
        json_builder_add_value(b, json_node_copy(s->ui)); // add_value が複製の所有権を取る
    }
    json_builder_end_object(b);

    JsonGenerator *gen = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_to_file(gen, s->config_path, NULL);
    json_node_free(root);
    g_object_unref(gen);
    g_object_unref(b);
}

// ---- ファイル列挙 ----------------------------------------------------------
//
// 走査順は (プロジェクトフォルダ名, フォルダ内の相対パス) の UTF-8 バイト昇順に固定する
// （= scripts/ref_merge.py が「ディレクトリを sorted、その中のファイルを sorted」で採る
// 2 段の順序）。重複排除が message.id の先勝ちで、重複コピー間で usage が食い違う ID が
// あるため、走査順は表示される金額を左右する。OS の列挙順(readdir)に任せてはならない。
//
// フルパスを平坦にソートしてもいけない。フォルダ名が別のフォルダ名の接頭辞になっている
// 場合(例: `-x-mermaid-local-editor` と `-x-mermaid-local-editor--claude-worktrees-…`)、
// 共通接頭辞の次のバイトが区切りの `/`(0x2F) と `-`(0x2D) になり、`-` の方が小さいので
// worktree 側が先に来てしまう。フォルダと相対パスを NUL(0x00、パスに出現しえない)で
// 区切った鍵にすれば 2 段ソートと一致する。
static guint8 *sort_key_of(const char *rel, gsize *out_len) {
    gsize n = strlen(rel);
    guint8 *k = g_malloc(n + 1);
    gsize j = 0;
    gboolean seen_slash = FALSE;
    for (gsize i = 0; i < n; i++) {
        guint8 c = (guint8)rel[i];
        if (c == '/' && !seen_slash) { seen_slash = TRUE; k[j++] = 0x00; continue; }
        k[j++] = c;
    }
    if (!seen_slash) k[j++] = 0x00;   // フォルダ直下に無いファイル(通常は無い)
    *out_len = j;
    return k;
}

static gint file_cmp(gconstpointer a, gconstpointer b) {
    const FileState *x = *(FileState *const *)a;
    const FileState *y = *(FileState *const *)b;
    gsize n = MIN(x->skey_len, y->skey_len);
    int c = n ? memcmp(x->skey, y->skey, n) : 0;
    if (c) return c;
    return (x->skey_len > y->skey_len) - (x->skey_len < y->skey_len);
}

static char *project_of_rel(const char *rel) {
    const char *slash = strchr(rel, '/');
    return slash ? g_strndup(rel, (gsize)(slash - rel)) : g_strdup(rel);
}

// projects_dir 配下の *.jsonl を列挙し、size/mtime も取る（進捗バーの分母になる）。
// 全 4,875 ファイルの stat スイープは最速のパースより 2 桁安い。
static GPtrArray *enumerate_files(const char *root) {
    GPtrArray *out = g_ptr_array_new_with_free_func(file_state_free);
    GPtrArray *stack = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(stack, g_strdup(""));   // root からの相対ディレクトリ

    while (stack->len > 0) {
        char *rel_dir = g_ptr_array_steal_index(stack, stack->len - 1);
        char *dir = *rel_dir ? g_build_filename(root, rel_dir, NULL) : g_strdup(root);
        DIR *dp = opendir(dir);
        if (!dp) { g_free(dir); g_free(rel_dir); continue; }

        struct dirent *ent;
        while ((ent = readdir(dp))) {
            const char *name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
                continue;

            char *child = g_build_filename(dir, name, NULL);
            char *child_rel = *rel_dir ? g_strdup_printf("%s/%s", rel_dir, name) : g_strdup(name);

            gboolean is_dir = FALSE, known = FALSE;
#ifdef DT_DIR
            if (ent->d_type == DT_DIR) { is_dir = TRUE; known = TRUE; }
            else if (ent->d_type != DT_UNKNOWN) { is_dir = FALSE; known = TRUE; }
#endif
            // d_type を埋めない FS がある（DT_UNKNOWN）。そこで打ち切るとプロジェクトフォルダを
            // 丸ごと見落とすので、確かめてから降りる。判定は lstat で行う。stat だとリンク先を
            // 見てしまい、親を指すシンボリックリンクで列挙が無限に潜る。
            if (!known) {
                struct stat lst;
                if (lstat(child, &lst) == 0 && S_ISDIR(lst.st_mode)) is_dir = TRUE;
            }
            if (is_dir) {
                g_ptr_array_add(stack, child_rel);   // 所有権を移す
                g_free(child);
                continue;
            }
            if (!g_str_has_suffix(name, ".jsonl")) {
                g_free(child);
                g_free(child_rel);
                continue;
            }
            struct stat st;
            if (stat(child, &st) != 0 || !S_ISREG(st.st_mode)) {
                g_free(child);
                g_free(child_rel);
                continue;
            }
            FileState *fs = g_new0(FileState, 1);
            fs->path = child;                       // 所有権を移す
            fs->rel = child_rel;                    // 所有権を移す
            fs->project = project_of_rel(child_rel);
            fs->skey = sort_key_of(child_rel, &fs->skey_len);
            fs->size = (gint64)st.st_size;
            fs->mtime_ns = (gint64)CTM_MTIMESPEC(st).tv_sec * 1000000000
                         + (gint64)CTM_MTIMESPEC(st).tv_nsec;
            g_ptr_array_add(out, fs);
        }
        closedir(dp);
        g_free(dir);
        g_free(rel_dir);
    }
    g_ptr_array_free(stack, TRUE);
    g_ptr_array_sort(out, file_cmp);
    return out;
}

// ---- パース（共有状態に触らない。ワーカスレッドから並列に呼んでよい）--------
//
// 前置フィルタの健全性: バイト列 `"usage"`(引用符込み 7 バイト)は JSON 文字列の内側には
// 出現しえない。文字列中の `"` は `\"` にエスケープされるからである。よってこの 7 バイトを
// 含まない行に usage キーは存在しえず、JSON パースを省いてよい。経験則ではなく健全性の
// 議論である。実コーパスではこれによりパーサに渡るバイトが 69% 減る。
//
// 同じ論法で `"cwd":"` もバイト列のまま安全に抽出できる。実コーパス 345,120 行で
// バイト抽出器の結果は JSON パース結果と完全一致した（不一致 0）。cwd は集計可否・dedup と
// 独立に全行種から拾う必要がある（23 ファイルが複数の cwd を持つ）ため、usage 前置フィルタに
// 相乗りさせてはならない。
static const char USAGE_PAT[] = "\"usage\"";
static const char CWD_PAT[] = "\"cwd\"";

// ワーカスレッドごとに 1 つ持つ作業領域。JsonParser を 1 行ごとに作ると 33 万回の
// GObject 生成になるので、スレッドで 1 個を使い回す。
typedef struct {
    JsonParser *parser;
    char *buf;          // READ_CHUNK
    GByteArray *carry;  // チャンク境界をまたぐ未完行
} ParseCtx;

static void parse_ctx_free(gpointer p) {
    ParseCtx *c = p;
    if (!c) return;
    if (c->parser) g_object_unref(c->parser);
    g_free(c->buf);
    if (c->carry) g_byte_array_free(c->carry, TRUE);
    g_free(c);
}

static GPrivate parse_ctx_key = G_PRIVATE_INIT(parse_ctx_free);

static ParseCtx *parse_ctx_get(void) {
    ParseCtx *c = g_private_get(&parse_ctx_key);
    if (!c) {
        c = g_new0(ParseCtx, 1);
        c->parser = json_parser_new();
        c->buf = g_malloc(READ_CHUNK);
        c->carry = g_byte_array_new();
        g_private_set(&parse_ctx_key, c);
    }
    return c;
}

static inline gboolean is_json_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// キー `"cwd"` を探し、その後ろが「空白* : 空白* "」であることを確かめてから値を取り出す。
//
// 実データ(Claude Code)はコロンの後ろに空白を置かないコンパクト JSON だが、JSON 仕様では
// 空白を挟めるので `"cwd":"` という 7 バイトを決め打ちにはできない。書き出し側が
// `"cwd": "..."` に変わった瞬間、cwd を静かに取りこぼしてプロジェクト名がエンコード済み
// フォルダ名に化け、移動統合も壊れる。
//
// `"cwd"` が値として現れること（例: {"key":"cwd"}）もありうるので、キーの形をしていない
// 出現は読み飛ばして次を探す。
//
// エスケープを含まない普通のパス(実データのほぼ全部)はバイトのまま複製し、含む場合だけ
// JSON としてデコードする（\uXXXX 等を自前で解釈しない）。
static char *extract_cwd(ParseCtx *ctx, const char *line, gsize len) {
    gsize from = 0;
    while (from < len) {
        const char *p = mem_find(line + from, len - from, CWD_PAT, sizeof(CWD_PAT) - 1);
        if (!p) return NULL;
        gsize i = (gsize)(p - line) + sizeof(CWD_PAT) - 1;
        from = i;                                  // 次の探索開始位置

        while (i < len && is_json_space(line[i])) i++;
        if (i >= len || line[i] != ':') continue;  // キーではない
        i++;
        while (i < len && is_json_space(line[i])) i++;
        if (i >= len || line[i] != '"') continue;  // 値が文字列ではない
        i++;

        gsize start = i;
        gboolean esc = FALSE;
        while (i < len) {
            char c = line[i];
            if (c == '\\') {
                if (i + 1 >= len) return NULL;
                esc = TRUE;
                i += 2;
                continue;
            }
            if (c == '"') break;
            i++;
        }
        if (i >= len) return NULL;                 // 閉じ引用符が無い = 壊れた行
        if (!esc) return g_strndup(line + start, i - start);

        char *wrapped = g_strdup_printf("{\"c\":\"%.*s\"}", (int)(i - start), line + start);
        char *out = NULL;
        if (json_parser_load_from_data(ctx->parser, wrapped, -1, NULL)) {
            JsonNode *rn = json_parser_get_root(ctx->parser);
            if (rn && JSON_NODE_HOLDS_OBJECT(rn)) {
                const char *v = json_object_get_string_member_with_default(
                    json_node_get_object(rn), "c", NULL);
                if (v) out = g_strdup(v);
            }
        }
        g_free(wrapped);
        return out;
    }
    return NULL;
}

static gint64 get_int(JsonObject *obj, const char *name) {
    if (!json_object_has_member(obj, name)) return 0;
    JsonNode *n = json_object_get_member(obj, name);
    if (!JSON_NODE_HOLDS_VALUE(n)) return 0;
    // 浮動小数点として格納された値(100.0 / 1e5)は集計対象外にする。参照実装は
    // JSON の整数以外を 0 とみなすので、それに合わせる。json_node_get_int は
    // double を int へ丸めて課金してしまうため、型を明示的に確認する。
    if (json_node_get_value_type(n) != G_TYPE_INT64) return 0;
    gint64 v = json_node_get_int(n);
    // トークン数として妥当なのは「0 以上・int64 に収まる整数」だけ。
    // json-glib は範囲外(例: 2^63)を INT64_MAX に飽和させるので、値だけ見ると正に
    // 見えてしまう。そのまま合計するとオーバーフローするため、飽和値も 0 に落とす。
    // Swift・C#・参照実装も同じ判断で一致させている。
    if (v < 0) return 0;
    if ((double)v >= 9.223372036854776e18) return 0;   // 2^63 以上(飽和)を弾く
    return v;
}

static char *dup_or_null(const char *s) {
    return (s && *s) ? g_strdup(s) : NULL;
}

// パース済みの 1 行から、集計に必要な事実だけを抜き出す。コストはここでは計算しない。
static gboolean extract_row(JsonObject *root, Row *out) {
    if (g_strcmp0(json_object_get_string_member_with_default(root, "type", ""), "assistant") != 0)
        return FALSE;
    if (!json_object_has_member(root, "message")) return FALSE;
    JsonNode *mn = json_object_get_member(root, "message");
    if (!JSON_NODE_HOLDS_OBJECT(mn)) return FALSE;
    JsonObject *msg = json_node_get_object(mn);

    if (!json_object_has_member(msg, "usage")) return FALSE;
    JsonNode *un = json_object_get_member(msg, "usage");
    if (!JSON_NODE_HOLDS_OBJECT(un)) return FALSE;
    JsonObject *usage = json_node_get_object(un);

    const char *model = json_object_get_string_member_with_default(msg, "model", NULL);
    if (!model || !*model || g_strcmp0(model, "<synthetic>") == 0) return FALSE;

    gint64 cread = get_int(usage, "cache_read_input_tokens");
    gint64 ccreate = get_int(usage, "cache_creation_input_tokens");
    gint64 w5 = 0, w1 = 0;
    if (json_object_has_member(usage, "cache_creation") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(usage, "cache_creation"))) {
        JsonObject *cc = json_object_get_object_member(usage, "cache_creation");
        w5 = get_int(cc, "ephemeral_5m_input_tokens");
        w1 = get_int(cc, "ephemeral_1h_input_tokens");
    } else {
        w5 = ccreate;
    }

    const char *ts = json_object_get_string_member_with_default(root, "timestamp", NULL);
    memset(out, 0, sizeof(*out));
    out->id = dup_or_null(json_object_get_string_member_with_default(msg, "id", NULL));
    out->model = g_strdup(model);
    out->ts = dup_or_null(ts);
    out->epoch = out->ts ? parse_epoch(out->ts, strlen(out->ts)) : NAN;
    out->input = get_int(usage, "input_tokens");
    out->output = get_int(usage, "output_tokens");
    out->cw5 = w5;
    out->cw1 = w1;
    out->cread = cread;
    return TRUE;
}

// 改行で終わっていない末尾の行が、完全な JSON オブジェクトとして読めるか。
static gboolean is_json_object_line(ParseCtx *ctx, const char *line, gsize len) {
    gboolean has_content = FALSE;
    for (gsize i = 0; i < len; i++)
        if (!is_json_space(line[i])) { has_content = TRUE; break; }
    if (!has_content) return FALSE;
    if (!json_parser_load_from_data(ctx->parser, line, (gssize)len, NULL)) return FALSE;
    JsonNode *rn = json_parser_get_root(ctx->parser);
    return rn && JSON_NODE_HOLDS_OBJECT(rn);
}

// 生バイトの 1 行を処理して rows / cwds に積む。
static void process_line(ParseCtx *ctx, const char *line, gsize len,
                         GArray *rows, GPtrArray *cwds) {
    // 空行・空白のみの行を生バイトで弾く
    gboolean has_content = FALSE;
    for (gsize i = 0; i < len; i++) {
        char c = line[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') { has_content = TRUE; break; }
    }
    if (!has_content) return;

    char *cwd = extract_cwd(ctx, line, len);
    if (cwd) {
        if (*cwd) {
            gboolean dup = FALSE;
            for (guint i = 0; i < cwds->len; i++)
                if (g_strcmp0(g_ptr_array_index(cwds, i), cwd) == 0) { dup = TRUE; break; }
            if (!dup) g_ptr_array_add(cwds, cwd); else g_free(cwd);
        } else {
            g_free(cwd);
        }
    }

    if (!mem_find(line, len, USAGE_PAT, sizeof(USAGE_PAT) - 1)) return;
    if (!json_parser_load_from_data(ctx->parser, line, (gssize)len, NULL)) return;
    JsonNode *rn = json_parser_get_root(ctx->parser);
    if (!rn || !JSON_NODE_HOLDS_OBJECT(rn)) return;

    Row row;
    if (extract_row(json_node_get_object(rn), &row)) g_array_append_val(rows, row);
}

// offset 以降を 1MiB ずつストリーミングで読み、rows / cwds / consumed / tail_hash を埋める。
// 旧実装はファイル全体を g_malloc で丸読みし、1 行ごとに g_strndup + JsonParser 生成を
// していた（33.8 万回の GObject 生成）。
//
// 開けなかった場合は FALSE を返す。呼び出し側はその状態を記録してはならない
// （consumed=0 の状態を (size, mtime) と組にして残すと、次回起動でそれが再利用され、
// 中身のあるファイルを永久に空として扱う）。
static gboolean parse_file(const char *path, gint64 offset, gint64 *consumed, guint64 *tail,
                           GArray *rows, GPtrArray *cwds) {
    *consumed = 0;
    *tail = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return FALSE;
    if (offset > 0 && fseeko(f, (off_t)offset, SEEK_SET) != 0) { fclose(f); return FALSE; }

    ParseCtx *ctx = parse_ctx_get();
    g_byte_array_set_size(ctx->carry, 0);
    gint64 total_read = 0;

    for (;;) {
        size_t n = fread(ctx->buf, 1, READ_CHUNK, f);
        if (n == 0) break;
        total_read += (gint64)n;

        gsize start = 0;
        while (start < n) {
            const char *nl = memchr(ctx->buf + start, '\n', n - start);
            if (!nl) break;
            gsize end = (gsize)(nl - ctx->buf);
            if (ctx->carry->len == 0) {
                process_line(ctx, ctx->buf + start, end - start, rows, cwds);
            } else {
                g_byte_array_append(ctx->carry, (const guint8 *)ctx->buf + start, (guint)(end - start));
                process_line(ctx, (const char *)ctx->carry->data, ctx->carry->len, rows, cwds);
                g_byte_array_set_size(ctx->carry, 0);
            }
            start = end + 1;
        }
        if (start < n)
            g_byte_array_append(ctx->carry, (const guint8 *)ctx->buf + start, (guint)(n - start));
        if (n < READ_CHUNK) break;
    }

    // 末尾が改行で終わっていないファイル。クラッシュしたセッションは「完全な 1 行だけ書いて
    // 改行を書けずに死んだ」状態を残す。それを常に捨てると、そのメッセージは永久に失われる。
    //
    // 完全な JSON オブジェクトとして読めるなら 1 行として処理し、消費位置もそこまで進める。
    // 読めなければ書きかけとみなして次回へ持ち越す（書きかけの JSON はまず妥当にならない）。
    // 直後に書き手が改行と次の行を追記した場合、次回はその改行から読み始めることになり、
    // 空行として無視されるだけなので二重計上は起きない。
    if (ctx->carry->len > 0 &&
        is_json_object_line(ctx, (const char *)ctx->carry->data, ctx->carry->len)) {
        process_line(ctx, (const char *)ctx->carry->data, ctx->carry->len, rows, cwds);
        g_byte_array_set_size(ctx->carry, 0);
    }

    // 完全行のバイト数 = 読んだ総量 - 持ち越した未完行。
    // 旧実装はここでデコード後の文字列を再エンコードした長さを使っていたため、不正な
    // UTF-8 が U+FFFD(3 バイト)に化けるとオフセットが実データを飛び越え、以後その
    // ファイルへの追記を永久に取りこぼしていた。
    gint64 c = total_read - (gint64)ctx->carry->len;
    if (c < 0) c = 0;
    *consumed = c;
    // 次回の検証用に、ファイル先頭から数えた消費位置の直前 512B をハッシュしておく
    // （ワーカ内で済ませる。畳み込み側でやると 4,875 回のファイルオープンが直列に並ぶ）。
    *tail = tail_hash_of(f, offset + c);
    g_byte_array_set_size(ctx->carry, 0);
    fclose(f);
    return TRUE;
}

// ---- 永続キャッシュ --------------------------------------------------------
//
// ファイル単位の「集計値」はキャッシュできない。寄与行の 63.5% がファイルを跨いだ
// 重複 ID なので、per-file の合計を足すと二重計上する（約 2.7 倍）。保存するのは合計では
// なく、身元(message.id)を持つ Row 列である。
//
// キャッシュは導出物であって真実の源ではない。スキーマ版・サイズ・mtime・末尾ハッシュの
// いずれかの検証に失敗したら黙って捨て、そのファイルを読み直す。
//
// 書式（3 言語で JSON パーサ無しに読み書きできるタブ区切り。mac 版と同一）:
//   #CTMR<TAB><schemaVersion>
//   F<TAB>relPath<TAB>size<TAB>mtimeNs<TAB>consumed<TAB>tailHash<TAB>cwdCount<TAB>rowCount
//   C<TAB>cwd                                                        (cwdCount 行)
//   R<TAB>id<TAB>model<TAB>ts<TAB>in<TAB>out<TAB>cw5<TAB>cw1<TAB>cread  (rowCount 行)
// `\` `\t` `\n` `\r` はエスケープする。NULL は `\N`（実データからは生成されえない）。
typedef struct {
    gint64 size, mtime_ns, consumed;
    guint64 tail_hash;
    GPtrArray *cwds;
    GArray *rows;
} CacheEntry;

static void cache_entry_free(gpointer p) {
    CacheEntry *c = p;
    if (!c) return;
    if (c->cwds) g_ptr_array_free(c->cwds, TRUE);
    if (c->rows) g_array_free(c->rows, TRUE);
    g_free(c);
}

static char *cache_file_path(const char *config_path, const char *dir) {
    char *base = g_path_get_dirname(config_path);
    char *key = g_strdup_printf("%016llx", (unsigned long long)fnv1a64(dir, strlen(dir)));
    char *name = g_strdup_printf("%s.txt", key);
    char *out = g_build_filename(base, "cache", name, NULL);
    g_free(base); g_free(key); g_free(name);
    return out;
}

static void append_escaped(GString *g, const char *s) {
    if (!s) { g_string_append(g, "\\N"); return; }
    const char *p = s;
    const char *run = s;
    for (; *p; p++) {
        const char *rep = NULL;
        switch (*p) {
            case '\\': rep = "\\\\"; break;
            case '\t': rep = "\\t"; break;
            case '\n': rep = "\\n"; break;
            case '\r': rep = "\\r"; break;
            default: continue;
        }
        if (p > run) g_string_append_len(g, run, p - run);
        g_string_append(g, rep);
        run = p + 1;
    }
    if (p > run) g_string_append_len(g, run, p - run);
}

// `\N` は NULL。それ以外はエスケープを戻した文字列。
static char *unescape_field(const char *b, gsize len) {
    if (len == 2 && b[0] == '\\' && b[1] == 'N') return NULL;
    if (!memchr(b, '\\', len)) return g_strndup(b, len);
    GString *g = g_string_sized_new(len);
    for (gsize i = 0; i < len; i++) {
        if (b[i] != '\\') { g_string_append_c(g, b[i]); continue; }
        if (++i >= len) break;
        switch (b[i]) {
            case '\\': g_string_append_c(g, '\\'); break;
            case 't':  g_string_append_c(g, '\t'); break;
            case 'n':  g_string_append_c(g, '\n'); break;
            case 'r':  g_string_append_c(g, '\r'); break;
            default:   g_string_append_c(g, b[i]); break;
        }
    }
    return g_string_free(g, FALSE);
}

// 壊れた/細工されたキャッシュに巨大な数値が入っていても、桁あふれさせてはならない。
// C の符号付き整数のオーバーフローは未定義動作であり、クラッシュより悪い（最適化器が
// 検査ごと消しうる）。あふれを検出したら FALSE を返し、キャッシュ全体を捨ててフルスキャンへ
// 落ちる。負の最小値(INT64_MIN)は表現しない: キャッシュに現れる値はサイズ・mtime・件数で、
// そこまで振り切れた値は正当なキャッシュではない。
static gboolean parse_i64(const char *b, gsize len, gint64 *out) {
    if (len == 0) return FALSE;
    gsize i = 0;
    gboolean neg = FALSE;
    if (b[0] == '-') { neg = TRUE; i = 1; }
    if (i >= len) return FALSE;
    guint64 v = 0;
    for (; i < len; i++) {
        if (b[i] < '0' || b[i] > '9') return FALSE;
        guint64 d = (guint64)(b[i] - '0');
        if (v > ((guint64)G_MAXINT64 - d) / 10) return FALSE;   // v*10 + d > INT64_MAX
        v = v * 10 + d;
    }
    *out = neg ? -(gint64)v : (gint64)v;
    return TRUE;
}

static gboolean parse_u64(const char *b, gsize len, guint64 *out) {
    if (len == 0) return FALSE;
    guint64 v = 0;
    for (gsize i = 0; i < len; i++) {
        if (b[i] < '0' || b[i] > '9') return FALSE;
        guint64 d = (guint64)(b[i] - '0');
        if (v > (G_MAXUINT64 - d) / 10) return FALSE;           // 符号なしは巻き戻るだけだが、
        v = v * 10 + d;                                          // 黙って別の値になるのは同じく害
    }
    *out = v;
    return TRUE;
}

// 16MB を文字列化して split するのではなく、生バイトのまま行とフィールドに切る。
#define MAX_FIELDS 12

typedef struct { const char *p; gsize len; } Field;

// キャッシュ本文を行単位で舐めるカーソル
typedef struct { const char *data; gsize size, pos; } LineCursor;

static gboolean next_line(LineCursor *c, const char **lp, gsize *ll) {
    if (c->pos >= c->size) return FALSE;
    const char *nl = memchr(c->data + c->pos, '\n', c->size - c->pos);
    gsize end = nl ? (gsize)(nl - c->data) : c->size;
    *lp = c->data + c->pos;
    *ll = end - c->pos;
    c->pos = end + 1;
    return TRUE;
}

static guint split_fields(const char *line, gsize len, Field *f) {
    guint n = 0;
    gsize start = 0;
    for (gsize i = 0; i < len && n < MAX_FIELDS - 1; i++) {
        if (line[i] == '\t') {
            f[n].p = line + start; f[n].len = i - start; n++;
            start = i + 1;
        }
    }
    f[n].p = line + start; f[n].len = len - start; n++;
    return n;
}

// 検証に失敗したらキャッシュ全体を捨てて NULL 相当（空テーブル）を返す。
static GHashTable *load_cache(const char *config_path, const char *dir) {
    GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, cache_entry_free);
    char *path = cache_file_path(config_path, dir);
    char *data = NULL;
    gsize size = 0;
    if (!g_file_get_contents(path, &data, &size, NULL) || size < 8) {
        g_free(path);
        g_free(data);
        return out;
    }
    g_free(path);

    gboolean ok = TRUE;
    LineCursor cur = { data, size, 0 };
    Field f[MAX_FIELDS];

    const char *lp = NULL; gsize ll = 0;
    if (!next_line(&cur, &lp, &ll)) ok = FALSE;
    if (ok) {
        guint n = split_fields(lp, ll, f);
        gint64 ver = -1;
        if (n < 2 || f[0].len != 5 || memcmp(f[0].p, "#CTMR", 5) != 0 ||
            !parse_i64(f[1].p, f[1].len, &ver) || ver != CACHE_SCHEMA_VERSION)
            ok = FALSE;
    }

    while (ok && next_line(&cur, &lp, &ll)) {
        if (ll == 0) continue;                     // 末尾の改行が生む空行
        guint n = split_fields(lp, ll, f);
        gint64 fsize, mtime, consumed, cwd_count, row_count;
        guint64 th;
        // 値域も検査する。負の size/consumed はこちらが書いた値ではありえず、そのまま
        // 使うと fseeko や tail_hash の計算が破綻する。件数の負値も同様。
        // consumed > size は正当（stat の直後に書き手が追記すると起こる）なので弾かない。
        if (n < 8 || f[0].len != 1 || f[0].p[0] != 'F' ||
            !parse_i64(f[2].p, f[2].len, &fsize) ||
            !parse_i64(f[3].p, f[3].len, &mtime) ||
            !parse_i64(f[4].p, f[4].len, &consumed) ||
            !parse_u64(f[5].p, f[5].len, &th) ||
            !parse_i64(f[6].p, f[6].len, &cwd_count) ||
            !parse_i64(f[7].p, f[7].len, &row_count) ||
            fsize < 0 || consumed < 0 ||
            cwd_count < 0 || row_count < 0) { ok = FALSE; break; }

        char *rel = unescape_field(f[1].p, f[1].len);
        if (!rel) { ok = FALSE; break; }

        CacheEntry *ce = g_new0(CacheEntry, 1);
        ce->size = fsize; ce->mtime_ns = mtime; ce->consumed = consumed; ce->tail_hash = th;
        ce->cwds = g_ptr_array_new_with_free_func(g_free);
        ce->rows = rows_new();

        for (gint64 i = 0; i < cwd_count && ok; i++) {
            if (!next_line(&cur, &lp, &ll)) { ok = FALSE; break; }
            guint m = split_fields(lp, ll, f);
            if (m < 2 || f[0].len != 1 || f[0].p[0] != 'C') { ok = FALSE; break; }
            char *v = unescape_field(f[1].p, f[1].len);
            if (!v) { ok = FALSE; break; }
            g_ptr_array_add(ce->cwds, v);
        }
        for (gint64 i = 0; i < row_count && ok; i++) {
            if (!next_line(&cur, &lp, &ll)) { ok = FALSE; break; }
            guint m = split_fields(lp, ll, f);
            Row r;
            memset(&r, 0, sizeof(r));
            gint64 in, outp, w5, w1, cr;
            if (m < 9 || f[0].len != 1 || f[0].p[0] != 'R' ||
                !parse_i64(f[4].p, f[4].len, &in) ||
                !parse_i64(f[5].p, f[5].len, &outp) ||
                !parse_i64(f[6].p, f[6].len, &w5) ||
                !parse_i64(f[7].p, f[7].len, &w1) ||
                !parse_i64(f[8].p, f[8].len, &cr)) { ok = FALSE; break; }
            char *model = unescape_field(f[2].p, f[2].len);
            if (!model) { ok = FALSE; break; }
            r.id = unescape_field(f[1].p, f[1].len);
            r.model = model;
            r.ts = unescape_field(f[3].p, f[3].len);
            r.epoch = r.ts ? parse_epoch(r.ts, strlen(r.ts)) : NAN;
            r.input = in; r.output = outp; r.cw5 = w5; r.cw1 = w1; r.cread = cr;
            g_array_append_val(ce->rows, r);
        }

        if (!ok) { cache_entry_free(ce); g_free(rel); break; }
        g_hash_table_insert(out, rel, ce);
    }

    g_free(data);
    if (!ok) {
        g_hash_table_remove_all(out);   // 壊れている: 全体を捨ててフルスキャンへ落ちる
    }
    return out;
}

static void append_i64(GString *g, gint64 v) {
    char b[24];
    int n = g_snprintf(b, sizeof(b), "%" G_GINT64_FORMAT, v);
    g_string_append_len(g, b, n);
}

static void append_u64(GString *g, guint64 v) {
    char b[24];
    int n = g_snprintf(b, sizeof(b), "%" G_GUINT64_FORMAT, v);
    g_string_append_len(g, b, n);
}

static void save_cache(const char *config_path, const char *dir, GPtrArray *files) {
    GString *g = g_string_sized_new(1 << 24);
    g_string_append(g, "#CTMR\t");
    append_i64(g, CACHE_SCHEMA_VERSION);
    g_string_append_c(g, '\n');

    for (guint i = 0; i < files->len; i++) {
        FileState *fs = g_ptr_array_index(files, i);
        guint nc = fs->cwds ? fs->cwds->len : 0;
        guint nr = fs->rows ? fs->rows->len : 0;
        g_string_append(g, "F\t");
        append_escaped(g, fs->rel);
        g_string_append_c(g, '\t'); append_i64(g, fs->size);
        g_string_append_c(g, '\t'); append_i64(g, fs->mtime_ns);
        g_string_append_c(g, '\t'); append_i64(g, fs->consumed);
        g_string_append_c(g, '\t'); append_u64(g, fs->tail_hash);
        g_string_append_c(g, '\t'); append_i64(g, nc);
        g_string_append_c(g, '\t'); append_i64(g, nr);
        g_string_append_c(g, '\n');
        for (guint j = 0; j < nc; j++) {
            g_string_append(g, "C\t");
            append_escaped(g, g_ptr_array_index(fs->cwds, j));
            g_string_append_c(g, '\n');
        }
        for (guint j = 0; j < nr; j++) {
            const Row *r = &g_array_index(fs->rows, Row, j);
            g_string_append(g, "R\t");
            append_escaped(g, r->id);
            g_string_append_c(g, '\t'); append_escaped(g, r->model);
            g_string_append_c(g, '\t'); append_escaped(g, r->ts);
            g_string_append_c(g, '\t'); append_i64(g, r->input);
            g_string_append_c(g, '\t'); append_i64(g, r->output);
            g_string_append_c(g, '\t'); append_i64(g, r->cw5);
            g_string_append_c(g, '\t'); append_i64(g, r->cw1);
            g_string_append_c(g, '\t'); append_i64(g, r->cread);
            g_string_append_c(g, '\n');
        }
    }

    char *path = cache_file_path(config_path, dir);
    char *cdir = g_path_get_dirname(path);
    g_mkdir_with_parents(cdir, 0700);
    // 書き込み失敗は致命的ではない（次回フルスキャンに落ちるだけ）。
    // g_file_set_contents は一時ファイル + アトミック置換で書く。
    g_file_set_contents(path, g->str, (gssize)g->len, NULL);
    g_free(cdir);
    g_free(path);
    g_string_free(g, TRUE);
}

// ---- 畳み込み（メインスレッド専有・正準順序・直列）--------------------------
static Bucket *get_bucket(GHashTable *map, const char *key) {
    Bucket *b = g_hash_table_lookup(map, key);
    if (!b) {
        b = g_new0(Bucket, 1);
        g_hash_table_insert(map, g_strdup(key), b);
    }
    return b;
}

static void apply(Bucket *b, gint64 input, gint64 output, gint64 w5, gint64 w1,
                  gint64 cread, double cost) {
    b->input += input;
    b->output += output;
    b->cw5 += w5;
    b->cw1 += w1;
    b->cread += cread;
    b->cost += cost;
    b->messages += 1;
}

// Claude Code がフォルダ名生成に使う規則: 英数字(ASCII)以外をすべて '-' に。
// Claude Code がフォルダ名生成に使う規則: 英数字(ASCII)以外をすべて '-' に。
//
// バイト単位ではなくコードポイント単位で置換する。日本語などを含むパスでは 1 文字が
// UTF-8 で 3 バイトになるため、バイト単位だと '-' が 3 個並び、実際のフォルダ名と
// 一致しなくなる。すると「真のルート cwd」の判定(encode(cwd) == フォルダ名)が外れ、
// プロジェクト名の表示と移動統合が壊れる。参照実装 scripts/ref_merge.py の
// re.sub(r'[^A-Za-z0-9]', '-', s) は Python の str に対する処理なのでコードポイント単位。
static char *encode_path(const char *s) {
    GString *out = g_string_sized_new(strlen(s));
    const char *p = s;
    while (*p) {
        gunichar c = g_utf8_get_char_validated(p, -1);
        if (c == (gunichar)-1 || c == (gunichar)-2) {   // 不正な UTF-8: 1 バイト進める
            g_string_append_c(out, '-');
            p++;
            continue;
        }
        gboolean alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        g_string_append_c(out, alnum ? (char)c : '-');
        p = g_utf8_next_char(p);
    }
    return g_string_free(out, FALSE);
}

// フォルダの「真のルート cwd」を順序非依存に更新(encode 一致を優先、同条件は辞書順最小)。
static void update_canonical(Stats *s, const char *project, const char *cwd) {
    char *enc = encode_path(cwd);
    gboolean matches = (g_strcmp0(enc, project) == 0);
    g_free(enc);

    const char *cur = g_hash_table_lookup(s->by_project_canonical, project);
    if (!cur) {
        g_hash_table_insert(s->by_project_canonical, g_strdup(project), g_strdup(cwd));
        g_hash_table_insert(s->by_project_canonical_match, g_strdup(project),
                            GINT_TO_POINTER(matches ? 1 : 0));
        return;
    }
    gboolean cur_match =
        GPOINTER_TO_INT(g_hash_table_lookup(s->by_project_canonical_match, project)) != 0;
    if (matches && !cur_match) {
        g_hash_table_insert(s->by_project_canonical, g_strdup(project), g_strdup(cwd));
        g_hash_table_insert(s->by_project_canonical_match, g_strdup(project), GINT_TO_POINTER(1));
    } else if (matches == cur_match && strcmp(cwd, cur) < 0) {
        g_hash_table_insert(s->by_project_canonical, g_strdup(project), g_strdup(cwd));
    }
}

// Row 列から集計バケットを作り直す。正準順序で直列に走らせる。
// ここだけが先勝ち dedup の順序を決める。コストもここで（単価表を見て）計算する。
static void refold(Stats *s) {
    memset(&s->total, 0, sizeof(Bucket));
    g_hash_table_remove_all(s->by_model);
    g_hash_table_remove_all(s->by_project);
    g_hash_table_remove_all(s->by_day);
    g_hash_table_remove_all(s->by_project_canonical);
    g_hash_table_remove_all(s->by_project_canonical_match);
    g_free(s->last_activity);
    s->last_activity = NULL;
    s->last_activity_epoch = -INFINITY;

    // seen_ids は Row が持つ id 文字列を借用する（15 万回の複製を避ける）。
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *off_cache = g_hash_table_new(g_direct_hash, g_direct_equal);
    GHashTable *day_cache = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

    if (s->files) {
        for (guint i = 0; i < s->files->len; i++) {
            FileState *fs = g_ptr_array_index(s->files, i);

            // cwd の捕捉は集計可否・dedup と独立（update_canonical は順序非依存）。
            if (fs->cwds)
                for (guint j = 0; j < fs->cwds->len; j++)
                    update_canonical(s, fs->project, g_ptr_array_index(fs->cwds, j));

            if (!fs->rows || fs->rows->len == 0) continue;
            // プロジェクトのバケットは dedup を勝ち抜いた最初の行まで生成を遅延する。
            // ここで先に get_bucket すると、全行が重複で畳み落とされたファイルでも
            // by_project に空(0 トークン)のエントリが残り、mac/C# が出さない幻の
            // プロジェクト行が現れる。ファイル内で不変なのは変わらない。
            Bucket *pb = NULL;

            for (guint j = 0; j < fs->rows->len; j++) {
                const Row *r = &g_array_index(fs->rows, Row, j);
                if (r->id) {
                    if (g_hash_table_contains(seen, r->id)) continue;   // 先勝ち
                    g_hash_table_add(seen, r->id);
                }
                if (!pb) pb = get_bucket(s->by_project, fs->project);

                double in_p, out_p;
                price_for(s, r->model, &in_p, &out_p);
                double cost =
                    (double)r->input / 1e6 * in_p +
                    (double)r->output / 1e6 * out_p +
                    (double)r->cw5 / 1e6 * in_p * CACHE_WRITE_5M_MULT +
                    (double)r->cw1 / 1e6 * in_p * CACHE_WRITE_1H_MULT +
                    (double)r->cread / 1e6 * in_p * CACHE_READ_MULT;

                apply(&s->total, r->input, r->output, r->cw5, r->cw1, r->cread, cost);
                apply(get_bucket(s->by_model, r->model), r->input, r->output, r->cw5, r->cw1,
                      r->cread, cost);
                apply(pb, r->input, r->output, r->cw5, r->cw1, r->cread, cost);

                if (isfinite(r->epoch)) {
                    // 「最後に処理した行の timestamp」ではなく「timestamp の最大値」。
                    // 前者は走査順に依存する。
                    if (r->epoch > s->last_activity_epoch) {
                        s->last_activity_epoch = r->epoch;
                        g_free(s->last_activity);
                        s->last_activity = g_strdup(r->ts);
                    }
                    gint64 di = local_day_index(r->epoch, off_cache);
                    const char *key = day_key_string(di, day_cache);
                    apply(get_bucket(s->by_day, key), r->input, r->output, r->cw5, r->cw1,
                          r->cread, cost);
                }
            }
        }
    }

    g_hash_table_destroy(seen);
    g_hash_table_destroy(off_cache);
    g_hash_table_destroy(day_cache);
}

static void reindex(Stats *s) {
    g_hash_table_remove_all(s->by_path);
    if (!s->files) return;
    for (guint i = 0; i < s->files->len; i++) {
        FileState *fs = g_ptr_array_index(s->files, i);
        g_hash_table_insert(s->by_path, fs->path, fs);   // キーは FileState が所有
    }
}

// ---- 読み方の判定 ----------------------------------------------------------
//
// 既知の状態（キャッシュ or メモリ）と、今 stat して観測した (size, mtime) から読み方を決める。
// フルスキャンとティックで必ず同じ規則を使う。
//
//   PLAN_REUSE : (size, mtime) が一致 = 変化なし。ファイルを 1 バイトも開かない。
//   PLAN_APPEND: 伸びている。前半が書き換わっていないことを末尾ハッシュで確かめ、追記分だけ読む。
//   PLAN_FULL  : それ以外（縮んだ・同サイズで中身が変わった・末尾ハッシュ不一致・未知）。
//
// size と consumed だけを見て mtime を見ないと、同じ長さのまま中身を書き換えられたファイルが
// 永久に再読み込みされない。同サイズの書き換えでは mtime が必ず変わるので REUSE に入らず、
// size > consumed も成り立たない(consumed == size)ので APPEND にも入らず、FULL に落ちる。
typedef struct { gint64 size, mtime_ns, consumed; guint64 tail_hash; } Known;

static int plan_for(const FileState *fs, const Known *k) {
    if (!k) return PLAN_FULL;
    if (k->size == fs->size && k->mtime_ns == fs->mtime_ns) return PLAN_REUSE;
    if (fs->size > k->consumed && tail_hash_path(fs->path, k->consumed) == k->tail_hash)
        return PLAN_APPEND;
    return PLAN_FULL;
}

// 監視対象がディレクトリとして見えるか。ネットワークボリューム上にある、あるいは一時的に
// リネームされると、列挙は空を返す。それを「全ファイルが消えた」と解釈して集計とキャッシュを
// 捨ててはならない（キャッシュはヘッダだけに切り詰められ、UI は 0 を表示し、次の起動は
// 1.5GB のフルスキャンからやり直しになる）。見えないときは集計もキャッシュも触らない。
static gboolean projects_dir_readable(const char *root) {
    return root && *root && g_file_test(root, G_FILE_TEST_IS_DIR);
}

// ---- スキャンジョブ（ワーカスレッド）--------------------------------------
//
// ワーカは Stats を一切触らない。必要なもの(パス・キャッシュの場所)は所有コピーで受け取り、
// 結果(FileState の配列)を所有権ごと g_idle_add でメインスレッドへ渡す。よってロックは不要。
// 唯一の共有は進捗カウンタで、これは集計状態ではないため小さな GMutex で保護する。
typedef struct {
    Stats *s;
    guint gen;
    char *projects_dir;
    char *config_path;
    gboolean use_cache;
    gboolean is_tick;
    gboolean skipped;         // 監視対象が見えなかった: 結果を取り込まない

    GMutex prog_lock;
    gint files_done, files_total;
    gint64 bytes_done, bytes_total;
    gboolean from_cache;
    gint64 last_push_us;

    GPtrArray *files;         // FileState*（正準順・所有）
    GHashTable *known;        // tick 用: char* path -> Known*（メインからの所有コピー）
} ScanJob;

static void scan_job_free(ScanJob *j) {
    if (!j) return;
    g_free(j->projects_dir);
    g_free(j->config_path);
    if (j->files) g_ptr_array_free(j->files, TRUE);
    if (j->known) g_hash_table_destroy(j->known);
    g_mutex_clear(&j->prog_lock);
    g_free(j);
}

typedef struct { Stats *s; guint gen; gint fd, ft; gint64 bd, bt; gboolean fc; } ProgressMsg;

static gboolean progress_cb(gpointer data) {
    ProgressMsg *m = data;
    Stats *s = m->s;
    if (!s->abandoned && m->gen == s->scan_gen) {
        s->files_done = m->fd;
        s->files_total = m->ft;
        s->bytes_done = m->bd;
        s->bytes_total = m->bt;
        s->from_cache = m->fc;
        notify_changed(s);
    }
    g_free(m);
    return G_SOURCE_REMOVE;
}

// 進捗を UI へ流す。200ms 間隔で間引く（ワーカスレッドから呼ばれる）。
static void push_progress(ScanJob *j, gboolean force) {
    gint64 now = g_get_monotonic_time();
    g_mutex_lock(&j->prog_lock);
    gboolean due = force || (now - j->last_push_us >= PROGRESS_INTERVAL_US);
    ProgressMsg *m = NULL;
    if (due) {
        j->last_push_us = now;
        m = g_new0(ProgressMsg, 1);
        m->s = j->s; m->gen = j->gen;
        m->fd = j->files_done; m->ft = j->files_total;
        m->bd = j->bytes_done; m->bt = j->bytes_total;
        m->fc = j->from_cache;
    }
    g_mutex_unlock(&j->prog_lock);
    if (m) g_idle_add(progress_cb, m);
}

// CTM_PROFILE=1 で各段の所要時間を stderr に出す（起動時間の回帰を測るため）。
static gint64 prof_mark(const char *label, gint64 since) {
    gint64 now = g_get_monotonic_time();
    static int on = -1;
    if (on < 0) on = g_strcmp0(g_getenv("CTM_PROFILE"), "1") == 0 ? 1 : 0;
    if (on) g_printerr("[prof] %-10s %7.1f ms\n", label, (now - since) / 1000.0);
    return now;
}

typedef struct { ScanJob *job; FileState *fs; gint64 bytes; } ParseTask;

// スレッドプールのワーカ本体。共有状態には触らない（fs はこのタスク専有）。
static void parse_task(gpointer data, gpointer unused) {
    (void)unused;
    ParseTask *t = data;
    FileState *fs = t->fs;
    gint64 consumed = 0;
    guint64 tail = 0;
    if (parse_file(fs->path, fs->base, &consumed, &tail, fs->rows, fs->cwds)) {
        fs->consumed = fs->base + consumed;
        fs->tail_hash = tail;
    } else {
        fs->failed = TRUE;   // 開けなかった: 読めていない値で状態を上書きしない
    }

    g_mutex_lock(&t->job->prog_lock);
    t->job->files_done++;
    t->job->bytes_done += t->bytes;
    g_mutex_unlock(&t->job->prog_lock);
    push_progress(t->job, FALSE);
    g_free(t);
}

// 与えられたファイル群を、CPU 数のスレッドプールで並列にパースする。
static void parse_all(GPtrArray *work) {
    if (work->len == 0) return;
    guint nproc = g_get_num_processors();
    GThreadPool *pool = g_thread_pool_new(parse_task, NULL, (gint)MIN(nproc, 32u), FALSE, NULL);
    if (!pool) {   // プールが作れなければ直列で回す
        for (guint i = 0; i < work->len; i++) parse_task(g_ptr_array_index(work, i), NULL);
        return;
    }
    for (guint i = 0; i < work->len; i++)
        g_thread_pool_push(pool, g_ptr_array_index(work, i), NULL);
    g_thread_pool_free(pool, FALSE, TRUE);   // 全タスクの完了を待つ
}

// フルスキャン本体（ワーカスレッド or --dump-snapshot の呼び出しスレッドで走る）。
// 完了時、j->files に正準順の FileState 一式が入る。キャッシュ書き戻しもここで行う。
static void run_full_scan(ScanJob *j) {
    gint64 t = g_get_monotonic_time();
    // 監視対象が一瞬見えないだけのときに、集計とキャッシュを捨ててはならない。
    if (!projects_dir_readable(j->projects_dir)) { j->skipped = TRUE; return; }
    GPtrArray *files = enumerate_files(j->projects_dir);
    t = prof_mark("enumerate", t);
    GHashTable *cache = j->use_cache ? load_cache(j->config_path, j->projects_dir)
                                     : g_hash_table_new_full(g_str_hash, g_str_equal,
                                                             g_free, cache_entry_free);
    t = prof_mark("loadCache", t);

    // 各ファイルの扱いを決める。キャッシュが (size, mtime) で一致すれば読まない。
    // 伸びているだけなら末尾ハッシュで前半が無傷なことを確かめてから追記分だけ読む。
    GPtrArray *work = g_ptr_array_new();      // ParseTask*（parse_task が解放）
    gint64 bytes_total = 0;
    guint reuse_count = 0;

    for (guint i = 0; i < files->len; i++) {
        FileState *fs = g_ptr_array_index(files, i);
        fs->base = 0;

        CacheEntry *ce = g_hash_table_lookup(cache, fs->rel);
        Known known;
        if (ce) {
            known.size = ce->size;
            known.mtime_ns = ce->mtime_ns;
            known.consumed = ce->consumed;
            known.tail_hash = ce->tail_hash;
        }
        fs->plan = plan_for(fs, ce ? &known : NULL);

        if (fs->plan == PLAN_REUSE) {
            // 変化なし: ファイルを 1 バイトも開かない。行はキャッシュから所有権ごと奪う。
            fs->rows = ce->rows; ce->rows = NULL;
            fs->cwds = ce->cwds; ce->cwds = NULL;
            fs->consumed = ce->consumed;
            fs->tail_hash = ce->tail_hash;
            reuse_count++;
            continue;
        }
        if (fs->plan == PLAN_APPEND) {
            // 追記のみ: キャッシュの Row を土台にして、続きだけ読む
            fs->rows = ce->rows; ce->rows = NULL;
            fs->cwds = ce->cwds; ce->cwds = NULL;
            fs->base = ce->consumed;
        } else {
            fs->rows = rows_new();
            fs->cwds = g_ptr_array_new_with_free_func(g_free);
        }
        ParseTask *t = g_new0(ParseTask, 1);
        t->job = j;
        t->fs = fs;
        t->bytes = fs->size - fs->base;
        if (t->bytes < 0) t->bytes = 0;
        bytes_total += t->bytes;
        g_ptr_array_add(work, t);
    }

    g_mutex_lock(&j->prog_lock);
    j->files_total = (gint)work->len;
    j->bytes_total = bytes_total;
    j->from_cache = reuse_count > 0;
    g_mutex_unlock(&j->prog_lock);
    push_progress(j, TRUE);
    t = prof_mark("plan", t);

    guint work_len = work->len;
    parse_all(work);
    g_ptr_array_free(work, TRUE);
    t = prof_mark("parse", t);

    // 開けなかったファイルは状態ごと落とす。consumed=0 の状態を、観測した (size, mtime) と
    // 組にしてキャッシュに残すと、次回起動で「変化なし」と判定され、中身のあるファイルを
    // 永久に空として扱う。落としておけば次回はキャッシュ未登録として読み直される。
    for (guint i = files->len; i > 0; i--) {
        FileState *fs = g_ptr_array_index(files, i - 1);
        if (fs->failed) g_ptr_array_remove_index(files, i - 1);   // free func が解放する
    }

    j->files = files;

    // キャッシュに反映すべき変化があるときだけ書き戻す（ワーカ内で行う）。
    if (work_len > 0 || g_hash_table_size(cache) != files->len)
        save_cache(j->config_path, j->projects_dir, files);
    g_hash_table_destroy(cache);
    prof_mark("saveCache", t);
}

// ティック本体（ワーカスレッド）。追記・新規・消滅だけを拾う。
// 既知のオフセットは所有コピー(j->known)で受け取るので、Stats には触れない。
static void run_tick(ScanJob *j) {
    // 監視対象が一瞬見えないだけのときに、集計とキャッシュを捨ててはならない。
    if (!projects_dir_readable(j->projects_dir)) { j->skipped = TRUE; return; }
    GPtrArray *files = enumerate_files(j->projects_dir);
    GPtrArray *work = g_ptr_array_new();

    for (guint i = 0; i < files->len; i++) {
        FileState *fs = g_ptr_array_index(files, i);
        const Known *k = g_hash_table_lookup(j->known, fs->path);
        fs->plan = plan_for(fs, k);       // フルスキャンと同じ規則
        if (fs->plan == PLAN_REUSE) continue;   // 変化なし: 既存の状態をそのまま使う

        fs->rows = rows_new();
        fs->cwds = g_ptr_array_new_with_free_func(g_free);
        fs->base = (fs->plan == PLAN_APPEND) ? k->consumed : 0;
        ParseTask *t = g_new0(ParseTask, 1);
        t->job = j;
        t->fs = fs;
        t->bytes = fs->size - fs->base;
        if (t->bytes < 0) t->bytes = 0;
        g_ptr_array_add(work, t);
    }

    parse_all(work);
    g_ptr_array_free(work, TRUE);
    j->files = files;
}

// ---- 結果の取り込み（メインスレッド）--------------------------------------
static void commit_full(Stats *s, ScanJob *j) {
    gint64 t = g_get_monotonic_time();
    if (s->files) g_ptr_array_free(s->files, TRUE);
    s->files = j->files;
    j->files = NULL;             // 所有権を Stats へ移す
    reindex(s);
    refold(s);
    prof_mark("refold", t);
    s->cache_dirty = FALSE;      // ワーカが書き戻し済み
    s->last_cache_save_us = g_get_monotonic_time();
}

// ティック結果を既存モデルへ適用する。追記行は「そのファイルの末尾」に入るのであって
// 「全ファイルの末尾」ではないため、変化があれば正準順序で畳み込み直す。これにより
// 起動しっぱなしのアプリの数値が、起動直後のフルスキャンと必ず一致する。
static void commit_tick(Stats *s, ScanJob *j) {
    GPtrArray *neu = g_ptr_array_new_with_free_func(file_state_free);
    GHashTable *kept = g_hash_table_new(g_direct_hash, g_direct_equal);
    // 列挙順は正準順(パス集合の純関数)なので、集合が変わらない限り並びも変わらない。
    // よって「新規・作り直し・追記・消滅」を拾えば changed は漏れなく判定できる。
    gboolean changed = FALSE;

    for (guint i = 0; i < j->files->len; i++) {
        FileState *nf = g_ptr_array_index(j->files, i);
        FileState *old = g_hash_table_lookup(s->by_path, nf->path);

        // 開けなかった: 読めていない値で状態を上書きしない。既存の状態はそのまま残す
        // （新規なら状態を作らない。次のティックで拾い直す）。
        if (nf->failed) {
            if (old) { g_ptr_array_add(neu, old); g_hash_table_add(kept, old); }
            continue;
        }

        if (!old || nf->plan == PLAN_FULL) {
            // 新規、または作り直し（縮んだ・同サイズで中身が変わった・末尾ハッシュ不一致）。
            // nf は (size, mtime) を「この読み取りを駆動した列挙」から持っているので正しい。
            g_ptr_array_add(neu, nf);
            g_ptr_array_index(j->files, i) = NULL;   // 所有権を移す
            changed = TRUE;
            continue;
        }

        if (nf->plan == PLAN_APPEND) {
            // Row を移す（文字列の所有権ごと）。移動元の clear_func は外す。
            if (nf->rows->len > 0)
                g_array_append_vals(old->rows, nf->rows->data, nf->rows->len);
            g_array_set_clear_func(nf->rows, NULL);
            for (guint k = 0; k < nf->cwds->len; k++) {
                const char *cw = g_ptr_array_index(nf->cwds, k);
                gboolean dup = FALSE;
                for (guint m = 0; m < old->cwds->len; m++)
                    if (g_strcmp0(g_ptr_array_index(old->cwds, m), cw) == 0) { dup = TRUE; break; }
                if (!dup) g_ptr_array_add(old->cwds, g_strdup(cw));
            }
            // (size, mtime) は「その内容を読んだときに観測した値」で更新する。
            old->size = nf->size;
            old->mtime_ns = nf->mtime_ns;
            old->consumed = nf->consumed;
            old->tail_hash = nf->tail_hash;
            changed = TRUE;
        }
        // PLAN_REUSE: 何も触らない。size/mtime も「読んだときの値」のままにする。ここで
        // stat し直した値に差し替えると、古い行データと新しい (size, mtime) が組になり、
        // 次回起動の再利用判定が通って、その間の追記を永久に失う。
        g_ptr_array_add(neu, old);
        g_hash_table_add(kept, old);
    }

    // 消えたファイルを落とす
    if (s->files) {
        g_ptr_array_set_free_func(s->files, NULL);   // 生き残りを巻き添えにしない
        for (guint i = 0; i < s->files->len; i++) {
            FileState *fs = g_ptr_array_index(s->files, i);
            if (!g_hash_table_contains(kept, fs)) { file_state_free(fs); changed = TRUE; }
        }
        g_ptr_array_free(s->files, TRUE);
    }
    g_hash_table_destroy(kept);

    s->files = neu;
    reindex(s);
    if (changed) {
        refold(s);
        s->cache_dirty = TRUE;
    }
}

// ---- キャッシュ書き戻しワーカ ---------------------------------------------
// ティック中の書き戻し。busy を立てている間はモデルを誰も変更しないので、
// ワーカは s->files を読むだけでよい（コピーもロックも不要）。
typedef struct { Stats *s; char *config_path; char *projects_dir; } SaveJob;

static gboolean save_done_cb(gpointer data) {
    SaveJob *sj = data;
    Stats *s = sj->s;
    s->busy = FALSE;
    if (s->worker) { g_thread_unref(s->worker); s->worker = NULL; }
    s->cache_dirty = FALSE;
    s->last_cache_save_us = g_get_monotonic_time();
    g_free(sj->config_path);
    g_free(sj->projects_dir);
    g_free(sj);
    return G_SOURCE_REMOVE;
}

static gpointer save_worker(gpointer data) {
    SaveJob *sj = data;
    save_cache(sj->config_path, sj->projects_dir, sj->s->files);
    g_idle_add(save_done_cb, sj);
    return NULL;
}

// キャッシュの書き戻しは 30 秒に 1 回まで。コーディング中は数秒ごとに数行増えるだけなので、
// そのたびに十数 MB を書き直す意味はない。
static void maybe_save_cache(Stats *s) {
    if (!s->cache_dirty || s->busy || s->abandoned || !s->files) return;
    if (g_get_monotonic_time() - s->last_cache_save_us < CACHE_SAVE_INTERVAL_US) return;
    SaveJob *sj = g_new0(SaveJob, 1);
    sj->s = s;
    sj->config_path = g_strdup(s->config_path);
    sj->projects_dir = g_strdup(s->projects_dir);
    s->busy = TRUE;
    if (s->worker) g_thread_unref(s->worker);
    s->worker = g_thread_new("ctm-cache", save_worker, sj);
}

// ---- スキャンの起動（メインスレッド）--------------------------------------
static ScanJob *scan_job_new(Stats *s, gboolean use_cache, gboolean is_tick) {
    ScanJob *j = g_new0(ScanJob, 1);
    j->s = s;
    j->gen = ++s->scan_gen;
    j->projects_dir = g_strdup(s->projects_dir);
    j->config_path = g_strdup(s->config_path);
    j->use_cache = use_cache;
    j->is_tick = is_tick;
    g_mutex_init(&j->prog_lock);
    return j;
}

static void start_scan_locked(Stats *s, gboolean use_cache);

static gboolean scan_done_cb(gpointer data) {
    ScanJob *j = data;
    Stats *s = j->s;

    // 走行中に監視パスが変わっていたら結果を捨てる（保留中の再スキャンで拾い直す）。
    // j->skipped は監視対象が見えなかったケース。集計もキャッシュも触らない。
    gboolean stale = s->abandoned || j->skipped ||
                     g_strcmp0(j->projects_dir, s->projects_dir) != 0;
    if (!stale) {
        if (j->is_tick) commit_tick(s, j);
        else commit_full(s, j);
    }
    s->scanning = FALSE;
    s->busy = FALSE;
    if (s->worker) { g_thread_unref(s->worker); s->worker = NULL; }
    if (!j->is_tick && !j->skipped) {
        s->files_total = j->files_total;
        s->bytes_total = j->bytes_total;
        s->files_done = j->files_total;
        s->bytes_done = j->bytes_total;
        s->from_cache = j->from_cache;
    }
    scan_job_free(j);

    if (!s->abandoned && s->pending_scan) {
        s->pending_scan = FALSE;
        start_scan_locked(s, !s->pending_no_cache);
        s->pending_no_cache = FALSE;
    } else {
        maybe_save_cache(s);
    }
    notify_changed(s);
    return G_SOURCE_REMOVE;
}

static gpointer scan_worker(gpointer data) {
    ScanJob *j = data;
    if (j->is_tick) run_tick(j);
    else run_full_scan(j);
    g_idle_add(scan_done_cb, j);
    return NULL;
}

static void start_scan_locked(Stats *s, gboolean use_cache) {
    if (s->busy) {
        s->pending_scan = TRUE;
        s->pending_no_cache = !use_cache;
        return;
    }
    ScanJob *j = scan_job_new(s, use_cache, FALSE);
    s->busy = TRUE;
    s->scanning = TRUE;
    s->files_done = 0; s->bytes_done = 0;
    s->files_total = 0; s->bytes_total = 0;
    s->from_cache = FALSE;
    if (s->worker) { g_thread_unref(s->worker); s->worker = NULL; }
    s->worker = g_thread_new("ctm-scan", scan_worker, j);
    notify_changed(s);
}

void stats_start_scan(Stats *s) { start_scan_locked(s, TRUE); }

// GUI を起動しない用途(--dump-snapshot)向け。呼び出しスレッドで完結する。
void stats_scan_once(Stats *s) {
    ScanJob *j = scan_job_new(s, TRUE, FALSE);
    s->scanning = TRUE;
    run_full_scan(j);
    if (!j->skipped) {   // 監視対象が見えないときは集計もキャッシュも触らない
        commit_full(s, j);
        s->files_done = s->files_total = j->files_total;
        s->bytes_done = s->bytes_total = j->bytes_total;
        s->from_cache = j->from_cache;
    }
    s->scanning = FALSE;
    scan_job_free(j);
}

// 追記・新規・削除のあったファイルだけを読み直し、変化があれば畳み込み直す。
// 何も変わっていなければ stat スイープだけで終わる。
void stats_tick(Stats *s) {
    if (s->busy || s->abandoned) return;    // 走行中は次のティックへ回す
    ScanJob *j = scan_job_new(s, FALSE, TRUE);
    j->known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (s->files) {
        // 読み方の判定にはフルスキャンと同じ材料が要る。consumed だけを渡すと、同じ長さの
        // まま中身が書き換えられたファイルを見落とす。
        for (guint i = 0; i < s->files->len; i++) {
            FileState *fs = g_ptr_array_index(s->files, i);
            Known *v = g_new0(Known, 1);
            v->size = fs->size;
            v->mtime_ns = fs->mtime_ns;
            v->consumed = fs->consumed;
            v->tail_hash = fs->tail_hash;
            g_hash_table_insert(j->known, g_strdup(fs->path), v);
        }
    }
    s->busy = TRUE;
    if (s->worker) { g_thread_unref(s->worker); s->worker = NULL; }
    s->worker = g_thread_new("ctm-tick", scan_worker, j);
}

// ---- 公開 API --------------------------------------------------------------
Stats *stats_new(void) {
    Stats *s = g_new0(Stats, 1);

    s->home_dir = g_strdup(g_get_home_dir());
    const char *dir = g_getenv("CLAUDE_PROJECTS_DIR");
    if (dir && *dir) {
        s->default_projects_dir = g_strdup(dir);
    } else {
        s->default_projects_dir = g_build_filename(s->home_dir, ".claude", "projects", NULL);
    }
    s->projects_dir = g_strdup(s->default_projects_dir);

    // atoi は桁あふれで未定義動作。環境変数は外から来る値なので、検査つきで読む。
    const char *ms = g_getenv("REFRESH_INTERVAL_MS");
    gint64 v = 0;
    if (ms && *ms) {
        char *end = NULL;
        v = g_ascii_strtoll(ms, &end, 10);
        if (end == ms) v = 0;   // 数値として読めない
    }
    s->interval_ms = (v > 0) ? (int)CLAMP(v, 500, 600000) : 3000;

    // config.json は ${XDG_CONFIG_HOME:-~/.config}/ClaudeTokenMonitor/ に置く。
    // 永続キャッシュはその隣の cache/<hash(projectsDir)>.txt。
    s->config_path = g_build_filename(g_get_user_config_dir(), "ClaudeTokenMonitor",
                                      "config.json", NULL);

    s->pricing = g_array_new(FALSE, FALSE, sizeof(PriceEntry));
    g_array_set_clear_func(s->pricing, price_entry_clear);
    pricing_set_defaults(s);

    s->files = g_ptr_array_new_with_free_func(file_state_free);
    s->by_path = g_hash_table_new(g_str_hash, g_str_equal);   // キーは FileState が所有
    s->by_model = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->by_project = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->by_day = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->by_project_canonical = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->by_project_canonical_match = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    s->last_activity_epoch = -INFINITY;
    s->started_at = iso_now();
    s->last_cache_save_us = g_get_monotonic_time();

    load_config(s); // 設定ファイルがあれば projectsDir / intervalMs / pricing を上書き
    return s;
}

void stats_set_changed_cb(Stats *s, StatsChangedFn cb, gpointer user_data) {
    s->changed_cb = cb;
    s->changed_data = user_data;
}

// タイマーを止め、ワーカを回収し、キャッシュを書き出す（終了時に呼ぶ）。
//
// ここで stat をやり直してはならない。終了時に観測した新しい (size, mtime) を、最後の
// ティック時点の古い行データと組にして書くと、次回起動の再利用判定 (size, mtime が一致)
// が通ってしまい、最後のティック以降に追記された分を永久に読まなくなる。書き出すのは
// s->files が持つ「そのファイルを読んだときに観測した値」だけである。
//
// 組み立て(十数 MB)はメインスレッドで行うが、ここは終了処理であり、プロセスが消える前に
// 書き終える必要があるので待つほかない。定期的な書き戻し(maybe_save_cache)と初回スキャンの
// 書き戻し(run_full_scan)はどちらもワーカスレッド上なので、稼働中に UI が固まることはない。
void stats_stop(Stats *s) {
    if (!s) return;
    if (s->worker) {
        g_thread_join(s->worker);   // 走行中のワーカを待つ（g_thread_join が unref する）
        s->worker = NULL;
    }
    s->abandoned = TRUE;
    // ワーカが積んだ idle を回収する（放置するとジョブが漏れる）
    while (g_main_context_iteration(NULL, FALSE)) { }
    s->busy = FALSE;
    if (s->files && s->files->len > 0)
        save_cache(s->config_path, s->projects_dir, s->files);
    s->cache_dirty = FALSE;
}

void stats_free(Stats *s) {
    if (!s) return;
    s->abandoned = TRUE;
    if (s->worker) { g_thread_join(s->worker); s->worker = NULL; }
    while (g_main_context_iteration(NULL, FALSE)) { }
    if (s->files) g_ptr_array_free(s->files, TRUE);
    g_hash_table_destroy(s->by_path);
    g_hash_table_destroy(s->by_model);
    g_hash_table_destroy(s->by_project);
    g_hash_table_destroy(s->by_day);
    g_hash_table_destroy(s->by_project_canonical);
    g_hash_table_destroy(s->by_project_canonical_match);
    g_array_free(s->pricing, TRUE); // clear_func が各 key を解放
    g_free(s->projects_dir);
    g_free(s->default_projects_dir);
    g_free(s->home_dir);
    g_free(s->config_path);
    g_free(s->last_activity);
    g_free(s->started_at);
    if (s->ui) json_node_free(s->ui);
    g_free(s);
}

const char *stats_projects_dir(Stats *s) { return s->projects_dir; }
int stats_interval_ms(Stats *s) { return s->interval_ms; }

void stats_set_interval(Stats *s, int ms) {
    s->interval_ms = CLAMP(ms, 500, 600000);
    save_config(s);
}

// 監視対象パスを変更して再スキャン。空/NULL は既定へ。
void stats_set_projects_dir(Stats *s, const char *path) {
    char *trimmed = path ? g_strdup(path) : NULL;
    if (trimmed) g_strstrip(trimmed);
    g_free(s->projects_dir);
    if (!trimmed || !*trimmed)
        s->projects_dir = g_strdup(s->default_projects_dir);
    else
        s->projects_dir = g_strdup(trimmed);
    g_free(trimmed);

    if (!s->busy) {
        g_ptr_array_set_size(s->files, 0);
        g_hash_table_remove_all(s->by_path);
        refold(s);
    }
    start_scan_locked(s, TRUE);
    save_config(s);
}

// 全ファイルを読み直す（リセット）。キャッシュは一切信用しない。
void stats_rescan(Stats *s) { start_scan_locked(s, FALSE); }

// モデル単価を上書きする。コストは Row からの再畳み込みで作り直せるので、
// ディスクを一切読み直さない（旧実装はここで 1.5GB を再パースしていた）。
void stats_set_pricing(Stats *s, JsonArray *table) {
    if (!pricing_set_from_array(s, table))
        pricing_set_defaults(s); // 空/NULL/全無効なら既定14件へ
    refold(s);
    save_config(s);
    notify_changed(s);
}

// UI 設定（不透明な JSON オブジェクト）を保存。集計に影響しないため再スキャンしない。
void stats_set_ui(Stats *s, JsonNode *settings) {
    if (s->ui) { json_node_free(s->ui); s->ui = NULL; }
    if (settings && JSON_NODE_HOLDS_OBJECT(settings)) s->ui = json_node_copy(settings);
    save_config(s);
}

// ---- スナップショット JSON ------------------------------------------------
static char *base_name_dup(const char *path) {
    gsize len = strlen(path);
    while (len > 0 && path[len - 1] == '/') len--;
    gsize start = 0;
    for (gsize i = 0; i < len; i++) if (path[i] == '/') start = i + 1;
    return g_strndup(path + start, len - start);
}

// home 配下なら接頭辞を ~ に短縮。新規確保で返す。
static char *display_path(Stats *s, const char *path) {
    const char *home = s->home_dir;
    if (home) {
        gsize hl = strlen(home);
        if (strcmp(path, home) == 0) return g_strdup("~");
        if (strncmp(path, home, hl) == 0 && path[hl] == '/')
            return g_strdup_printf("~%s", path + hl);
    }
    return g_strdup(path);
}

static gboolean dir_exists(const char *path) {
    return g_file_test(path, G_FILE_TEST_IS_DIR);
}

static const char *canonical_of(Stats *s, const char *folder) {
    const char *c = g_hash_table_lookup(s->by_project_canonical, folder);
    return c ? c : folder;
}

static void add_bucket_json(JsonBuilder *b, const Bucket *bk, const char *name) {
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "name");
    if (name) json_builder_add_string_value(b, name); else json_builder_add_null_value(b);
    json_builder_set_member_name(b, "input");        json_builder_add_int_value(b, bk->input);
    json_builder_set_member_name(b, "output");       json_builder_add_int_value(b, bk->output);
    json_builder_set_member_name(b, "cacheWrite5m"); json_builder_add_int_value(b, bk->cw5);
    json_builder_set_member_name(b, "cacheWrite1h"); json_builder_add_int_value(b, bk->cw1);
    json_builder_set_member_name(b, "cacheRead");    json_builder_add_int_value(b, bk->cread);
    json_builder_set_member_name(b, "cost");         json_builder_add_double_value(b, bk->cost);
    json_builder_set_member_name(b, "messages");     json_builder_add_int_value(b, bk->messages);
    json_builder_set_member_name(b, "tokens");       json_builder_add_int_value(b, bucket_tokens(bk));
    json_builder_end_object(b);
}

typedef struct { const char *name; Bucket *b; } Named;

static gint named_cmp_desc(gconstpointer a, gconstpointer b) {
    const Named *x = *(const Named *const *)a;
    const Named *y = *(const Named *const *)b;
    gint64 tx = bucket_tokens(x->b), ty = bucket_tokens(y->b);
    return (ty > tx) - (ty < tx); // tokens 降順
}

static void add_sorted_map(JsonBuilder *b, GHashTable *map) {
    GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, map);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        Named *n = g_new(Named, 1);
        n->name = (const char *)k;
        n->b = (Bucket *)v;
        g_ptr_array_add(arr, n);
    }
    g_ptr_array_sort(arr, named_cmp_desc);
    json_builder_begin_array(b);
    for (guint i = 0; i < arr->len; i++) {
        Named *n = g_ptr_array_index(arr, i);
        add_bucket_json(b, n->b, n->name);
    }
    json_builder_end_array(b);
    g_ptr_array_free(arr, TRUE);
}

// ---- プロジェクト統合(移動検知) ----------------------------------------
typedef struct { char *name; Bucket b; } NamedRow;

static void bucket_add(Bucket *acc, const Bucket *bk) {
    acc->input += bk->input; acc->output += bk->output;
    acc->cw5 += bk->cw5; acc->cw1 += bk->cw1; acc->cread += bk->cread;
    acc->cost += bk->cost; acc->messages += bk->messages;
}

static gint row_cmp_desc(gconstpointer a, gconstpointer b) {
    const NamedRow *x = *(const NamedRow *const *)a;
    const NamedRow *y = *(const NamedRow *const *)b;
    gint64 tx = bucket_tokens(&x->b), ty = bucket_tokens(&y->b);
    return (ty > tx) - (ty < tx); // tokens 降順
}

static void named_row_free(gpointer p) { NamedRow *r = p; g_free(r->name); g_free(r); }

// basename(真のルート) でグルーピングし、移動(存在1+消滅n)だけを1行へ統合する。
static void add_merged_projects(JsonBuilder *b, Stats *s) {
    GHashTable *groups = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                               (GDestroyNotify)g_ptr_array_unref);
    GHashTableIter it; gpointer k, v;
    g_hash_table_iter_init(&it, s->by_project);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        const char *folder = k;
        char *base = base_name_dup(canonical_of(s, folder));
        GPtrArray *arr = g_hash_table_lookup(groups, base);
        if (!arr) { arr = g_ptr_array_new(); g_hash_table_insert(groups, base, arr); }
        else g_free(base);
        g_ptr_array_add(arr, (gpointer)folder);
    }

    GHashTable *exists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GPtrArray *rows = g_ptr_array_new_with_free_func(named_row_free);

    g_hash_table_iter_init(&it, groups);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        GPtrArray *folders = v;
        GPtrArray *existing = g_ptr_array_new();
        guint gone = 0;
        for (guint i = 0; i < folders->len; i++) {
            const char *folder = g_ptr_array_index(folders, i);
            const char *can = canonical_of(s, folder);
            gpointer cached; gboolean ex;
            if (g_hash_table_lookup_extended(exists, can, NULL, &cached)) {
                ex = GPOINTER_TO_INT(cached) != 0;
            } else {
                ex = dir_exists(can);
                g_hash_table_insert(exists, g_strdup(can), GINT_TO_POINTER(ex ? 1 : 0));
            }
            if (ex) g_ptr_array_add(existing, (gpointer)folder); else gone++;
        }

        if (existing->len == 1 && gone >= 1) {
            const char *target = g_ptr_array_index(existing, 0);
            NamedRow *r = g_new0(NamedRow, 1);
            r->name = display_path(s, canonical_of(s, target));
            for (guint i = 0; i < folders->len; i++) {
                Bucket *bk = g_hash_table_lookup(s->by_project, g_ptr_array_index(folders, i));
                if (bk) bucket_add(&r->b, bk);
            }
            g_ptr_array_add(rows, r);
        } else {
            for (guint i = 0; i < folders->len; i++) {
                const char *folder = g_ptr_array_index(folders, i);
                Bucket *bk = g_hash_table_lookup(s->by_project, folder);
                NamedRow *r = g_new0(NamedRow, 1);
                r->name = display_path(s, canonical_of(s, folder));
                if (bk) r->b = *bk;
                g_ptr_array_add(rows, r);
            }
        }
        g_ptr_array_free(existing, TRUE);
    }

    g_ptr_array_sort(rows, row_cmp_desc);
    json_builder_begin_array(b);
    for (guint i = 0; i < rows->len; i++) {
        NamedRow *r = g_ptr_array_index(rows, i);
        add_bucket_json(b, &r->b, r->name);
    }
    json_builder_end_array(b);

    g_ptr_array_free(rows, TRUE);
    g_hash_table_destroy(exists);
    g_hash_table_destroy(groups);
}

// 直近 days 日分の日別系列（0埋め、古い→新しい順）
static void add_daily(JsonBuilder *b, Stats *s, int days) {
    time_t now = time(NULL);
    struct tm base;
    localtime_r(&now, &base);
    base.tm_hour = 0; base.tm_min = 0; base.tm_sec = 0;

    json_builder_begin_array(b);
    for (int i = days - 1; i >= 0; i--) {
        struct tm t = base;
        t.tm_mday -= i;
        t.tm_isdst = -1;
        mktime(&t); // 正規化
        char key[16];
        strftime(key, sizeof(key), "%Y-%m-%d", &t);

        Bucket *bk = g_hash_table_lookup(s->by_day, key);
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "date");     json_builder_add_string_value(b, key);
        json_builder_set_member_name(b, "tokens");   json_builder_add_int_value(b, bk ? bucket_tokens(bk) : 0);
        json_builder_set_member_name(b, "cost");     json_builder_add_double_value(b, bk ? bk->cost : 0.0);
        json_builder_set_member_name(b, "messages"); json_builder_add_int_value(b, bk ? bk->messages : 0);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
}

char *stats_snapshot_json(Stats *s) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "total");
    add_bucket_json(b, &s->total, NULL);

    json_builder_set_member_name(b, "models");
    add_sorted_map(b, s->by_model);

    json_builder_set_member_name(b, "projects");
    add_merged_projects(b, s);

    json_builder_set_member_name(b, "daily");
    add_daily(b, s, 371);

    json_builder_set_member_name(b, "lastActivity");
    if (s->last_activity) json_builder_add_string_value(b, s->last_activity);
    else json_builder_add_null_value(b);

    json_builder_set_member_name(b, "startedAt");  json_builder_add_string_value(b, s->started_at);
    json_builder_set_member_name(b, "projectsDir"); json_builder_add_string_value(b, s->projects_dir);
    json_builder_set_member_name(b, "intervalMs"); json_builder_add_int_value(b, s->interval_ms);
    json_builder_set_member_name(b, "pricing");    add_pricing_array(b, s); // UI のエディタ初期化用
    json_builder_set_member_name(b, "ui");
    if (s->ui) json_builder_add_value(b, json_node_copy(s->ui)); // UI 設定をエコー
    else json_builder_add_null_value(b);
    char *now = iso_now();
    json_builder_set_member_name(b, "now"); json_builder_add_string_value(b, now);
    g_free(now);

    // スキャン進捗（web 側のスケルトン/進捗バー用。加算的なフィールド）
    json_builder_set_member_name(b, "scan");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "scanning");   json_builder_add_boolean_value(b, s->scanning);
    json_builder_set_member_name(b, "filesDone");  json_builder_add_int_value(b, s->files_done);
    json_builder_set_member_name(b, "filesTotal"); json_builder_add_int_value(b, s->files_total);
    json_builder_set_member_name(b, "bytesDone");  json_builder_add_int_value(b, s->bytes_done);
    json_builder_set_member_name(b, "bytesTotal"); json_builder_add_int_value(b, s->bytes_total);
    json_builder_set_member_name(b, "fromCache");  json_builder_add_boolean_value(b, s->from_cache);
    json_builder_end_object(b);

    json_builder_end_object(b);

    JsonGenerator *gen = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    char *out = json_generator_to_data(gen, NULL);

    json_node_free(root);
    g_object_unref(gen);
    g_object_unref(b);
    return out;
}
