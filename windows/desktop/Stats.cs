using System;
using System.Buffers;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace TokenMonitor;

// Claude Code のトランスクリプト(~/.claude/projects/**/*.jsonl)を集計する。
// server.js のロジックを C# へ移植したもの。mac/Sources/Stats.swift と同じ設計。
//
// 構造:
//   パース(並列・共有状態なし) -> Row 列 -> 畳み込み(直列・正準順序) -> 集計バケット
// 重複排除が message.id の先勝ちで、重複コピー間で usage が食い違う ID が存在するため、
// 畳み込みは必ず正準順序((プロジェクトフォルダ, フォルダ内の相対パス) の序数昇順)で直列に
// 行う。並列化してよいのはパースだけである。
public sealed class Stats
{
    // 既定の料金表 (per MTok: input, output)
    private static readonly (string key, double inP, double outP)[] DefaultPricing =
    {
        ("claude-fable-5", 10, 50),
        ("claude-mythos-5", 10, 50),
        ("claude-opus-4-8", 5, 25),
        ("claude-opus-4-7", 5, 25),
        ("claude-opus-4-6", 5, 25),
        ("claude-opus-4-5", 5, 25),
        ("claude-opus-4-1", 15, 75),
        ("claude-opus-4-0", 15, 75),
        ("claude-sonnet-5", 3, 15),
        ("claude-sonnet-4-6", 3, 15),
        ("claude-sonnet-4-5", 3, 15),
        ("claude-sonnet-4-0", 3, 15),
        ("claude-haiku-4-5", 1, 5),
        ("claude-3-5-haiku", 0.8, 4),
        ("claude-3-haiku", 0.25, 1.25),
    };

    // 実効の料金表（config で上書き可能）。UI から再計算するため可変。
    private List<(string key, double inP, double outP)> _pricing = new(DefaultPricing);
    // UI 設定（テーマ/通貨/PiP/表示カスタム等）の不透明な JSON。config.json の ui ブロックと
    // snapshot の ui で素通しで往復する（中身の意味はすべて web 側が持つ）。
    private string? _uiJson;
    private const double CacheWrite5mMult = 1.25;
    private const double CacheWrite1hMult = 2.0;
    private const double CacheReadMult = 0.1;

    private static readonly JsonSerializerOptions JsonOpts = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
    };

    // 集計に寄与する 1 行から抜き出した最小限の事実。コストは含めない（単価が変わるたびに
    // 1.5GB を読み直さずに済むよう、コストは畳み込み時に計算する）。
    private readonly struct Row
    {
        public readonly string? Id;
        public readonly string Model;
        public readonly string? Ts;
        public readonly double Epoch;   // UTC エポック秒。timestamp が無い/壊れている場合は NaN
        public readonly long Input, Output, Cw5, Cw1, CRead;

        public Row(string? id, string model, string? ts, double epoch,
                   long input, long output, long cw5, long cw1, long cread)
        {
            Id = id; Model = model; Ts = ts; Epoch = epoch;
            Input = input; Output = output; Cw5 = cw5; Cw1 = cw1; CRead = cread;
        }
    }

    // 1 ファイルのパース結果。共有状態に触らないので並列に作れる。
    private sealed class ParsedFile
    {
        public readonly List<Row> Rows = new();
        public readonly List<string> Cwds = new();  // 出現順（UpdateCanonical は順序非依存なので順不同で可）
        public long Consumed;                       // このパースで消費したバイト数（追記読みでは追記分のみ）
        public ulong TailHash;                      // ファイル先頭からの累計 consumed 直前 512B のハッシュ
    }

    public string ProjectsDir { get; private set; }
    private readonly string _homeDir;              // displayPath の ~ 短縮基準(ProjectsDir 上書きと無関係に実 home)
    private readonly string _defaultProjectsDir;   // 既定の監視ルート(env or ~/.claude/projects)
    private readonly string _configPath;           // %LOCALAPPDATA%/ClaudeTokenMonitor/config.json
    public event Action? Changed;

    private readonly object _lock = new();

    // ---- 導出される集計（Refold() が Row 列から作り直す。正本ではない）----
    private readonly Bucket _total = new();
    private readonly Dictionary<string, Bucket> _byModel = new();
    private readonly Dictionary<string, Bucket> _byProject = new();
    private readonly Dictionary<string, Bucket> _byDay = new(); // "yyyy-MM-dd"(ローカル日付) -> bucket
    // フォルダ(プロジェクトキー) -> 真のルート cwd / それが encode(cwd)==folder か。移動統合用。
    private readonly Dictionary<string, string> _byProjectCanonical = new();
    private readonly Dictionary<string, bool> _byProjectCanonicalMatch = new();
    private readonly HashSet<string> _seenIds = new(StringComparer.Ordinal);
    // 「最後に処理した行の timestamp」ではなく「timestamp の最大値」。前者は走査順に依存する。
    private string? _lastActivity;
    private double _lastActivityEpoch = double.NegativeInfinity;

    // ---- 正本となる事実（これだけが取り込みで更新される）----

    // ファイルの同一性。Size/MtimeNs は「その内容を読んだときに観測した値」でなければならない。
    // 終了時に stat し直した値を古い行データと組にして書くと、次回起動で (size, mtime) が
    // 一致してしまい、古い行を再利用してトークンを静かに失う。
    private readonly struct FileState
    {
        public readonly string Rel;
        public readonly long Size;      // 読んだ時点で観測したサイズ
        public readonly long MtimeNs;   // 読んだ時点で観測した mtime
        public readonly long Consumed;  // 完全行として消費したバイト数
        public readonly ulong TailHash; // Consumed 直前 512B のハッシュ

        public FileState(string rel, long size, long mtimeNs, long consumed, ulong tailHash)
        {
            Rel = rel; Size = size; MtimeNs = mtimeNs; Consumed = consumed; TailHash = tailHash;
        }
    }

    private List<string> _filesOrder = new();                        // 正準順序のファイルパス
    // 取り込みで既存の List を破壊的に書き換えてはならない（追記も新しい List を作って差し替える）。
    // これで CacheSnapshot の浅いコピーが不変になり、キャッシュ組み立てを _lock の外へ出せる。
    private Dictionary<string, List<Row>> _fileRows = new(StringComparer.Ordinal);
    private Dictionary<string, List<string>> _fileCwds = new(StringComparer.Ordinal);
    private Dictionary<string, FileState> _fileState = new(StringComparer.Ordinal);

    private readonly string _startedAt = DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture);

    private Timer? _interval;
    private int _intervalMs;
    private int _tickPending;   // シリアルキューにティックが積まれているか（積み増しの抑止）

    // 集計はすべてこのシリアルワーカ上で行う。UI スレッドは一度も塞がない。
    // （Swift 版の DispatchQueue(label:"tokenmonitor.stats") と同じ役割。スレッドプールに
    //  投げると初回スキャン・ティック・再スキャンが重なりうるので、専用スレッド 1 本に直列化する。）
    private readonly BlockingCollection<Action> _jobs = new(new ConcurrentQueue<Action>());
    private Thread? _worker;

    // スキャン進捗（UI のスケルトン/進捗バー用）。_lock 下で読み書きする。
    private bool _scanning;
    private int _scanFilesDone;
    private int _scanFilesTotal;
    private long _scanBytesDone;
    private long _scanBytesTotal;
    private bool _scanFromCache;
    private readonly object _progressLock = new();
    private double _lastProgressPush;
    private double _lastCacheSave;

    public Stats()
    {
        _homeDir = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        var envDir = Environment.GetEnvironmentVariable("CLAUDE_PROJECTS_DIR");
        _defaultProjectsDir = !string.IsNullOrEmpty(envDir)
            ? envDir
            : Path.Combine(_homeDir, ".claude", "projects");

        var ms = Environment.GetEnvironmentVariable("REFRESH_INTERVAL_MS");
        _intervalMs = int.TryParse(ms, out var v) ? Math.Clamp(v, 500, 600000) : 3000;

        var dataDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "ClaudeTokenMonitor");
        _configPath = Path.Combine(dataDir, "config.json");

        ProjectsDir = _defaultProjectsDir;
        LoadConfig(); // 設定ファイルがあれば projectsDir / intervalMs / pricing を上書き
    }

    // ---- 設定ファイル(config.json)の読み書き --------------------------------
    private void LoadConfig()
    {
        try
        {
            if (!File.Exists(_configPath)) return;
            using var doc = JsonDocument.Parse(File.ReadAllText(_configPath));
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object) return;

            // CLAUDE_PROJECTS_DIR が指定されているときは config.json で上書きしない。
            // 上書きすると、パリティ検証が意図したディレクトリではなく実データを見てしまい、
            // 「一致した」という結果自体が無意味になる。
            var envDir = Environment.GetEnvironmentVariable("CLAUDE_PROJECTS_DIR");
            if (string.IsNullOrEmpty(envDir)
                && root.TryGetProperty("projectsDir", out var pd) && pd.ValueKind == JsonValueKind.String)
            {
                var s = pd.GetString();
                if (!string.IsNullOrWhiteSpace(s)) ProjectsDir = s;
            }
            if (root.TryGetProperty("intervalMs", out var iv) && iv.TryGetInt32(out var ivv))
                _intervalMs = Math.Clamp(ivv, 500, 600000);
            if (root.TryGetProperty("pricing", out var pr) && pr.ValueKind == JsonValueKind.Array)
            {
                var list = ParsePricing(pr);
                if (list.Count > 0) _pricing = list;
            }
            if (root.TryGetProperty("ui", out var uiEl) && uiEl.ValueKind == JsonValueKind.Object)
                _uiJson = uiEl.GetRawText();
        }
        catch { /* 壊れた設定は無視して既定で動く */ }
    }

    private void SaveConfig()
    {
        try
        {
            // ProjectsDir / _pricing は _lock 内で読み一貫させる(_intervalMs は実質アトミック)。
            string pd;
            int ivMs;
            List<(string key, double inP, double outP)> pr;
            string? ui;
            lock (_lock)
            {
                pd = ProjectsDir;
                ivMs = _intervalMs;
                pr = new List<(string, double, double)>(_pricing);
                ui = _uiJson;
            }
            Directory.CreateDirectory(Path.GetDirectoryName(_configPath)!);
            var obj = new Dictionary<string, object?>
            {
                ["projectsDir"] = pd,
                ["intervalMs"] = ivMs,
                ["pricing"] = pr.Select(p => new { key = p.key, @in = p.inP, @out = p.outP }),
            };
            if (ui != null) obj["ui"] = JsonSerializer.Deserialize<JsonElement>(ui);
            File.WriteAllText(_configPath, JsonSerializer.Serialize(obj, JsonOpts));
        }
        catch { /* 保存失敗は致命的ではない */ }
    }

    private static List<(string key, double inP, double outP)> ParsePricing(JsonElement arr)
    {
        var list = new List<(string, double, double)>();
        foreach (var e in arr.EnumerateArray())
        {
            if (e.ValueKind != JsonValueKind.Object) continue;
            if (!e.TryGetProperty("key", out var k) || k.ValueKind != JsonValueKind.String) continue;
            var key = k.GetString();
            if (string.IsNullOrEmpty(key)) continue;
            double inP = e.TryGetProperty("in", out var ie) && ie.TryGetDouble(out var iv) ? iv : 0;
            double outP = e.TryGetProperty("out", out var oe) && oe.TryGetDouble(out var ov) ? ov : 0;
            list.Add((key, inP, outP));
        }
        return list;
    }

    private (double inP, double outP) PriceFor(string model)
    {
        foreach (var p in _pricing)
            if (model == p.key || model.StartsWith(p.key, StringComparison.Ordinal))
                return (p.inP, p.outP);
        return (5, 25); // フォールバック
    }

    // ---- 起動と定期更新 ------------------------------------------------------

    // タイマーを張らずに一度だけ集計する（--dump-snapshot 用。同期実行）。
    public void ScanOnce() => FullScan();

    // 初回スキャンをバックグラウンドで走らせ、終わってから定期タイマーを張る。
    // 呼び出し元(Loaded ハンドラ)は即座に返るので、UI スレッドは一度も塞がらない。
    public void Start()
    {
        _worker = new Thread(WorkerLoop)
        {
            IsBackground = true,
            Name = "tokenmonitor.stats",
        };
        _worker.Start();
        Enqueue(() =>
        {
            FullScan();
            ArmTimer();
        });
    }

    // スキャン系の仕事をシリアルワーカへ積む（初回スキャン・ティック・再スキャン・パス変更）。
    private void Enqueue(Action job)
    {
        try { _jobs.Add(job); }
        catch (InvalidOperationException) { /* 終了処理でキューを閉じた後 */ }
    }

    private void WorkerLoop()
    {
        foreach (var job in _jobs.GetConsumingEnumerable())
        {
            try { job(); }
            catch { /* 1 件の失敗でワーカを殺さない */ }
        }
    }

    // ワーカ上でのみ呼ぶ。
    private void ArmTimer()
    {
        _interval = new Timer(_ =>
        {
            // ワーカがスキャン中なら次のティックは積まない（Swift 版の ticking フラグと同じ）。
            if (Interlocked.Exchange(ref _tickPending, 1) == 1) return;
            Enqueue(() =>
            {
                try { Tick(); }
                finally { Interlocked.Exchange(ref _tickPending, 0); }
            });
        }, null, _intervalMs, _intervalMs);
    }

    // 更新間隔をミリ秒で変更（UI/環境変数から）。設定ファイルへも保存。
    public void SetInterval(int ms)
    {
        var clamped = Math.Clamp(ms, 500, 600000);
        Enqueue(() =>
        {
            _intervalMs = clamped;
            _interval?.Change(clamped, clamped);
            SaveConfig();
        });
    }

    // 監視対象パスを変更して再スキャン。空文字なら既定へ戻す。
    // 再スキャンはワーカ上で走らせ、UI スレッドを塞がない。
    public void SetProjectsDir(string? path)
    {
        var trimmed = path?.Trim() ?? "";
        Enqueue(() =>
        {
            lock (_lock)
            {
                ProjectsDir = string.IsNullOrEmpty(trimmed) ? _defaultProjectsDir : trimmed;
            }
            FullScan();
            SaveConfig();
        });
    }

    // 全ファイルを読み直す（リセット）。キャッシュは信用せず捨てる。
    public void Rescan() => Enqueue(() => FullScan(useCache: false));

    // モデル単価を上書きする。コストは Row からの再畳み込みで作り直せるので、
    // ディスクを一切読み直さない（旧実装はここで 1.5GB を再パースしていた）。
    public void SetPricing(List<(string key, double inP, double outP)> pricing)
    {
        Enqueue(() =>
        {
            lock (_lock)
            {
                _pricing = (pricing != null && pricing.Count > 0)
                    ? pricing
                    : new List<(string, double, double)>(DefaultPricing);
                Refold();
            }
            SaveConfig();
            Changed?.Invoke();
        });
    }

    // UI から受け取った JSON 配列でモデル単価を更新。
    public void SetPricingFromJson(JsonElement arr) => SetPricing(ParsePricing(arr));

    // UI 設定（テーマ/通貨/PiP/表示カスタム等の不透明な JSON）を保存する。
    // 集計には影響しないため再スキャンしない。
    public void SetUi(JsonElement settings)
    {
        var raw = settings.GetRawText();
        lock (_lock) { _uiJson = raw; }
        SaveConfig();
    }

    // タイマーを停止し、キャッシュを書き出す（ウィンドウ終了時に呼ぶ）。
    //
    // ここで stat をやり直してはならない。終了時に観測した新しい (size, mtime) を、最後の
    // ティック時点の古い行データと組にして書くと、次回起動の再利用判定 (size, mtime が一致)
    // が通ってしまい、最後のティック以降に追記された分を永久に読まなくなる。書き出すのは
    // 「そのファイルを読んだときに観測した値」だけである。
    public void Stop()
    {
        _interval?.Dispose();
        _interval = null;
        try { _jobs.CompleteAdding(); } catch { /* 二重呼び出し */ }

        string root;
        CacheSnapshot? snap;
        lock (_lock)
        {
            root = ProjectsDir;
            snap = _filesOrder.Count == 0 ? null : Snapshot();
        }
        if (snap != null) WriteCache(root, CacheText(snap));   // 組み立ては _lock の外
    }

    // ---- ファイル列挙 --------------------------------------------------------

    private sealed class FileEntry
    {
        public readonly string Path;
        public readonly string Rel;      // ProjectsDir からの相対パス（キャッシュのキー。区切りは常に '/'）
        public readonly long Size;
        public readonly long MtimeNs;
        public readonly byte[] SortKey;  // (プロジェクトフォルダ, フォルダ内の相対パス) の UTF-8 バイト列

        public FileEntry(string path, string rel, long size, long mtimeNs, byte[] sortKey)
        {
            Path = path; Rel = rel; Size = size; MtimeNs = mtimeNs; SortKey = sortKey;
        }
    }

    private static long MtimeNs(FileSystemInfo f)
        => (f.LastWriteTimeUtc.Ticks - DateTime.UnixEpoch.Ticks) * 100;

    // root からの相対パスを '/' 区切りで返す（キャッシュのキーと走査順キーの基準）。
    private static string RelativeTo(string root, string path)
    {
        // 区切りを先に '/' へ正規化してから prefix を比較する。Windows では
        // ProjectsDir(環境変数由来で '/' 混じりになりうる)と f.FullName('\\' 区切り)の
        // 区切りが食い違い、正規化前だと StartsWith が外れて絶対パスを返してしまう。
        // すると ProjectNameFromFile の IndexOf('/') が "D:" を切り出し、全ファイルが
        // 1 つのプロジェクトに畳まれて数値が壊れる。
        root = root.Replace('\\', '/');
        path = path.Replace('\\', '/');
        if (path.StartsWith(root, StringComparison.Ordinal))
            return path.Substring(root.Length).TrimStart('/');
        return path;
    }

    // ProjectsDir 配下の *.jsonl を列挙し、サイズと mtime も取る（進捗バーの分母＆キャッシュ検証）。
    //
    // 走査順は (プロジェクトフォルダ名, フォルダ内の相対パス) の UTF-8 バイト昇順に固定する
    // （= scripts/ref_merge.py が「ディレクトリを sorted、その中のファイルを sorted」で採る
    // 2 段の順序）。重複排除が message.id の先勝ちで、重複コピー間で usage が食い違う ID が
    // 存在するため、走査順は表示される金額を左右する。OS の列挙順(Directory.EnumerateFiles)に
    // 任せると 3 版で数値がずれる。
    //
    // フルパスを平坦にソートしてはならない。フォルダ名が別のフォルダ名の接頭辞になっている
    // 場合(例: `-x-mermaid-local-editor` と `-x-mermaid-local-editor--claude-worktrees-…`)、
    // 共通接頭辞の次のバイトが区切りの `/`(0x2F) と `-`(0x2D) になり、`-` の方が小さいので
    // worktree 側が先に来てしまう。フォルダとその中の相対パスを NUL(0x00、パスに出現しえない)
    // で区切ってキーにすれば 2 段ソートと一致する。
    //
    // 比較は必ず序数(バイト)で行う。CultureInfo に依存する比較は使わない。
    private List<FileEntry> EnumerateFiles()
    {
        string root;
        lock (_lock) { root = ProjectsDir; }

        var outList = new List<FileEntry>(8192);
        if (!Directory.Exists(root)) return outList;

        var stack = new Stack<(string dir, string rel)>();
        stack.Push((root, ""));

        while (stack.Count > 0)
        {
            var (dir, rel) = stack.Pop();
            FileSystemInfo[] entries;
            try { entries = new DirectoryInfo(dir).GetFileSystemInfos(); }
            catch { continue; }

            foreach (var e in entries)
            {
                var childRel = rel.Length == 0 ? e.Name : rel + "/" + e.Name;
                // ここに readdir(3) の d_type 相当の落とし穴は無い。Windows の Win32 列挙は常に
                // 属性を返し、Unix の .NET も d_type が DT_UNKNOWN/DT_LNK のときは内部で stat に
                // 落ちて種別を確定させる。つまり DirectoryInfo かどうかの判定は信用してよく、
                // mac 版のような stat フォールバックを自前で足す必要はない。
                if (e is DirectoryInfo d)
                {
                    // シンボリックリンクの先がディレクトリでも辿らない（ループを踏まないため）。
                    if ((e.Attributes & FileAttributes.ReparsePoint) != 0) continue;
                    stack.Push((d.FullName, childRel));
                    continue;
                }
                if (e is not FileInfo f) continue;
                if (!f.Name.EndsWith(".jsonl", StringComparison.Ordinal)) continue;
                long size;
                long mtime;
                try { size = f.Length; mtime = MtimeNs(f); }
                catch { continue; }
                outList.Add(new FileEntry(f.FullName, childRel, size, mtime, SortKey(childRel)));
            }
        }

        outList.Sort(static (a, b) =>
            ((ReadOnlySpan<byte>)a.SortKey).SequenceCompareTo(b.SortKey));
        return outList;
    }

    // ProjectsDir からの相対パスを (フォルダ, 残り) に割り、NUL 区切りのバイト列にする。
    private static byte[] SortKey(string rel)
    {
        var utf8 = Encoding.UTF8.GetBytes(rel);
        var key = new byte[utf8.Length + 1];
        int n = 0;
        bool seenSlash = false;
        foreach (var b in utf8)
        {
            if (b == 0x2f && !seenSlash)   // 最初の '/' = フォルダとファイルの境目
            {
                seenSlash = true;
                key[n++] = 0x00;
                continue;
            }
            key[n++] = b;
        }
        if (!seenSlash) key[n++] = 0x00;   // フォルダ直下に無いファイル(通常は無い)
        Array.Resize(ref key, n);
        return key;
    }

    // ---- 永続キャッシュ ------------------------------------------------------
    //
    // ファイル単位の「集計値」はキャッシュできない。寄与行の 63.5% がファイルを跨いだ
    // 重複 ID なので、per-file の合計を足すと二重計上する。保存するのは合計ではなく、
    // 身元(message.id)を持つ Row 列である。
    //
    // キャッシュは導出物であって真実の源ではない。スキーマ版・サイズ・mtime・末尾ハッシュの
    // いずれかの検証に失敗したら黙って捨て、そのファイルを読み直す。
    //
    // 書式（3 言語で JSON パーサ無しに読み書きできるタブ区切り。mac/linux 版と同一）:
    //   #CTMR<TAB><schemaVersion>
    //   F<TAB>relPath<TAB>size<TAB>mtimeNs<TAB>consumed<TAB>tailHash<TAB>cwdCount<TAB>rowCount
    //   C<TAB>cwd                                                   (cwdCount 行)
    //   R<TAB>id<TAB>model<TAB>ts<TAB>in<TAB>out<TAB>cw5<TAB>cw1<TAB>cread   (rowCount 行)
    // `\` `\t` `\n` `\r` はエスケープする。null は `\N`（実データからは生成されえない）。
    private const int CacheSchemaVersion = 1;

    private sealed class CacheEntry
    {
        public long Size;
        public long MtimeNs;
        public long Consumed;
        public ulong TailHash;
        public List<string> Cwds = new();
        public List<Row> Rows = new();
    }

    private static ulong Fnv1a64(ReadOnlySpan<byte> bytes)
    {
        ulong h = 0xcbf2_9ce4_8422_2325;
        foreach (var b in bytes)
        {
            h ^= b;
            h *= 0x0000_0100_0000_01b3;
        }
        return h;
    }

    private static ulong Fnv1a64(string s) => Fnv1a64(Encoding.UTF8.GetBytes(s));

    // consumed 直前の最大 512 バイトのハッシュ。サイズと mtime が同じまま中身を
    // 書き換えられた場合や、追記だと思った前半が実は書き換わっていた場合を検知する。
    private static ulong TailHash(string path, long consumed)
    {
        if (consumed <= 0) return 0;
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            return TailHash(fs, consumed);
        }
        catch { return 0; }
    }

    private static ulong TailHash(FileStream fs, long consumed)
    {
        if (consumed <= 0) return 0;
        try
        {
            int n = (int)Math.Min(512, consumed);
            fs.Seek(consumed - n, SeekOrigin.Begin);
            Span<byte> buf = stackalloc byte[512];
            var slice = buf.Slice(0, n);
            int read = 0;
            while (read < n)
            {
                int r = fs.Read(slice.Slice(read));
                if (r <= 0) break;
                read += r;
            }
            if (read != n) return 0;
            return Fnv1a64(slice);
        }
        catch { return 0; }
    }

    private string CacheFilePath(string dir)
    {
        var baseDir = Path.GetDirectoryName(_configPath)!;
        var key = Fnv1a64(dir).ToString("x16", CultureInfo.InvariantCulture);
        return Path.Combine(baseDir, "cache", key + ".txt");
    }

    private static void AppendEscaped(StringBuilder sb, string? s)
    {
        if (s == null) { sb.Append("\\N"); return; }
        foreach (var c in s)
        {
            switch (c)
            {
                case '\\': sb.Append("\\\\"); break;
                case '\t': sb.Append("\\t"); break;
                case '\n': sb.Append("\\n"); break;
                case '\r': sb.Append("\\r"); break;
                default: sb.Append(c); break;
            }
        }
    }

    private static string? Unescape(string s)
    {
        if (s == "\\N") return null;
        if (s.IndexOf('\\') < 0) return s;
        var sb = new StringBuilder(s.Length);
        for (int i = 0; i < s.Length; i++)
        {
            if (s[i] != '\\') { sb.Append(s[i]); continue; }
            if (++i >= s.Length) break;
            switch (s[i])
            {
                case '\\': sb.Append('\\'); break;
                case 't': sb.Append('\t'); break;
                case 'n': sb.Append('\n'); break;
                case 'r': sb.Append('\r'); break;
                default: sb.Append(s[i]); break;
            }
        }
        return sb.ToString();
    }

    // 16MB を string に起こして Split すると 18 万個の部分文字列ができて数百 ms 溶ける。
    // 生バイトのまま行とフィールドに切る。
    private static int FieldRanges(ReadOnlySpan<byte> line, Span<int> starts, Span<int> ends)
    {
        int n = 0;
        int s = 0;
        for (int i = 0; i < line.Length && n < starts.Length - 1; i++)
        {
            if (line[i] != 0x09) continue;
            starts[n] = s; ends[n] = i; n++;
            s = i + 1;
        }
        starts[n] = s; ends[n] = line.Length; n++;
        return n;
    }

    // 壊れた/細工されたキャッシュに巨大な数値が入っていても、黙って別の値に化けてはならない。
    // C# の既定は unchecked なので `v * 10 + d` は静かに折り返す。折り返した size/consumed を
    // 「正しい」と信じると、読むべき範囲を取り違えて金額が狂う。桁あふれを検出して false を
    // 返し、キャッシュ全体を捨ててフルスキャンに落ちる。
    private static bool ParseLong(ReadOnlySpan<byte> b, out long value)
    {
        value = 0;
        if (b.Length == 0) return false;
        bool neg = false;
        int i = 0;
        if (b[0] == 0x2d) { neg = true; i = 1; }
        if (i >= b.Length) return false;
        long v = 0;
        for (; i < b.Length; i++)
        {
            byte c = b[i];
            if (c < 0x30 || c > 0x39) return false;
            int d = c - 0x30;
            if (v > (long.MaxValue - d) / 10) return false;   // 桁あふれ
            v = v * 10 + d;
        }
        value = neg ? -v : v;
        return true;
    }

    private static bool ParseULong(ReadOnlySpan<byte> b, out ulong value)
    {
        value = 0;
        if (b.Length == 0) return false;
        ulong v = 0;
        foreach (var c in b)
        {
            if (c < 0x30 || c > 0x39) return false;
            ulong d = (ulong)(c - 0x30);
            if (v > (ulong.MaxValue - d) / 10) return false;  // 桁あふれ
            v = v * 10 + d;
        }
        value = v;
        return true;
    }

    // `\N` は null。それ以外はエスケープを戻した文字列。
    private static string? Text(ReadOnlySpan<byte> b)
    {
        if (b.Length == 2 && b[0] == 0x5c && b[1] == 0x4e) return null;
        var s = Encoding.UTF8.GetString(b);
        return s.IndexOf('\\') >= 0 ? Unescape(s) : s;
    }

    // 次の行を切り出して pos を進める（ローカル関数は ref struct を捕捉できないので static メソッド）。
    private static ReadOnlySpan<byte> NextLine(ReadOnlySpan<byte> buf, ref int pos)
    {
        if (pos >= buf.Length) return default;
        var rest = buf.Slice(pos);
        int nl = rest.IndexOf((byte)0x0a);
        if (nl < 0) { pos = buf.Length; return rest; }
        pos += nl + 1;
        return rest.Slice(0, nl);
    }

    private Dictionary<string, CacheEntry> LoadCache(string dir)
    {
        var empty = new Dictionary<string, CacheEntry>(StringComparer.Ordinal);
        byte[] data;
        try
        {
            var path = CacheFilePath(dir);
            if (!File.Exists(path)) return empty;
            data = File.ReadAllBytes(path);
        }
        catch { return empty; }
        if (data.Length <= 8) return empty;

        var outMap = new Dictionary<string, CacheEntry>(8192, StringComparer.Ordinal);
        // モデル名は数種類しかないので intern して 15 万回の string 生成を避ける。
        var modelPool = new Dictionary<string, string>(StringComparer.Ordinal);

        var buf = (ReadOnlySpan<byte>)data;
        int pos = 0;
        Span<int> fs = stackalloc int[16];
        Span<int> fe = stackalloc int[16];

        var header = NextLine(buf, ref pos);
        int hn = FieldRanges(header, fs, fe);
        if (hn < 2
            || !header.Slice(fs[0], fe[0] - fs[0]).SequenceEqual("#CTMR"u8)
            || !ParseLong(header.Slice(fs[1], fe[1] - fs[1]), out var ver)
            || ver != CacheSchemaVersion)
        {
            return empty;
        }

        while (pos < buf.Length)
        {
            var line = NextLine(buf, ref pos);
            if (line.Length == 0) continue;    // 末尾の改行が生む空行
            int n = FieldRanges(line, fs, fe);
            if (n < 8 || line[fs[0]] != (byte)'F') return empty;   // 壊れている: キャッシュ全体を捨てる

            var rel = Text(line.Slice(fs[1], fe[1] - fs[1]));
            if (rel == null
                || !ParseLong(line.Slice(fs[2], fe[2] - fs[2]), out var size)
                || !ParseLong(line.Slice(fs[3], fe[3] - fs[3]), out var mtime)
                || !ParseLong(line.Slice(fs[4], fe[4] - fs[4]), out var consumed)
                || !ParseULong(line.Slice(fs[5], fe[5] - fs[5]), out var th)
                || !ParseLong(line.Slice(fs[6], fe[6] - fs[6]), out var cwdCount)
                || !ParseLong(line.Slice(fs[7], fe[7] - fs[7]), out var rowCount)
                || cwdCount < 0 || rowCount < 0
                // 細工されたキャッシュの巨大な件数で List の事前確保がクラッシュしないよう、
                // 残りバイト数で上限を抑える(1 行は最低 1 バイトなので、これ以上は続かない)。
                // これで (int) キャストも安全になる。
                || cwdCount > buf.Length - pos || rowCount > buf.Length - pos)
            {
                return empty;
            }

            var entry = new CacheEntry
            {
                Size = size, MtimeNs = mtime, Consumed = consumed, TailHash = th,
                Cwds = new List<string>((int)cwdCount),
                Rows = new List<Row>((int)rowCount),
            };

            for (long i = 0; i < cwdCount; i++)
            {
                if (pos >= buf.Length) return empty;
                var cl = NextLine(buf, ref pos);
                int cn = FieldRanges(cl, fs, fe);
                if (cn < 2 || cl[fs[0]] != (byte)'C') return empty;
                var v = Text(cl.Slice(fs[1], fe[1] - fs[1]));
                if (v == null) return empty;
                entry.Cwds.Add(v);
            }

            for (long i = 0; i < rowCount; i++)
            {
                if (pos >= buf.Length) return empty;
                var rl = NextLine(buf, ref pos);
                int rn = FieldRanges(rl, fs, fe);
                if (rn < 9 || rl[fs[0]] != (byte)'R') return empty;
                var rawModel = Text(rl.Slice(fs[2], fe[2] - fs[2]));
                if (rawModel == null
                    || !ParseLong(rl.Slice(fs[4], fe[4] - fs[4]), out var inp)
                    || !ParseLong(rl.Slice(fs[5], fe[5] - fs[5]), out var outp)
                    || !ParseLong(rl.Slice(fs[6], fe[6] - fs[6]), out var w5)
                    || !ParseLong(rl.Slice(fs[7], fe[7] - fs[7]), out var w1)
                    || !ParseLong(rl.Slice(fs[8], fe[8] - fs[8]), out var cr))
                {
                    return empty;
                }
                if (!modelPool.TryGetValue(rawModel, out var model))
                {
                    model = rawModel;
                    modelPool[rawModel] = model;
                }
                var ts = Text(rl.Slice(fs[3], fe[3] - fs[3]));
                var id = Text(rl.Slice(fs[1], fe[1] - fs[1]));
                entry.Rows.Add(new Row(id, model, ts, ts != null ? ParseEpoch(ts) : double.NaN,
                                       inp, outp, w5, w1, cr));
            }

            outMap[rel] = entry;
        }
        return outMap;
    }

    // 書き出す内容を _lock 下でコピーする。16MB のテキスト組み立ては _lock の外でやる。
    // _lock 下でやると SnapshotJson がその間ずっと待たされ、UI が 300ms 級で固まる。
    //
    // 辞書は浅くコピーするだけでよい。取り込みは既存の List を破壊的に書き換えず、追記でも
    // 新しい List を作って差し替えるので、コピーした参照の指す中身は以後変化しない
    // （Swift 版の配列/辞書が COW 値型であることに対応する規律）。
    private sealed class CacheSnapshot
    {
        public readonly List<string> Order;
        public readonly Dictionary<string, FileState> State;
        public readonly Dictionary<string, List<Row>> Rows;
        public readonly Dictionary<string, List<string>> Cwds;

        public CacheSnapshot(List<string> order,
                             Dictionary<string, FileState> state,
                             Dictionary<string, List<Row>> rows,
                             Dictionary<string, List<string>> cwds)
        {
            Order = order; State = state; Rows = rows; Cwds = cwds;
        }
    }

    // _lock 下で呼ぶ。
    private CacheSnapshot Snapshot() => new(
        _filesOrder,
        new Dictionary<string, FileState>(_fileState, StringComparer.Ordinal),
        new Dictionary<string, List<Row>>(_fileRows, StringComparer.Ordinal),
        new Dictionary<string, List<string>>(_fileCwds, StringComparer.Ordinal));

    // _lock の外で呼ぶ。
    private static string CacheText(CacheSnapshot s)
    {
        var sb = new StringBuilder(1 << 24);
        sb.Append("#CTMR\t").Append(CacheSchemaVersion).Append('\n');
        foreach (var path in s.Order)
        {
            if (!s.State.TryGetValue(path, out var st)) continue;
            var cwds = s.Cwds.TryGetValue(path, out var cs) ? cs : null;
            var rows = s.Rows.TryGetValue(path, out var rs) ? rs : null;

            sb.Append("F\t");
            AppendEscaped(sb, st.Rel);
            sb.Append('\t').Append(st.Size)
              .Append('\t').Append(st.MtimeNs)
              .Append('\t').Append(st.Consumed)
              .Append('\t').Append(st.TailHash)
              .Append('\t').Append(cwds?.Count ?? 0)
              .Append('\t').Append(rows?.Count ?? 0)
              .Append('\n');

            if (cwds != null)
                foreach (var c in cwds)
                {
                    sb.Append("C\t");
                    AppendEscaped(sb, c);
                    sb.Append('\n');
                }

            if (rows != null)
                foreach (var r in rows)
                {
                    sb.Append("R\t");
                    AppendEscaped(sb, r.Id);
                    sb.Append('\t');
                    AppendEscaped(sb, r.Model);
                    sb.Append('\t');
                    AppendEscaped(sb, r.Ts);
                    sb.Append('\t').Append(r.Input)
                      .Append('\t').Append(r.Output)
                      .Append('\t').Append(r.Cw5)
                      .Append('\t').Append(r.Cw1)
                      .Append('\t').Append(r.CRead)
                      .Append('\n');
                }
        }
        return sb.ToString();
    }

    private void WriteCache(string dir, string text)
    {
        try
        {
            var path = CacheFilePath(dir);
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            // 一時ファイル + アトミック置換。書き込み失敗は致命的ではない（次回フルスキャンに落ちるだけ）。
            var tmp = path + ".tmp";
            File.WriteAllBytes(tmp, Encoding.UTF8.GetBytes(text));
            File.Move(tmp, path, overwrite: true);
        }
        catch { /* 書けなくても動作は続く */ }
        _lastCacheSave = Now();
    }

    // ---- スキャン ------------------------------------------------------------

    // CTM_PROFILE=1 で各段の所要時間を stderr に出す（起動時間の回帰を測るため）。
    private static readonly bool Profiling =
        Environment.GetEnvironmentVariable("CTM_PROFILE") == "1";

    private static double Now() =>
        DateTimeOffset.UtcNow.ToUnixTimeMilliseconds() / 1000.0;

    private static double Mark(string label, double since)
    {
        var now = Now();
        if (Profiling)
            Console.Error.WriteLine(
                string.Format(CultureInfo.InvariantCulture, "[prof] {0,-14} {1,6:F1} ms",
                              label, (now - since) * 1000));
        return now;
    }

    private const int Reuse = 0, Append = 1, Full = 2;

    // 既知の状態（キャッシュ or メモリ）。
    private readonly struct Known
    {
        public readonly long Size;
        public readonly long MtimeNs;
        public readonly long Consumed;
        public readonly ulong TailHash;

        public Known(long size, long mtimeNs, long consumed, ulong tailHash)
        {
            Size = size; MtimeNs = mtimeNs; Consumed = consumed; TailHash = tailHash;
        }
    }

    // 既知の状態と現在の (size, mtime) から読み方を決める。FullScan と Tick で同じ規則を使う。
    //
    //   Reuse : (size, mtime) が一致 = 変化なし。ファイルを開かない。
    //   Append: 伸びている。前半が書き換わっていないことを末尾ハッシュで確認して追記分だけ読む。
    //   Full  : それ以外（縮んだ・同サイズで中身が変わった・未知）。0 から読み直す。
    //
    // 同サイズのまま中身が書き換えられた場合、mtime は必ず変わるので Reuse には入らず、
    // f.Size > Consumed も成り立たない（Consumed == Size）ので Append にも入らず、Full になる。
    // size しか見ずに mtime を見ないと、この書き換えを永久に取りこぼす。
    private static int PlanFor(FileEntry f, in Known? known, out long from)
    {
        from = 0;
        if (known == null) return Full;
        var k = known.Value;
        if (k.Size == f.Size && k.MtimeNs == f.MtimeNs) return Reuse;
        if (f.Size > k.Consumed && TailHash(f.Path, k.Consumed) == k.TailHash)
        {
            from = k.Consumed;
            return Append;
        }
        return Full;
    }

    // 監視対象がディレクトリとして見えるか。ネットワークボリュームや、UI から指定したパスが
    // 一時的に見えなくなることがある。そのとき列挙は空を返すが、それを「全部消えた」と解釈して
    // 集計とキャッシュを捨ててはならない。
    private static bool ProjectsDirIsReadable(string root)
    {
        try { return Directory.Exists(root); }
        catch { return false; }
    }

    // ワーカ上でのみ呼ぶ。UI スレッドからは決して呼ばない。
    // パースを並列に回し、集計状態は最後にまとめて差し替える（途中でゼロを表示しない）。
    private void FullScan(bool useCache = true)
    {
        var t = Now();
        string root;
        lock (_lock) { root = ProjectsDir; }

        if (!ProjectsDirIsReadable(root))
        {
            lock (_lock) { _scanning = false; }
            Changed?.Invoke();
            return;
        }

        var files = EnumerateFiles();
        t = Mark("enumerate", t);
        var cache = useCache ? LoadCache(root) : new Dictionary<string, CacheEntry>(StringComparer.Ordinal);
        t = Mark("loadCache", t);

        var plan = new int[files.Count];
        var entry = new CacheEntry?[files.Count];
        var work = new List<(int fileIdx, long offset, long bytes)>();
        var workIdx = new int[files.Count];
        Array.Fill(workIdx, -1);

        for (int i = 0; i < files.Count; i++)
        {
            var f = files[i];
            Known? known = cache.TryGetValue(f.Rel, out var c)
                ? new Known(c.Size, c.MtimeNs, c.Consumed, c.TailHash)
                : null;
            switch (PlanFor(f, known, out var from))
            {
                case Reuse:
                    plan[i] = Reuse;
                    entry[i] = c;
                    break;
                case Append:
                    plan[i] = Append;
                    entry[i] = c;
                    workIdx[i] = work.Count;
                    work.Add((i, from, f.Size - from));
                    break;
                default:
                    plan[i] = Full;
                    workIdx[i] = work.Count;
                    work.Add((i, 0, f.Size));
                    break;
            }
        }

        t = Mark("plan", t);

        int reuseCount = plan.Count(p => p == Reuse);
        long bytesToParse = work.Sum(w => w.bytes);

        lock (_lock)
        {
            _scanning = true;
            _scanFilesDone = 0;
            _scanFilesTotal = work.Count;
            _scanBytesDone = 0;
            _scanBytesTotal = bytesToParse;
            _scanFromCache = reuseCount > 0;
        }
        PushProgress(force: true);

        // パースは共有状態に触らないので並列に回せる。畳み込み(先勝ち dedup)だけが順序に
        // 依存するので、そこは後段で正準順序に直列に行う。
        var results = new ParsedFile?[work.Count];
        if (work.Count > 0)
        {
            int doneFiles = 0;
            long doneBytes = 0;
            Parallel.For(0, work.Count, w =>
            {
                var job = work[w];
                results[w] = ParseFile(files[job.fileIdx].Path, job.offset);

                int df = Interlocked.Increment(ref doneFiles);
                long db = Interlocked.Add(ref doneBytes, job.bytes);
                lock (_lock)
                {
                    _scanFilesDone = df;
                    _scanBytesDone = db;
                }
                PushProgress(force: false);
            });
        }

        t = Mark("parse", t);

        CacheSnapshot? snap;
        lock (_lock)
        {
            _filesOrder = files.Select(f => f.Path).ToList();
            // 4,875 件を入れる辞書を空から育てると再ハッシュだけで 130ms 溶ける。
            _fileRows = new Dictionary<string, List<Row>>(files.Count, StringComparer.Ordinal);
            _fileCwds = new Dictionary<string, List<string>>(files.Count, StringComparer.Ordinal);
            _fileState = new Dictionary<string, FileState>(files.Count, StringComparer.Ordinal);

            // (size, mtime) は「その内容を読んだときに観測した値」を記録する。Reuse のファイルは
            // 「今の (size, mtime) がキャッシュのそれと一致した」ことが判定条件なので、今回の
            // 列挙値をそのまま持たせてよい。
            for (int i = 0; i < files.Count; i++)
            {
                var f = files[i];
                switch (plan[i])
                {
                    case Reuse:
                    {
                        var c = entry[i];
                        if (c == null) continue;
                        _fileRows[f.Path] = c.Rows;
                        if (c.Cwds.Count > 0) _fileCwds[f.Path] = c.Cwds;
                        _fileState[f.Path] = new FileState(f.Rel, f.Size, f.MtimeNs, c.Consumed, c.TailHash);
                        break;
                    }
                    case Append:
                    {
                        var c = entry[i];
                        if (c == null) continue;
                        var rows = c.Rows;
                        var cwds = c.Cwds;
                        var consumed = c.Consumed;
                        var th = c.TailHash;
                        var pf = workIdx[i] >= 0 ? results[workIdx[i]] : null;
                        if (pf != null)
                        {
                            rows.AddRange(pf.Rows);     // c は今回のスキャン限りのローカル。共有していない。
                            foreach (var cw in pf.Cwds)
                                if (!cwds.Contains(cw)) cwds.Add(cw);
                            consumed += pf.Consumed;
                            th = pf.TailHash;
                        }
                        _fileRows[f.Path] = rows;
                        if (cwds.Count > 0) _fileCwds[f.Path] = cwds;
                        _fileState[f.Path] = new FileState(f.Rel, f.Size, f.MtimeNs, consumed, th);
                        break;
                    }
                    default:
                    {
                        var pf = workIdx[i] >= 0 ? results[workIdx[i]] : null;
                        if (pf == null) continue;
                        _fileRows[f.Path] = pf.Rows;
                        if (pf.Cwds.Count > 0) _fileCwds[f.Path] = pf.Cwds;
                        _fileState[f.Path] = new FileState(f.Rel, f.Size, f.MtimeNs, pf.Consumed, pf.TailHash);
                        break;
                    }
                }
            }

            t = Mark("commit", t);
            Refold();
            t = Mark("refold", t);
            _scanning = false;
            // キャッシュに反映すべき変化があるときだけ書き戻す。
            bool dirty = work.Count > 0 || cache.Count != files.Count;
            snap = dirty ? Snapshot() : null;
        }

        Changed?.Invoke();
        if (snap != null) WriteCache(root, CacheText(snap));   // 組み立ては _lock の外
        Mark("saveCache", t);
    }

    // 追記・新規・削除のあったファイルだけを読み直し、変化があれば畳み込みし直す。
    // 何も変わっていなければ stat スイープだけで終わる。
    private void Tick()
    {
        string root;
        lock (_lock) { root = ProjectsDir; }

        // 監視対象が一時的に見えないだけのときに、集計とキャッシュを捨ててはならない。
        if (!ProjectsDirIsReadable(root))
        {
            Changed?.Invoke();
            return;
        }

        var files = EnumerateFiles();
        var order = files.Select(f => f.Path).ToList();

        Dictionary<string, FileState> known;
        bool orderChanged;
        lock (_lock)
        {
            known = new Dictionary<string, FileState>(_fileState, StringComparer.Ordinal);
            orderChanged = !_filesOrder.SequenceEqual(order, StringComparer.Ordinal);
        }

        // FullScan と同じ規則で読み方を決める。size だけを見て mtime を見ないと、
        // 同サイズのまま中身が書き換えられたファイルが永久に見えなくなる。
        var work = new List<(FileEntry entry, long offset, bool replace)>();
        foreach (var f in files)
        {
            Known? k = known.TryGetValue(f.Path, out var st)
                ? new Known(st.Size, st.MtimeNs, st.Consumed, st.TailHash)
                : null;
            switch (PlanFor(f, k, out var from))
            {
                case Reuse: break;
                case Append: work.Add((f, from, false)); break;
                default: work.Add((f, 0, true)); break;
            }
        }

        var results = new ParsedFile?[work.Count];
        if (work.Count > 0)
            Parallel.For(0, work.Count, i => results[i] = ParseFile(work[i].entry.Path, work[i].offset));

        CacheSnapshot? snap;
        lock (_lock)
        {
            bool changed = orderChanged;
            for (int i = 0; i < work.Count; i++)
            {
                var pf = results[i];
                if (pf == null) continue;
                var f = work[i].entry;
                if (work[i].replace)
                {
                    _fileRows[f.Path] = pf.Rows;
                    _fileCwds[f.Path] = pf.Cwds;
                    _fileState[f.Path] = new FileState(f.Rel, f.Size, f.MtimeNs, pf.Consumed, pf.TailHash);
                    changed = true;
                }
                else
                {
                    // 既存の List を破壊的に書き換えず、新しい List に差し替える。CacheSnapshot が
                    // 浅いコピーで済むのはこの規律のおかげ（_lock の外でキャッシュを組み立てられる）。
                    var old = _fileRows.TryGetValue(f.Path, out var rs) ? rs : null;
                    var rows = new List<Row>((old?.Count ?? 0) + pf.Rows.Count);
                    if (old != null) rows.AddRange(old);
                    rows.AddRange(pf.Rows);
                    _fileRows[f.Path] = rows;

                    if (pf.Cwds.Count > 0)
                    {
                        var oldC = _fileCwds.TryGetValue(f.Path, out var cs) ? cs : null;
                        var cwds = oldC != null ? new List<string>(oldC) : new List<string>();
                        foreach (var cw in pf.Cwds)
                            if (!cwds.Contains(cw)) cwds.Add(cw);
                        _fileCwds[f.Path] = cwds;
                    }
                    _fileState[f.Path] = new FileState(f.Rel, f.Size, f.MtimeNs,
                                                       work[i].offset + pf.Consumed, pf.TailHash);
                    changed = true;
                }
            }

            // 消えたファイルを落とす
            if (orderChanged)
            {
                var live = new HashSet<string>(order, StringComparer.Ordinal);
                foreach (var p in _fileState.Keys.Where(p => !live.Contains(p)).ToList())
                {
                    _fileState.Remove(p);
                    _fileRows.Remove(p);
                    _fileCwds.Remove(p);
                }
                _filesOrder = order;
            }

            // 追記行は「そのファイルの末尾」に入るのであって「全ファイルの末尾」ではない。
            // 先勝ち dedup の勝者が変わりうるので、変化があれば正準順序で畳み込み直す。
            // これにより、起動しっぱなしのアプリの数値が起動直後のフルスキャンと必ず一致する。
            if (changed) Refold();

            // キャッシュの書き戻しは 30 秒に 1 回まで。コーディング中は数秒ごとに数行増えるだけ
            // なので、そのたびに十数 MB を書き直す意味はない。
            bool due = changed && (Now() - _lastCacheSave >= 30);
            snap = due ? Snapshot() : null;
        }

        if (snap != null) WriteCache(root, CacheText(snap));   // 組み立ては _lock の外

        // 変化の有無に関わらず毎ティック通知（UI のハートビート＆相対時刻更新のため）。
        // 同一スナップショットの再描画は web 側で抑止する。
        Changed?.Invoke();
    }

    // 進捗を UI へ流す。200ms 間隔で間引く（ワーカスレッドからも呼ばれる）。
    private void PushProgress(bool force)
    {
        var now = Now();
        bool due;
        lock (_progressLock)
        {
            due = force || (now - _lastProgressPush >= 0.2);
            if (due) _lastProgressPush = now;
        }
        if (due) Changed?.Invoke();
    }

    // ---- 畳み込み ------------------------------------------------------------

    // Row 列から集計バケットを作り直す。_lock 下で呼ぶこと。
    // 正準順序で直列に走らせる。ここだけが先勝ち dedup の順序を決める。
    private void Refold()
    {
        _total.Reset();
        _byModel.Clear();
        _byProject.Clear();
        _byDay.Clear();
        _byProjectCanonical.Clear();
        _byProjectCanonicalMatch.Clear();
        _seenIds.Clear();
        _lastActivity = null;
        _lastActivityEpoch = double.NegativeInfinity;

        var offCache = new Dictionary<long, int>();      // 15 分バケット -> GMT オフセット秒
        var dayKeyCache = new Dictionary<int, string>();  // ローカル日通し番号 -> "yyyy-MM-dd"

        int totalRows = 0;
        foreach (var rows in _fileRows.Values) totalRows += rows.Count;
        _seenIds.EnsureCapacity(totalRows);

        foreach (var path in _filesOrder)
        {
            var project = ProjectNameFromFile(path);

            // cwd の捕捉は集計可否・dedup と独立（UpdateCanonical は順序非依存）。
            if (_fileCwds.TryGetValue(path, out var cwds))
                foreach (var c in cwds) UpdateCanonical(project, c);

            if (!_fileRows.TryGetValue(path, out var rows)) continue;
            foreach (var r in rows)
            {
                if (r.Id != null && !_seenIds.Add(r.Id)) continue;

                var (inP, outP) = PriceFor(r.Model);
                double cost =
                    r.Input / 1e6 * inP +
                    r.Output / 1e6 * outP +
                    r.Cw5 / 1e6 * inP * CacheWrite5mMult +
                    r.Cw1 / 1e6 * inP * CacheWrite1hMult +
                    r.CRead / 1e6 * inP * CacheReadMult;

                Apply(_total, r.Input, r.Output, r.Cw5, r.Cw1, r.CRead, cost);
                Apply(GetBucket(_byModel, r.Model), r.Input, r.Output, r.Cw5, r.Cw1, r.CRead, cost);
                Apply(GetBucket(_byProject, project), r.Input, r.Output, r.Cw5, r.Cw1, r.CRead, cost);

                if (double.IsFinite(r.Epoch))
                {
                    if (r.Epoch > _lastActivityEpoch)
                    {
                        _lastActivityEpoch = r.Epoch;
                        _lastActivity = r.Ts;
                    }
                    int di = LocalDayIndex(r.Epoch, offCache);
                    if (!dayKeyCache.TryGetValue(di, out var key))
                    {
                        key = DayKeyString(di);
                        dayKeyCache[di] = key;
                    }
                    Apply(GetBucket(_byDay, key), r.Input, r.Output, r.Cw5, r.Cw1, r.CRead, cost);
                }
            }
        }
    }

    // ---- パース（共有状態に触らない。並列に呼んでよい）-------------------------

    private static ReadOnlySpan<byte> UsagePattern => "\"usage\""u8;
    private static ReadOnlySpan<byte> CwdPattern => "\"cwd\""u8;

    private const int ChunkSize = 1 << 20;

    // 前回オフセット以降を 1MiB ずつストリーミングで読む。
    // 旧実装はファイル全体を byte[] -> string -> string.Split と多重にコピーしていた。
    private static ParsedFile? ParseFile(string path, long offset)
    {
        FileStream fs;
        try
        {
            fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite,
                                0, FileOptions.SequentialScan);
        }
        catch { return null; }

        var pool = ArrayPool<byte>.Shared;
        var chunk = pool.Rent(ChunkSize);
        var carry = pool.Rent(4096);   // チャンク境界をまたぐ未完行
        int carryLen = 0;
        long totalRead = 0;
        var pf = new ParsedFile();

        try
        {
            if (offset > 0) fs.Seek(offset, SeekOrigin.Begin);

            while (true)
            {
                int n = fs.Read(chunk, 0, ChunkSize);
                if (n <= 0) break;
                totalRead += n;

                int start = 0;
                while (start < n)
                {
                    int nl = chunk.AsSpan(start, n - start).IndexOf((byte)0x0a);
                    if (nl < 0) break;
                    if (carryLen == 0)
                    {
                        ProcessLineBytes(chunk, start, nl, pf);
                    }
                    else
                    {
                        EnsureCapacity(pool, ref carry, carryLen + nl);
                        Buffer.BlockCopy(chunk, start, carry, carryLen, nl);
                        ProcessLineBytes(carry, 0, carryLen + nl, pf);
                        carryLen = 0;
                    }
                    start += nl + 1;
                }
                if (start < n)
                {
                    int rest = n - start;
                    EnsureCapacity(pool, ref carry, carryLen + rest);
                    Buffer.BlockCopy(chunk, start, carry, carryLen, rest);
                    carryLen += rest;
                }
            }

            // 末尾が改行で終わっていないファイル。クラッシュしたセッションは「完全な 1 行だけ書いて
            // 改行を書けずに死んだ」状態を残す。それを常に捨てると、そのメッセージは永久に失われる。
            //
            // 完全な JSON オブジェクトとして読めるなら 1 行として処理し、消費位置もそこまで進める。
            // 読めなければ書きかけとみなして次回へ持ち越す（書きかけの JSON はまず妥当にならない）。
            // 直後に書き手が改行と次の行を追記した場合、次回はその改行から読み始めることになり、
            // 空行として無視されるだけなので二重計上は起きない。
            if (carryLen > 0 && IsJsonObjectLine(carry, 0, carryLen))
            {
                ProcessLineBytes(carry, 0, carryLen, pf);
                carryLen = 0;
            }

            // 完全行のバイト数 = 読んだ総量 - 持ち越した未完行。
            // 旧実装はここでデコード後の文字列を再エンコードした長さを使っていたため、
            // 不正な UTF-8 が U+FFFD(3 バイト)に化けるとオフセットが実データを飛び越え、
            // 以後そのファイルへの追記を永久に取りこぼしていた。
            pf.Consumed = Math.Max(0, totalRead - carryLen);
            // 次回の検証用に、ファイル先頭から数えた消費位置の直前 512B をハッシュしておく
            // （ワーカ内で済ませる。畳み込み側でやると 4,875 回のファイルオープンが直列に並ぶ）。
            pf.TailHash = TailHash(fs, offset + pf.Consumed);
            return pf;
        }
        catch { return null; }
        finally
        {
            pool.Return(chunk);
            pool.Return(carry);
            fs.Dispose();
        }
    }

    private static void EnsureCapacity(ArrayPool<byte> pool, ref byte[] buf, int need)
    {
        if (buf.Length >= need) return;
        int cap = buf.Length;
        while (cap < need) cap *= 2;
        var bigger = pool.Rent(cap);
        Buffer.BlockCopy(buf, 0, bigger, 0, buf.Length);
        pool.Return(buf);
        buf = bigger;
    }

    // 生バイトの 1 行を処理する。
    //
    // 前置フィルタの健全性: バイト列 `"usage"`(引用符込み 7 バイト)は JSON 文字列の内側には
    // 出現しえない。文字列中の `"` は `\"` にエスケープされるからである。よってこの 7 バイトを
    // 含まない行に usage キーは存在しえず、JSON パースを省いてよい。経験則ではなく健全性の議論。
    // 実コーパスではこれによりパーサに渡るバイトが 69% 減る。
    private static void ProcessLineBytes(byte[] buf, int start, int len, ParsedFile pf)
    {
        var line = buf.AsSpan(start, len);

        // 空行・空白のみの行を生バイトで弾く（旧実装は string.IsNullOrWhiteSpace のために
        // 数 MB の行を丸ごと文字列化していた）。
        bool hasContent = false;
        foreach (var b in line)
        {
            if (b != 0x20 && b != 0x09 && b != 0x0d && b != 0x0a) { hasContent = true; break; }
        }
        if (!hasContent) return;

        // cwd は集計可否・dedup と独立に、全行種から捕捉する（フォルダの真のルート特定用）。
        // 同じ論法で `"cwd":"` も JSON 文字列の内側には出現しえない。実コーパス 345,120 行で
        // このバイト抽出器の結果は JSON パース結果と完全一致した（不一致 0）。
        // usage 行だけに絞ると 23 ファイルで cwd 集合が変わるため、前置フィルタには乗せられない。
        var cwd = ExtractCwd(line);
        if (cwd != null && cwd.Length > 0 && !pf.Cwds.Contains(cwd)) pf.Cwds.Add(cwd);

        if (line.IndexOf(UsagePattern) < 0) return;

        try
        {
            using var doc = JsonDocument.Parse(new ReadOnlyMemory<byte>(buf, start, len));
            var row = ExtractRow(doc.RootElement);
            if (row != null) pf.Rows.Add(row.Value);
        }
        catch { /* 壊れた行は捨てる */ }
    }

    // キー `"cwd"` を探し、その後ろが「空白* : 空白* "」であることを確かめてから値を取り出す。
    //
    // 実データ(Claude Code)はコロンの後ろに空白を置かないコンパクト JSON だが、JSON 仕様では
    // 空白を挟めるので `"cwd":"` という 7 バイトを決め打ちにはできない。書き出し側が
    // `"cwd": "..."` に変わった瞬間、cwd を静かに取りこぼしてプロジェクト名がエンコード済み
    // フォルダ名に化け、移動統合(ghost-fold)も壊れる。
    //
    // `"cwd"` が値として現れること（例: {"key":"cwd"}）もありうるので、キーの形をしていない
    // 出現は読み飛ばして次を探す。
    // （`"usage"` の前置フィルタはキートークン自体の一致を見るだけなので、この影響を受けない。）
    private static string? ExtractCwd(ReadOnlySpan<byte> line)
    {
        int from = 0;
        while (from < line.Length)
        {
            int i = line.Slice(from).IndexOf(CwdPattern);
            if (i < 0) return null;
            int j = from + i + CwdPattern.Length;
            from = j;                           // 次の探索開始位置

            while (j < line.Length && IsJsonSpace(line[j])) j++;
            if (j >= line.Length || line[j] != 0x3a) continue;   // ':'
            j++;
            while (j < line.Length && IsJsonSpace(line[j])) j++;
            if (j >= line.Length || line[j] != 0x22) continue;   // 値の開き引用符
            j++;

            // エスケープを保ったまま閉じ引用符までを切り出す。エスケープを含む場合だけ、
            // JSON 文字列として正しくデコードする（\uXXXX や \\ を自前で解釈しない）。
            int start = j;
            bool hasEscape = false;
            while (j < line.Length)
            {
                byte c = line[j];
                if (c == 0x5c)                  // バックスラッシュ: 次の 1 バイトごと飛ばす
                {
                    if (j + 1 >= line.Length) return null;
                    hasEscape = true;
                    j += 2;
                    continue;
                }
                if (c == 0x22) break;           // 閉じ引用符
                j++;
            }
            if (j >= line.Length) return null;  // 閉じ引用符が無い = 壊れた行

            var body = line.Slice(start, j - start);
            if (!hasEscape) return Encoding.UTF8.GetString(body);

            var quoted = new byte[body.Length + 2];
            quoted[0] = 0x22;
            body.CopyTo(quoted.AsSpan(1));
            quoted[^1] = 0x22;
            try
            {
                using var doc = JsonDocument.Parse(quoted);
                return doc.RootElement.ValueKind == JsonValueKind.String ? doc.RootElement.GetString() : null;
            }
            catch { return null; }
        }
        return null;
    }

    private static bool IsJsonSpace(byte b) => b == 0x20 || b == 0x09 || b == 0x0a || b == 0x0d;

    // 改行で終わっていない末尾の行が、完全な JSON オブジェクトとして読めるか。
    private static bool IsJsonObjectLine(byte[] buf, int start, int len)
    {
        bool hasContent = false;
        foreach (var b in buf.AsSpan(start, len))
        {
            if (!IsJsonSpace(b)) { hasContent = true; break; }
        }
        if (!hasContent) return false;
        try
        {
            using var doc = JsonDocument.Parse(new ReadOnlyMemory<byte>(buf, start, len));
            return doc.RootElement.ValueKind == JsonValueKind.Object;
        }
        catch { return false; }
    }

    // パース済みの 1 行から、集計に必要な事実だけを抜き出す。コストはここでは計算しない。
    private static Row? ExtractRow(JsonElement root)
    {
        if (root.ValueKind != JsonValueKind.Object) return null;
        if (!root.TryGetProperty("type", out var typeEl)
            || typeEl.ValueKind != JsonValueKind.String
            || typeEl.GetString() != "assistant") return null;
        if (!root.TryGetProperty("message", out var msg) || msg.ValueKind != JsonValueKind.Object) return null;
        if (!msg.TryGetProperty("usage", out var usage) || usage.ValueKind != JsonValueKind.Object) return null;
        if (!msg.TryGetProperty("model", out var modelEl) || modelEl.ValueKind != JsonValueKind.String) return null;
        var model = modelEl.GetString();
        if (string.IsNullOrEmpty(model) || model == "<synthetic>") return null;

        long input = GetLong(usage, "input_tokens");
        long output = GetLong(usage, "output_tokens");
        long cacheRead = GetLong(usage, "cache_read_input_tokens");
        long cacheCreateTotal = GetLong(usage, "cache_creation_input_tokens");

        long w5, w1 = 0;
        if (usage.TryGetProperty("cache_creation", out var cc) && cc.ValueKind == JsonValueKind.Object)
        {
            w5 = GetLong(cc, "ephemeral_5m_input_tokens");
            w1 = GetLong(cc, "ephemeral_1h_input_tokens");
        }
        else
        {
            w5 = cacheCreateTotal;
        }

        string? id = msg.TryGetProperty("id", out var idEl) && idEl.ValueKind == JsonValueKind.String
            ? idEl.GetString() : null;
        string? ts = root.TryGetProperty("timestamp", out var tsEl) && tsEl.ValueKind == JsonValueKind.String
            ? tsEl.GetString() : null;

        return new Row(id, model, ts, ts != null ? ParseEpoch(ts) : double.NaN,
                       input, output, w5, w1, cacheRead);
    }

    // TryGetInt64 は '.' や 'e' を含む数値リテラル(100.0 / 1e5)や int64 範囲外を弾いて 0 を返す
    // ので、参照実装(整数以外は 0)と一致する。負のトークン数だけは明示的に 0 に丸め、
    // Swift/C と挙動を揃える(負のコストを防ぐ)。
    private static long GetLong(JsonElement obj, string name)
        => obj.TryGetProperty(name, out var el) && el.ValueKind == JsonValueKind.Number && el.TryGetInt64(out var v) && v >= 0 ? v : 0;

    // ---- 時刻（DateTimeOffset.TryParse は 1 行あたり数 µs かかるので使わない）----

    // ISO8601 (yyyy-MM-ddTHH:mm:ss[.fff][Z|±HH:MM]) を UTC エポック秒へ。読めなければ NaN。
    private static double ParseEpoch(string s)
    {
        int Num(int i, int n)
        {
            if (i + n > s.Length) return -1;
            int v = 0;
            for (int k = i; k < i + n; k++)
            {
                char c = s[k];
                if (c < '0' || c > '9') return -1;
                v = v * 10 + (c - '0');
            }
            return v;
        }

        if (s.Length < 19) return double.NaN;
        int y = Num(0, 4);
        int mo = Num(5, 2);
        int d = Num(8, 2);
        int h = Num(11, 2);
        int mi = Num(14, 2);
        int se = Num(17, 2);
        if (y < 0 || mo < 0 || d < 0 || h < 0 || mi < 0 || se < 0) return double.NaN;
        if (s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ')
            || s[13] != ':' || s[16] != ':') return double.NaN;

        // 値域を検査する。壊れた 1 行の timestamp("9999-99-99T99:99:99Z" など)が
        // lastActivity を乗っ取り、日別グラフに幻の日を作るのを防ぐ。
        if (y < 1970 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31
            || h > 23 || mi > 59 || se > 60) return double.NaN;   // 60 は閏秒

        int i = 19;
        double frac = 0;
        if (i < s.Length && s[i] == '.')          // 小数秒
        {
            i++;
            double scale = 0.1;
            while (i < s.Length && s[i] >= '0' && s[i] <= '9')
            {
                frac += (s[i] - '0') * scale;
                scale /= 10;
                i++;
            }
        }

        int tzOffset = 0;                          // 秒。Z/無指定は UTC 扱い。
        if (i < s.Length && (s[i] == '+' || s[i] == '-'))
        {
            int sign = s[i] == '-' ? -1 : 1;
            int oh = Num(i + 1, 2);
            if (oh < 0) return double.NaN;
            int om = (i + 4 < s.Length && s[i + 3] == ':') ? Num(i + 4, 2) : Num(i + 3, 2);
            if (om < 0) om = 0;
            tzOffset = sign * (oh * 3600 + om * 60);
        }

        long days = DaysFromCivil(y, mo, d);
        return days * 86400.0 + h * 3600 + mi * 60 + se + frac - tzOffset;
    }

    // Howard Hinnant の days_from_civil。1970-01-01 からの日数。
    private static long DaysFromCivil(int y, int m, int d)
    {
        int yy = y - (m <= 2 ? 1 : 0);
        int era = (yy >= 0 ? yy : yy - 399) / 400;
        int yoe = yy - era * 400;                                     // [0, 399]
        int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;     // [0, 365]
        int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;              // [0, 146096]
        return (long)era * 146097 + doe - 719468;
    }

    private static (int y, int m, int d) CivilFromDays(int z0)
    {
        int z = z0 + 719468;
        int era = (z >= 0 ? z : z - 146096) / 146097;
        int doe = z - era * 146097;
        int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        int y = yoe + era * 400;
        int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        int mp = (5 * doy + 2) / 153;
        int d = doy - (153 * mp + 2) / 5 + 1;
        int m = mp + (mp < 10 ? 3 : -9);
        return (y + (m <= 2 ? 1 : 0), m, d);
    }

    // UTC エポック秒 -> ローカル日付の通し番号（1970-01-01 を 0 とする）。
    // DST は GetUtcOffset(DateTimeOffset) がその瞬間の実効オフセットを返すので正しく扱われる。
    // オフセットは 15 分バケットで memo する（実在する UTC オフセットも DST の切替時刻も
    // 15 分の倍数なので、バケット内でオフセットが変わることはない）。
    private static int LocalDayIndex(double epoch, Dictionary<long, int> offCache)
    {
        long bucket = (long)Math.Floor(epoch / 900);
        if (!offCache.TryGetValue(bucket, out var off))
        {
            var at = DateTimeOffset.FromUnixTimeSeconds((long)Math.Floor(epoch));
            off = (int)TimeZoneInfo.Local.GetUtcOffset(at).TotalSeconds;
            offCache[bucket] = off;
        }
        return (int)Math.Floor((epoch + off) / 86400.0);
    }

    // ローカル日付の通し番号 -> "yyyy-MM-dd"。日付は高々 371 種類しかないので呼び出し側で memo する
    // （15 万行ぶん書式化すると畳み込みの大半を占める）。
    private static string DayKeyString(int dayIndex)
    {
        var (y, m, d) = CivilFromDays(dayIndex);
        return string.Create(CultureInfo.InvariantCulture, $"{y:D4}-{m:D2}-{d:D2}");
    }

    // ---- プロジェクト識別 ----------------------------------------------------

    private string ProjectNameFromFile(string filePath)
    {
        var rel = RelativeTo(ProjectsDir, filePath);
        int i = rel.IndexOf('/');
        return i >= 0 ? rel.Substring(0, i) : rel;
    }

    // Claude Code がフォルダ名生成に使う規則: 英数字(ASCII)以外をすべて '-' に。
    // Claude Code がフォルダ名生成に使う規則: 英数字(ASCII)以外をすべて '-' に。
    //
    // char(UTF-16 コード単位)ではなく Rune(コードポイント)単位で置換する。絵文字などの
    // 追加面の文字はサロゲートペア = 2 コード単位なので、char 単位だと '-' が 2 個並び、
    // 実際のフォルダ名と一致しなくなる。すると「真のルート cwd」の判定
    // (EncodePath(cwd) == project)が外れ、プロジェクト名の表示と移動統合が壊れる。
    // 参照実装 scripts/ref_merge.py はコードポイント単位。
    private static string EncodePath(string s)
    {
        var sb = new StringBuilder(s.Length);
        foreach (var rune in s.EnumerateRunes())
        {
            int v = rune.Value;
            bool alnum = (v >= '0' && v <= '9') || (v >= 'A' && v <= 'Z') || (v >= 'a' && v <= 'z');
            sb.Append(alnum ? (char)v : '-');
        }
        return sb.ToString();
    }

    private static string BaseName(string path)
    {
        var p = path.TrimEnd('/', '\\');
        int i = p.LastIndexOfAny(new[] { '/', '\\' });
        return i >= 0 ? p.Substring(i + 1) : p;
    }

    // home 配下なら接頭辞を ~ に短縮。
    private string DisplayPath(string path)
    {
        if (path == _homeDir) return "~";
        if (path.StartsWith(_homeDir + "/", StringComparison.Ordinal)) return "~" + path.Substring(_homeDir.Length);
        if (path.StartsWith(_homeDir + "\\", StringComparison.Ordinal)) return "~" + path.Substring(_homeDir.Length);
        return path;
    }

    private string CanonicalOf(string folder)
        => _byProjectCanonical.TryGetValue(folder, out var c) ? c : folder;

    // フォルダの「真のルート cwd」を順序非依存に更新(encode 一致を優先、同条件は辞書順最小)。
    private void UpdateCanonical(string project, string cwd)
    {
        bool matches = EncodePath(cwd) == project;
        if (!_byProjectCanonical.TryGetValue(project, out var cur))
        {
            _byProjectCanonical[project] = cwd;
            _byProjectCanonicalMatch[project] = matches;
            return;
        }
        bool curMatch = _byProjectCanonicalMatch.TryGetValue(project, out var cm) && cm;
        if (matches && !curMatch)
        {
            _byProjectCanonical[project] = cwd;
            _byProjectCanonicalMatch[project] = true;
        }
        else if (matches == curMatch && string.CompareOrdinal(cwd, cur) < 0)
        {
            _byProjectCanonical[project] = cwd;
        }
    }

    // ---- 集計バケット --------------------------------------------------------

    private static Bucket GetBucket(Dictionary<string, Bucket> map, string key)
    {
        if (!map.TryGetValue(key, out var b)) { b = new Bucket(); map[key] = b; }
        return b;
    }

    private static void Apply(Bucket b, long input, long output, long w5, long w1, long cacheRead, double cost)
    {
        b.Input += input;
        b.Output += output;
        b.CacheWrite5m += w5;
        b.CacheWrite1h += w1;
        b.CacheRead += cacheRead;
        b.Cost += cost;
        b.Messages += 1;
    }

    private static void AddBucket(Bucket acc, Bucket b)
    {
        acc.Input += b.Input;
        acc.Output += b.Output;
        acc.CacheWrite5m += b.CacheWrite5m;
        acc.CacheWrite1h += b.CacheWrite1h;
        acc.CacheRead += b.CacheRead;
        acc.Cost += b.Cost;
        acc.Messages += b.Messages;
    }

    // ---- スナップショット ----------------------------------------------------

    // index.html が期待する形の JSON 文字列を返す
    public string SnapshotJson()
    {
        lock (_lock)
        {
            var models = _byModel
                .Select(kv => kv.Value.ToDto(kv.Key))
                .OrderByDescending(d => d.Tokens)
                .ToList();
            var projects = MergedProjects();

            var snap = new
            {
                total = _total.ToDto(null),
                models,
                projects,
                daily = DailySeries(371), // 時系列グラフ & 草(ヒートマップ)用: 直近53週
                lastActivity = _lastActivity,
                startedAt = _startedAt,
                projectsDir = ProjectsDir,
                intervalMs = _intervalMs,
                pricing = _pricing.Select(p => new { key = p.key, @in = p.inP, @out = p.outP }),
                ui = _uiJson != null ? (object?)JsonSerializer.Deserialize<JsonElement>(_uiJson) : null,
                now = DateTime.UtcNow.ToString("o", CultureInfo.InvariantCulture),
                // web 側のスケルトン/進捗バー用。加算的なフィールドなので既存の消費側は壊れない。
                scan = new
                {
                    scanning = _scanning,
                    filesDone = _scanFilesDone,
                    filesTotal = _scanFilesTotal,
                    bytesDone = _scanBytesDone,
                    bytesTotal = _scanBytesTotal,
                    fromCache = _scanFromCache,
                },
            };
            return JsonSerializer.Serialize(snap, JsonOpts);
        }
    }

    // basename(真のルート) でグルーピングし、移動(存在1+消滅n)だけを1行へ統合する。呼び出しは _lock 内で。
    private List<BucketDto> MergedProjects()
    {
        var existsCache = new Dictionary<string, bool>(StringComparer.Ordinal);
        bool DirExists(string path)
        {
            if (existsCache.TryGetValue(path, out var c)) return c;
            var r = Directory.Exists(path);
            existsCache[path] = r;
            return r;
        }

        var groups = new Dictionary<string, List<string>>(StringComparer.Ordinal);
        foreach (var folder in _byProject.Keys)
        {
            var key = BaseName(CanonicalOf(folder));
            if (!groups.TryGetValue(key, out var lst)) { lst = new List<string>(); groups[key] = lst; }
            lst.Add(folder);
        }

        var rows = new List<(string name, Bucket b)>();
        foreach (var folders in groups.Values)
        {
            var existing = folders.Where(f => DirExists(CanonicalOf(f))).ToList();
            var gone = folders.Where(f => !DirExists(CanonicalOf(f))).ToList();
            if (existing.Count == 1 && gone.Count >= 1)
            {
                var target = existing[0];
                var merged = new Bucket();
                foreach (var f in folders) AddBucket(merged, _byProject[f]);
                rows.Add((DisplayPath(CanonicalOf(target)), merged));
            }
            else
            {
                foreach (var f in folders)
                    rows.Add((DisplayPath(CanonicalOf(f)), _byProject[f]));
            }
        }

        return rows
            .OrderByDescending(r => r.b.Input + r.b.Output + r.b.CacheWrite5m + r.b.CacheWrite1h + r.b.CacheRead)
            .Select(r => r.b.ToDto(r.name))
            .ToList();
    }

    // 直近 days 日分の日別系列（データの無い日も0埋め、古い→新しい順）。呼び出しは _lock 内で。
    // 日付キーは _byDay と同じ「ローカル日通し番号 -> yyyy-MM-dd」で作る（表記揺れを避ける）。
    private List<DailyDto> DailySeries(int days)
    {
        var list = new List<DailyDto>(days);
        var offCache = new Dictionary<long, int>();
        int today = LocalDayIndex(Now(), offCache);
        for (int i = days - 1; i >= 0; i--)
        {
            var key = DayKeyString(today - i);
            if (_byDay.TryGetValue(key, out var b))
                list.Add(new DailyDto
                {
                    Date = key,
                    Tokens = b.Input + b.Output + b.CacheWrite5m + b.CacheWrite1h + b.CacheRead,
                    Cost = b.Cost,
                    Messages = b.Messages,
                });
            else
                list.Add(new DailyDto { Date = key, Tokens = 0, Cost = 0, Messages = 0 });
        }
        return list;
    }

    private sealed class DailyDto
    {
        public string Date { get; set; } = "";
        public long Tokens { get; set; }
        public double Cost { get; set; }
        public long Messages { get; set; }
    }

    private sealed class Bucket
    {
        public long Input, Output, CacheWrite5m, CacheWrite1h, CacheRead, Messages;
        public double Cost;

        public void Reset()
        {
            Input = Output = CacheWrite5m = CacheWrite1h = CacheRead = Messages = 0;
            Cost = 0;
        }

        public BucketDto ToDto(string? name) => new()
        {
            Name = name,
            Input = Input,
            Output = Output,
            CacheWrite5m = CacheWrite5m,
            CacheWrite1h = CacheWrite1h,
            CacheRead = CacheRead,
            Cost = Cost,
            Messages = Messages,
            Tokens = Input + Output + CacheWrite5m + CacheWrite1h + CacheRead,
        };
    }

    private sealed class BucketDto
    {
        public string? Name { get; set; }
        public long Input { get; set; }
        public long Output { get; set; }
        public long CacheWrite5m { get; set; }
        public long CacheWrite1h { get; set; }
        public long CacheRead { get; set; }
        public double Cost { get; set; }
        public long Messages { get; set; }
        public long Tokens { get; set; }
    }
}
