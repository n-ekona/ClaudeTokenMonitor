import Foundation

// Claude Code のトランスクリプト(~/.claude/projects/**/*.jsonl)を集計する。
// windows 版 Stats.cs (server.js からの移植) を Swift へ移植したもの。
//
// 構造:
//   パース(並列・共有状態なし) -> Row 列 -> 畳み込み(直列・正準順序) -> 集計バケット
// 重複排除が message.id の先勝ちで、重複コピー間で usage が食い違う ID が存在するため、
// 畳み込みは必ず正準順序(フルパスの UTF-8 バイト昇順)で直列に行う。並列化してよいのは
// パースだけである。
final class Stats {
    // 既定の料金表 (per MTok: input, output)
    private static let DEFAULT_PRICING: [(key: String, inP: Double, outP: Double)] = [
        ("claude-fable-5", 10, 50),
        ("claude-mythos-5", 10, 50),
        ("claude-opus-4-8", 5, 25),
        ("claude-opus-4-7", 5, 25),
        ("claude-opus-4-6", 5, 25),
        ("claude-opus-4-5", 5, 25),
        ("claude-opus-4-1", 15, 75),
        ("claude-opus-4-0", 15, 75),
        ("claude-sonnet-4-6", 3, 15),
        ("claude-sonnet-4-5", 3, 15),
        ("claude-sonnet-4-0", 3, 15),
        ("claude-haiku-4-5", 1, 5),
        ("claude-3-5-haiku", 0.8, 4),
        ("claude-3-haiku", 0.25, 1.25),
    ]

    // 実効の料金表（config で上書き可能）。UI から再計算するため可変。
    private var pricing: [(key: String, inP: Double, outP: Double)] = Stats.DEFAULT_PRICING
    // UI 設定（テーマ/通貨/PiP/表示カスタム等）の不透明な JSON。config.json の ui ブロックと
    // snapshot の ui で素通しで往復する（中身の意味はすべて web 側が持つ）。
    private var uiObject: Any?
    private static let cacheWrite5mMult = 1.25
    private static let cacheWrite1hMult = 2.0
    private static let cacheReadMult = 0.1

    struct Bucket {
        var input = 0, output = 0, cacheWrite5m = 0, cacheWrite1h = 0, cacheRead = 0, messages = 0
        var cost = 0.0
        var tokens: Int { input + output + cacheWrite5m + cacheWrite1h + cacheRead }
    }

    // 集計に寄与する 1 行から抜き出した最小限の事実。コストは含めない（単価が変わるたびに
    // 1.5GB を読み直さずに済むよう、コストは畳み込み時に計算する）。
    struct Row {
        let id: String?
        let model: String
        let ts: String?
        let epoch: Double          // UTC エポック秒。timestamp が無い/壊れている場合は .nan
        let input: Int
        let output: Int
        let cw5: Int
        let cw1: Int
        let cread: Int
    }

    // 1 ファイルのパース結果。共有状態に触らないので並列に作れる。
    struct ParsedFile {
        var rows: [Row] = []
        var cwds: [String] = []    // 出現順（updateCanonical は順序非依存なので順不同で可）
        var consumed: Int = 0      // 完全行として消費したバイト数
    }

    var projectsDir: String
    private let defaultProjectsDir: String          // 既定の監視ルート(env or ~/.claude/projects)
    private let homeDir: String                    // displayPath の ~ 短縮基準(projectsDir 上書きと無関係に実 home)
    private let configPath: String                  // ~/Library/Application Support/ClaudeTokenMonitor/config.json
    var onChanged: (() -> Void)?

    private let lock = NSLock()

    // ---- 導出される集計（refold() が Row 列から作り直す。正本ではない）----
    private var total = Bucket()
    private var byModel: [String: Bucket] = [:]
    private var byProject: [String: Bucket] = [:]
    private var byDay: [String: Bucket] = [:]      // "yyyy-MM-dd"(ローカル日付) -> bucket
    // フォルダ(プロジェクトキー) -> 真のルート cwd と、それが encode(cwd)==フォルダ名 か。移動統合用。
    private var byProjectCanonical: [String: String] = [:]
    private var byProjectCanonicalMatch: [String: Bool] = [:]
    private var seenIds = Set<String>()
    // 「最後に処理した行の timestamp」ではなく「timestamp の最大値」。前者は走査順に依存する。
    private var lastActivity: String?
    private var lastActivityEpoch = -Double.infinity

    // ---- 正本となる事実（これだけが取り込みで更新される）----
    private var filesOrder: [String] = []          // 正準順序のファイルパス
    private var fileRows: [String: [Row]] = [:]
    private var fileCwds: [String: [String]] = [:]
    private var offsets: [String: Int] = [:]

    private let startedAt: String

    private var timer: DispatchSourceTimer?
    // 集計はすべてこのシリアルキュー上で行う。UI スレッドは一度も塞がない。
    private let timerQueue = DispatchQueue(label: "tokenmonitor.stats")
    private var intervalMs: Int
    private var ticking = false

    // スキャン進捗（UI のスケルトン/進捗バー用）。lock 下で読み書きする。
    private var scanning = false
    private var scanFilesDone = 0
    private var scanFilesTotal = 0
    private var scanBytesDone = 0
    private var scanBytesTotal = 0
    private let progressLock = NSLock()
    private var lastProgressPush = 0.0

    private let isoOut: ISO8601DateFormatter
    private let dayFmt: DateFormatter

    init() {
        let env = ProcessInfo.processInfo.environment
        homeDir = FileManager.default.homeDirectoryForCurrentUser.path
        if let dir = env["CLAUDE_PROJECTS_DIR"], !dir.isEmpty {
            defaultProjectsDir = dir
        } else {
            defaultProjectsDir = (homeDir as NSString).appendingPathComponent(".claude/projects")
        }
        projectsDir = defaultProjectsDir
        if let ms = env["REFRESH_INTERVAL_MS"], let v = Int(ms) {
            intervalMs = min(max(v, 500), 600000)
        } else {
            intervalMs = 3000
        }

        let appSupport = (homeDir as NSString)
            .appendingPathComponent("Library/Application Support/ClaudeTokenMonitor")
        configPath = (appSupport as NSString).appendingPathComponent("config.json")

        isoOut = ISO8601DateFormatter()
        isoOut.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        dayFmt = DateFormatter()
        dayFmt.locale = Locale(identifier: "en_US_POSIX")
        dayFmt.dateFormat = "yyyy-MM-dd"
        dayFmt.timeZone = TimeZone.current

        startedAt = isoOut.string(from: Date())

        // 設定ファイルがあれば projectsDir / intervalMs / pricing を上書き
        loadConfig()
    }

    // ---- 設定ファイル(config.json)の読み書き --------------------------------
    private func loadConfig() {
        guard let data = FileManager.default.contents(atPath: configPath),
              let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any]
        else { return } // 無い/壊れた設定は無視して既定で動く
        if let pd = obj["projectsDir"] as? String,
           !pd.trimmingCharacters(in: .whitespaces).isEmpty {
            projectsDir = pd
        }
        if let iv = (obj["intervalMs"] as? NSNumber)?.intValue {
            intervalMs = min(max(iv, 500), 600000)
        }
        if let pr = obj["pricing"] as? [Any] {
            let list = Stats.parsePricing(pr)
            if !list.isEmpty { pricing = list }
        }
        if let ui = obj["ui"] as? [String: Any] {
            uiObject = ui
        }
    }

    private func saveConfig() {
        // projectsDir / pricing は lock 内で読み一貫させる(intervalMs は実質アトミック)。
        lock.lock()
        let pd = projectsDir
        let iv = intervalMs
        let pr = pricing.map { ["key": $0.key, "in": $0.inP, "out": $0.outP] as [String: Any] }
        let ui = uiObject
        lock.unlock()
        var obj: [String: Any] = ["projectsDir": pd, "intervalMs": iv, "pricing": pr]
        if let ui = ui { obj["ui"] = ui }
        guard let data = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted])
        else { return }
        let dir = (configPath as NSString).deletingLastPathComponent
        try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        try? data.write(to: URL(fileURLWithPath: configPath), options: .atomic) // 保存失敗は致命的ではない
    }

    // UI/設定から受け取った配列を (key,in,out) のタプル列へ。
    private static func parsePricing(_ arr: [Any]) -> [(key: String, inP: Double, outP: Double)] {
        var list: [(key: String, inP: Double, outP: Double)] = []
        for case let e as [String: Any] in arr {
            guard let key = e["key"] as? String, !key.isEmpty else { continue }
            let inP = (e["in"] as? NSNumber)?.doubleValue ?? 0
            let outP = (e["out"] as? NSNumber)?.doubleValue ?? 0
            list.append((key, inP, outP))
        }
        return list
    }

    private func priceFor(_ model: String) -> (Double, Double) {
        for p in pricing where model == p.key || model.hasPrefix(p.key) {
            return (p.inP, p.outP)
        }
        return (5, 25) // フォールバック
    }

    // ---- 起動と定期更新 ------------------------------------------------------

    // タイマーを張らずに一度だけ集計する（--dump-snapshot 用。同期実行）。
    func scanOnce() {
        fullScan()
    }

    // 初回スキャンをバックグラウンドで走らせ、終わってから定期タイマーを張る。
    // 呼び出し元(applicationDidFinishLaunching)は即座に返るので run loop が回り、
    // ウィンドウと WebView が描画される。
    func start() {
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.fullScan()
            self.armTimer()
        }
    }

    // timerQueue 上でのみ呼ぶ。
    private func armTimer() {
        let t = DispatchSource.makeTimerSource(queue: timerQueue)
        t.schedule(deadline: .now() + .milliseconds(intervalMs),
                   repeating: .milliseconds(intervalMs))
        t.setEventHandler { [weak self] in self?.tick() }
        timer = t
        t.resume()
    }

    // 更新間隔をミリ秒で変更（UI/環境変数から）。設定ファイルへも保存。
    func setInterval(_ ms: Int) {
        let clamped = min(max(ms, 500), 600000)
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.intervalMs = clamped
            self.timer?.schedule(deadline: .now() + .milliseconds(clamped),
                                 repeating: .milliseconds(clamped))
            self.saveConfig()
        }
    }

    // 監視対象パスを変更して再スキャン。空文字なら既定へ戻す。
    // 再スキャンは timerQueue 上で走らせ、UI スレッドを塞がない。
    func setProjectsDir(_ path: String?) {
        let trimmed = path?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.projectsDir = trimmed.isEmpty ? self.defaultProjectsDir : trimmed
            self.lock.unlock()
            self.fullScan()
            self.saveConfig()
        }
    }

    // 全ファイルを読み直す（リセット）。
    func rescan() {
        timerQueue.async { [weak self] in
            self?.fullScan()
        }
    }

    // モデル単価を上書きする。コストは Row からの再畳み込みで作り直せるので、
    // ディスクを一切読み直さない（旧実装はここで 1.5GB を再パースしていた）。
    func setPricing(_ list: [(key: String, inP: Double, outP: Double)]) {
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.pricing = list.isEmpty ? Stats.DEFAULT_PRICING : list
            self.refold()
            self.lock.unlock()
            self.saveConfig()
            self.onChanged?()
        }
    }

    // UI から受け取った JSON 配列([{key,in,out}])でモデル単価を更新。
    func setPricingFromJson(_ arr: [Any]) {
        setPricing(Stats.parsePricing(arr))
    }

    // UI 設定（不透明な JSON オブジェクト）を保存する。集計に影響しないため再スキャンしない。
    func setUi(_ settings: Any) {
        lock.lock()
        uiObject = settings
        lock.unlock()
        saveConfig()
    }

    // タイマーを停止（ウィンドウ終了時に呼ぶ）。
    func stop() {
        timer?.cancel()
        timer = nil
    }

    // ---- ファイル列挙 --------------------------------------------------------

    private struct FileEntry {
        let path: String
        let size: Int
        let sortKey: [UInt8]   // (プロジェクトフォルダ, フォルダ内の相対パス) の UTF-8 バイト列
    }

    // projectsDir 配下の *.jsonl を列挙し、サイズも取る（進捗バーの分母になる）。
    // 全 4,875 ファイルの stat スイープは実測 21ms で、最速のパースより 300 倍安い。
    //
    // 走査順は (プロジェクトフォルダ名, フォルダ内の相対パス) の UTF-8 バイト昇順に固定する
    // （= scripts/ref_merge.py が「ディレクトリを sorted、その中のファイルを sorted」で
    // 採っている 2 段の順序）。重複排除が message.id の先勝ちで、重複コピー間で usage が
    // 食い違う ID が存在するため、走査順は表示される金額を左右する。OS の列挙順
    // (FileManager.enumerator)に任せると 3 版で数値がずれる。
    //
    // フルパスを平坦にソートしてはならない。フォルダ名が別のフォルダ名の接頭辞になっている
    // 場合(例: `-x-mermaid-local-editor` と `-x-mermaid-local-editor--claude-worktrees-…`)、
    // 共通接頭辞の次のバイトが区切りの `/`(0x2F) と `-`(0x2D) になり、`-` の方が小さいので
    // worktree 側が先に来てしまう。フォルダとその中の相対パスを NUL(0x00、パスに出現しえない)
    // で区切ってキーにすれば 2 段ソートと一致する。
    //
    // Swift の String の < は Unicode 正規等価に基づく順序でコードポイント順ではないため、
    // C#/C/Python と一致させるには UTF-8 バイト列で比較する必要がある。
    private func enumerateFiles() -> [FileEntry] {
        lock.lock()
        let root = projectsDir
        lock.unlock()
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: root, isDirectory: &isDir), isDir.boolValue else { return [] }
        guard let en = fm.enumerator(atPath: root) else { return [] }
        var out: [FileEntry] = []
        for case let rel as String in en where rel.hasSuffix(".jsonl") {
            let p = (root as NSString).appendingPathComponent(rel)
            let size = (try? fm.attributesOfItem(atPath: p))
                .flatMap { ($0[.size] as? NSNumber)?.intValue } ?? 0
            out.append(FileEntry(path: p, size: size, sortKey: Stats.sortKey(relative: rel)))
        }
        out.sort { $0.sortKey.lexicographicallyPrecedes($1.sortKey) }
        return out
    }

    // projectsDir からの相対パスを (フォルダ, 残り) に割り、NUL 区切りのバイト列にする。
    private static func sortKey(relative rel: String) -> [UInt8] {
        var key: [UInt8] = []
        key.reserveCapacity(rel.utf8.count + 1)
        var seenSlash = false
        for b in rel.utf8 {
            if b == 0x2f && !seenSlash {     // 最初の '/' = フォルダとファイルの境目
                seenSlash = true
                key.append(0x00)
                continue
            }
            key.append(b)
        }
        if !seenSlash { key.append(0x00) }   // フォルダ直下に無いファイル(通常は無い)
        return key
    }

    // ---- スキャン ------------------------------------------------------------

    // timerQueue 上でのみ呼ぶ。UI スレッドからは決して呼ばない。
    // パースを並列に回し、集計状態は最後にまとめて差し替える（途中でゼロを表示しない）。
    private func fullScan() {
        let files = enumerateFiles()
        let bytesTotal = files.reduce(0) { $0 + $1.size }

        lock.lock()
        scanning = true
        scanFilesDone = 0
        scanFilesTotal = files.count
        scanBytesDone = 0
        scanBytesTotal = bytesTotal
        lock.unlock()
        pushProgress(force: true)

        var results = [ParsedFile?](repeating: nil, count: files.count)
        if !files.isEmpty {
            let counterLock = NSLock()
            var doneFiles = 0
            var doneBytes = 0
            results.withUnsafeMutableBufferPointer { buf in
                DispatchQueue.concurrentPerform(iterations: files.count) { i in
                    buf[i] = Stats.parseFile(path: files[i].path, offset: 0)

                    counterLock.lock()
                    doneFiles += 1
                    doneBytes += files[i].size
                    let df = doneFiles, db = doneBytes
                    counterLock.unlock()

                    self.lock.lock()
                    self.scanFilesDone = df
                    self.scanBytesDone = db
                    self.lock.unlock()
                    self.pushProgress(force: false)
                }
            }
        }

        lock.lock()
        filesOrder = files.map { $0.path }
        fileRows.removeAll(keepingCapacity: true)
        fileCwds.removeAll(keepingCapacity: true)
        offsets.removeAll(keepingCapacity: true)
        for (i, f) in files.enumerated() {
            guard let pf = results[i] else { continue }
            fileRows[f.path] = pf.rows
            if !pf.cwds.isEmpty { fileCwds[f.path] = pf.cwds }
            offsets[f.path] = pf.consumed
        }
        refold()
        scanning = false
        lock.unlock()
        onChanged?()
    }

    // 追記・新規・削除のあったファイルだけを読み直し、変化があれば畳み込みし直す。
    // 何も変わっていなければ stat スイープ(21ms)だけで終わる。
    private func tick() {
        if ticking { return }   // タイマーコールバックの再入を防止
        ticking = true
        defer { ticking = false }

        let files = enumerateFiles()
        let order = files.map { $0.path }

        lock.lock()
        let known = offsets
        let orderChanged = (filesOrder != order)
        lock.unlock()

        // 追記(append) と 作り直し(replace) を分ける
        var work: [(entry: FileEntry, offset: Int, replace: Bool)] = []
        for f in files {
            guard let off = known[f.path] else {
                work.append((f, 0, true))          // 新規
                continue
            }
            if f.size < off { work.append((f, 0, true)) }      // 縮んだ = 作り直し
            else if f.size > off { work.append((f, off, false)) } // 追記
        }

        var results = [ParsedFile?](repeating: nil, count: work.count)
        if !work.isEmpty {
            results.withUnsafeMutableBufferPointer { buf in
                DispatchQueue.concurrentPerform(iterations: work.count) { i in
                    buf[i] = Stats.parseFile(path: work[i].entry.path, offset: work[i].offset)
                }
            }
        }

        lock.lock()
        var changed = orderChanged
        for (i, w) in work.enumerated() {
            guard let pf = results[i] else { continue }
            if w.replace {
                fileRows[w.entry.path] = pf.rows
                fileCwds[w.entry.path] = pf.cwds
                offsets[w.entry.path] = pf.consumed
                changed = true
            } else if pf.consumed > 0 {
                fileRows[w.entry.path, default: []].append(contentsOf: pf.rows)
                if !pf.cwds.isEmpty { fileCwds[w.entry.path, default: []].append(contentsOf: pf.cwds) }
                offsets[w.entry.path] = w.offset + pf.consumed
                changed = true
            }
        }
        // 消えたファイルを落とす
        if orderChanged {
            let live = Set(order)
            for p in offsets.keys where !live.contains(p) {
                offsets.removeValue(forKey: p)
                fileRows.removeValue(forKey: p)
                fileCwds.removeValue(forKey: p)
            }
            filesOrder = order
        }
        // 追記行は「そのファイルの末尾」に入るのであって「全ファイルの末尾」ではない。
        // 先勝ち dedup の勝者が変わりうるので、変化があれば正準順序で畳み込み直す。
        // これにより、起動しっぱなしのアプリの数値が起動直後のフルスキャンと必ず一致する。
        if changed { refold() }
        lock.unlock()

        // 変化の有無に関わらず毎ティック通知（UI のハートビート＆相対時刻更新のため）。
        // 同一スナップショットの再描画は web 側で抑止する。
        onChanged?()
    }

    // 進捗を UI へ流す。200ms 間隔で間引く（ワーカスレッドからも呼ばれる）。
    private func pushProgress(force: Bool) {
        let now = Date().timeIntervalSince1970
        progressLock.lock()
        let due = force || (now - lastProgressPush >= 0.2)
        if due { lastProgressPush = now }
        progressLock.unlock()
        if due { onChanged?() }
    }

    // ---- 畳み込み ------------------------------------------------------------

    // Row 列から集計バケットを作り直す。lock 下で呼ぶこと。
    // 正準順序で直列に走らせる。ここだけが先勝ち dedup の順序を決める。
    private func refold() {
        total = Bucket()
        byModel.removeAll(keepingCapacity: true)
        byProject.removeAll(keepingCapacity: true)
        byDay.removeAll(keepingCapacity: true)
        byProjectCanonical.removeAll(keepingCapacity: true)
        byProjectCanonicalMatch.removeAll(keepingCapacity: true)
        seenIds.removeAll(keepingCapacity: true)
        lastActivity = nil
        lastActivityEpoch = -Double.infinity

        for path in filesOrder {
            let project = projectName(from: path)

            // cwd の捕捉は集計可否・dedup と独立（updateCanonical は順序非依存）。
            if let cwds = fileCwds[path] {
                for c in cwds { updateCanonical(project: project, cwd: c) }
            }

            guard let rows = fileRows[path] else { continue }
            for r in rows {
                if let id = r.id, !seenIds.insert(id).inserted { continue }

                let (inP, outP) = priceFor(r.model)
                let cost =
                    Double(r.input) / 1e6 * inP +
                    Double(r.output) / 1e6 * outP +
                    Double(r.cw5) / 1e6 * inP * Stats.cacheWrite5mMult +
                    Double(r.cw1) / 1e6 * inP * Stats.cacheWrite1hMult +
                    Double(r.cread) / 1e6 * inP * Stats.cacheReadMult

                apply(&total, r.input, r.output, r.cw5, r.cw1, r.cread, cost)
                applyKey(&byModel, r.model, r.input, r.output, r.cw5, r.cw1, r.cread, cost)
                applyKey(&byProject, project, r.input, r.output, r.cw5, r.cw1, r.cread, cost)

                if r.epoch.isFinite {
                    if r.epoch > lastActivityEpoch {
                        lastActivityEpoch = r.epoch
                        lastActivity = r.ts
                    }
                    applyKey(&byDay, Stats.localDayKey(r.epoch),
                             r.input, r.output, r.cw5, r.cw1, r.cread, cost)
                }
            }
        }
    }

    // ---- パース（共有状態に触らない。並列に呼んでよい）-------------------------

    private static let usagePattern: [UInt8] = Array(#""usage""#.utf8)
    private static let cwdPattern: [UInt8] = Array(#""cwd":""#.utf8)

    private static func findByte(_ hay: UnsafeBufferPointer<UInt8>, _ b: UInt8, from: Int) -> Int? {
        guard let base = hay.baseAddress, from < hay.count else { return nil }
        guard let p = memchr(base + from, Int32(b), hay.count - from) else { return nil }
        return UnsafeRawPointer(p) - UnsafeRawPointer(base)
    }

    private static func find(_ hay: UnsafeBufferPointer<UInt8>, _ needle: [UInt8]) -> Int? {
        guard let base = hay.baseAddress, hay.count >= needle.count else { return nil }
        return needle.withUnsafeBufferPointer { n -> Int? in
            guard let np = n.baseAddress,
                  let p = memmem(base, hay.count, np, n.count) else { return nil }
            return UnsafeRawPointer(p) - UnsafeRawPointer(base)
        }
    }

    // 前回オフセット以降を 1MiB ずつストリーミングで読む。
    // 旧実装はファイル全体を Data -> subdata -> String -> split と 3〜4 重にコピーしていた。
    private static func parseFile(path: String, offset: Int) -> ParsedFile? {
        guard let fh = FileHandle(forReadingAtPath: path) else { return nil }
        defer { try? fh.close() }
        if offset > 0 {
            do { try fh.seek(toOffset: UInt64(offset)) } catch { return nil }
        }

        var pf = ParsedFile()
        var carry: [UInt8] = []      // チャンク境界をまたぐ未完行
        var totalRead = 0

        while true {
            guard let chunk = try? fh.read(upToCount: 1 << 20), !chunk.isEmpty else { break }
            totalRead += chunk.count
            // JSONSerialization は autorelease された ObjC オブジェクト網を返す。プールを
            // 明示的に区切らないとスキャン中ずっと解放されず、RSS が 2.4GB まで膨らむ。
            autoreleasepool {
                chunk.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
                    let buf = raw.bindMemory(to: UInt8.self)
                    var start = 0
                    while start < buf.count, let nl = findByte(buf, 0x0a, from: start) {
                        if carry.isEmpty {
                            processLineBytes(UnsafeBufferPointer(rebasing: buf[start..<nl]), into: &pf)
                        } else {
                            carry.append(contentsOf: buf[start..<nl])
                            carry.withUnsafeBufferPointer { processLineBytes($0, into: &pf) }
                            carry.removeAll(keepingCapacity: true)
                        }
                        start = nl + 1
                    }
                    if start < buf.count { carry.append(contentsOf: buf[start...]) }
                }
            }
        }

        // 完全行(最後の改行まで)のバイト数 = 読んだ総量 - 末尾の未完行。
        // 旧実装はここでデコード後の文字列を再エンコードした長さを使っていたため、
        // 不正な UTF-8 が U+FFFD(3 バイト)に化けるとオフセットが実データを飛び越え、
        // 以後そのファイルへの追記を永久に取りこぼしていた。
        pf.consumed = max(0, totalRead - carry.count)
        return pf
    }

    // 生バイトの 1 行を処理する。
    //
    // 前置フィルタの健全性: バイト列 `"usage"`(引用符込み 7 バイト)は JSON 文字列の内側には
    // 出現しえない。文字列中の `"` は `\"` にエスケープされるからである。よってこの 7 バイトを
    // 含まない行に usage キーは存在しえず、JSON パースを省いてよい。経験則ではなく健全性の議論。
    // 実コーパスではこれによりパーサに渡るバイトが 69% 減る。
    private static func processLineBytes(_ line: UnsafeBufferPointer<UInt8>, into pf: inout ParsedFile) {
        // 空行・空白のみの行を生バイトで弾く（旧実装は trimmingCharacters で数MBの行を
        // 空判定のためだけに丸ごと複製していた）。
        var hasContent = false
        for i in 0..<line.count {
            let b = line[i]
            if b != 0x20 && b != 0x09 && b != 0x0d && b != 0x0a { hasContent = true; break }
        }
        if !hasContent { return }

        // cwd は集計可否・dedup と独立に、全行種から捕捉する（フォルダの真のルート特定用）。
        // 同じ論法で `"cwd":"` も JSON 文字列の内側には出現しえない。実コーパス 345,120 行で
        // このバイト抽出器の結果は JSON パース結果と完全一致した（不一致 0）。
        if let cwd = extractCwd(line), !cwd.isEmpty, pf.cwds.last != cwd {
            // 同一ファイル内では cwd はほぼ不変なので、直前と同じ値なら積まない。
            if !pf.cwds.contains(cwd) { pf.cwds.append(cwd) }
        }

        if find(line, usagePattern) == nil { return }

        guard let root = (try? JSONSerialization.jsonObject(with: Data(buffer: line))) as? [String: Any]
        else { return }
        if let row = extractRow(root) { pf.rows.append(row) }
    }

    // `"cwd":"` の直後から、エスケープを保ったまま閉じ引用符までを取り出し、
    // JSON 文字列として正しくデコードする（\uXXXX や \\ を自前で解釈しない）。
    private static func extractCwd(_ line: UnsafeBufferPointer<UInt8>) -> String? {
        guard let i = find(line, cwdPattern) else { return nil }
        var j = i + cwdPattern.count
        var quoted: [UInt8] = [0x22]
        while j < line.count {
            let c = line[j]
            if c == 0x5c {                       // バックスラッシュ: 次の 1 バイトごと通す
                if j + 1 >= line.count { return nil }
                quoted.append(c)
                quoted.append(line[j + 1])
                j += 2
                continue
            }
            if c == 0x22 { break }               // 閉じ引用符
            quoted.append(c)
            j += 1
        }
        if j >= line.count { return nil }        // 閉じ引用符が無い = 壊れた行
        quoted.append(0x22)
        return (try? JSONSerialization.jsonObject(with: Data(quoted),
                                                  options: [.fragmentsAllowed])) as? String
    }

    // パース済みの 1 行から、集計に必要な事実だけを抜き出す。コストはここでは計算しない。
    private static func extractRow(_ root: [String: Any]) -> Row? {
        guard (root["type"] as? String) == "assistant" else { return nil }
        guard let msg = root["message"] as? [String: Any] else { return nil }
        guard let usage = msg["usage"] as? [String: Any] else { return nil }
        guard let model = msg["model"] as? String, !model.isEmpty, model != "<synthetic>" else { return nil }

        let input = getInt(usage, "input_tokens")
        let output = getInt(usage, "output_tokens")
        let cread = getInt(usage, "cache_read_input_tokens")
        let ccreate = getInt(usage, "cache_creation_input_tokens")

        var w5 = 0, w1 = 0
        if let cc = usage["cache_creation"] as? [String: Any] {
            w5 = getInt(cc, "ephemeral_5m_input_tokens")
            w1 = getInt(cc, "ephemeral_1h_input_tokens")
        } else {
            w5 = ccreate
        }

        let ts = root["timestamp"] as? String
        return Row(id: msg["id"] as? String,
                   model: model,
                   ts: ts,
                   epoch: ts.flatMap { parseEpoch($0) } ?? Double.nan,
                   input: input, output: output, cw5: w5, cw1: w1, cread: cread)
    }

    private static func getInt(_ obj: [String: Any], _ name: String) -> Int {
        if let n = obj[name] as? NSNumber { return n.intValue }
        return 0
    }

    // ---- 時刻（Foundation の DateFormatter はスレッド安全でなく、かつ遅いので使わない）----

    // ISO8601 (yyyy-MM-ddTHH:mm:ss[.fff][Z|±HH:MM]) を UTC エポック秒へ。
    private static func parseEpoch(_ s: String) -> Double? {
        let b = Array(s.utf8)
        func num(_ i: Int, _ n: Int) -> Int? {
            guard i + n <= b.count else { return nil }
            var v = 0
            for k in i..<(i + n) {
                let c = b[k]
                guard c >= 0x30, c <= 0x39 else { return nil }
                v = v * 10 + Int(c - 0x30)
            }
            return v
        }
        guard b.count >= 19,
              let y = num(0, 4), b[4] == 0x2d,
              let mo = num(5, 2), b[7] == 0x2d,
              let d = num(8, 2), b[10] == 0x54 || b[10] == 0x20,
              let h = num(11, 2), b[13] == 0x3a,
              let mi = num(14, 2), b[16] == 0x3a,
              let se = num(17, 2)
        else { return nil }

        var i = 19
        var frac = 0.0
        if i < b.count, b[i] == 0x2e {           // 小数秒
            i += 1
            var scale = 0.1
            while i < b.count, b[i] >= 0x30, b[i] <= 0x39 {
                frac += Double(b[i] - 0x30) * scale
                scale /= 10
                i += 1
            }
        }

        var tzOffset = 0                          // 秒。Z/無指定は UTC 扱い。
        if i < b.count, b[i] == 0x2b || b[i] == 0x2d {
            let sign = (b[i] == 0x2d) ? -1 : 1
            guard let oh = num(i + 1, 2) else { return nil }
            var om = 0
            if i + 4 < b.count, b[i + 3] == 0x3a {
                om = num(i + 4, 2) ?? 0
            } else {
                om = num(i + 3, 2) ?? 0
            }
            tzOffset = sign * (oh * 3600 + om * 60)
        }

        let days = daysFromCivil(y, mo, d)
        let secs = Double(days * 86400 + h * 3600 + mi * 60 + se) + frac - Double(tzOffset)
        return secs
    }

    // Howard Hinnant の days_from_civil。1970-01-01 からの日数。
    private static func daysFromCivil(_ y: Int, _ m: Int, _ d: Int) -> Int {
        let yy = y - (m <= 2 ? 1 : 0)
        let era = (yy >= 0 ? yy : yy - 399) / 400
        let yoe = yy - era * 400                                   // [0, 399]
        let doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1   // [0, 365]
        let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy            // [0, 146096]
        return era * 146097 + doe - 719468
    }

    private static func civilFromDays(_ z0: Int) -> (Int, Int, Int) {
        let z = z0 + 719468
        let era = (z >= 0 ? z : z - 146096) / 146097
        let doe = z - era * 146097
        let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365
        let y = yoe + era * 400
        let doy = doe - (365 * yoe + yoe / 4 - yoe / 100)
        let mp = (5 * doy + 2) / 153
        let d = doy - (153 * mp + 2) / 5 + 1
        let m = mp + (mp < 10 ? 3 : -9)
        return (y + (m <= 2 ? 1 : 0), m, d)
    }

    // UTC エポック秒 -> ローカル日付キー "yyyy-MM-dd"。
    // DateFormatter(timeZone: .current, "yyyy-MM-dd") と同じ結果になる。DST は
    // secondsFromGMT(for:) がその瞬間の実効オフセットを返すので正しく扱われる。
    private static func localDayKey(_ epoch: Double) -> String {
        let date = Date(timeIntervalSince1970: epoch)
        let off = TimeZone.current.secondsFromGMT(for: date)
        let local = epoch + Double(off)
        let dayIndex = Int((local / 86400).rounded(.down))
        let (y, m, d) = civilFromDays(dayIndex)
        var s = ""
        s.reserveCapacity(10)
        s += String(format: "%04d-%02d-%02d", y, m, d)
        return s
    }

    // ---- プロジェクト識別 ----------------------------------------------------

    private func projectName(from filePath: String) -> String {
        var rel = filePath
        if rel.hasPrefix(projectsDir) {
            rel = String(rel.dropFirst(projectsDir.count))
            while rel.hasPrefix("/") { rel.removeFirst() }
        }
        if let slash = rel.firstIndex(of: "/") {
            return String(rel[rel.startIndex..<slash])
        }
        return rel
    }

    // Claude Code がフォルダ名生成に使う規則: 英数字(ASCII)以外をすべて '-' に。
    private static func encodePath(_ s: String) -> String {
        var out = ""
        out.reserveCapacity(s.utf8.count)
        for u in s.unicodeScalars {
            let v = u.value
            let isAlnum = (v >= 48 && v <= 57) || (v >= 65 && v <= 90) || (v >= 97 && v <= 122)
            out.append(isAlnum ? Character(u) : "-")
        }
        return out
    }

    private static func baseName(_ path: String) -> String {
        var p = Substring(path)
        while p.hasSuffix("/") { p = p.dropLast() }
        if let i = p.lastIndex(of: "/") { return String(p[p.index(after: i)...]) }
        return String(p)
    }

    // home 配下なら接頭辞を ~ に短縮。
    private func displayPath(_ path: String) -> String {
        if path == homeDir { return "~" }
        if path.hasPrefix(homeDir + "/") { return "~" + path.dropFirst(homeDir.count) }
        return path
    }

    // フォルダの「真のルート cwd」を順序非依存に更新(encode 一致を優先、同条件は辞書順最小)。
    private func updateCanonical(project: String, cwd: String) {
        let matches = (Stats.encodePath(cwd) == project)
        guard let cur = byProjectCanonical[project] else {
            byProjectCanonical[project] = cwd
            byProjectCanonicalMatch[project] = matches
            return
        }
        let curMatch = byProjectCanonicalMatch[project] ?? false
        if matches && !curMatch {
            byProjectCanonical[project] = cwd
            byProjectCanonicalMatch[project] = true
        } else if matches == curMatch && cwd < cur {
            byProjectCanonical[project] = cwd
        }
    }

    // ---- 集計バケット --------------------------------------------------------

    private func apply(_ b: inout Bucket, _ input: Int, _ output: Int, _ w5: Int, _ w1: Int, _ cacheRead: Int, _ cost: Double) {
        b.input += input
        b.output += output
        b.cacheWrite5m += w5
        b.cacheWrite1h += w1
        b.cacheRead += cacheRead
        b.cost += cost
        b.messages += 1
    }

    private func applyKey(_ map: inout [String: Bucket], _ key: String, _ input: Int, _ output: Int, _ w5: Int, _ w1: Int, _ cacheRead: Int, _ cost: Double) {
        var b = map[key] ?? Bucket()
        apply(&b, input, output, w5, w1, cacheRead, cost)
        map[key] = b
    }

    private func addBucket(_ acc: inout Bucket, _ b: Bucket) {
        acc.input += b.input
        acc.output += b.output
        acc.cacheWrite5m += b.cacheWrite5m
        acc.cacheWrite1h += b.cacheWrite1h
        acc.cacheRead += b.cacheRead
        acc.cost += b.cost
        acc.messages += b.messages
    }

    // ---- スナップショット ----------------------------------------------------

    // index.html が期待する形の JSON 文字列を返す
    func snapshotJson() -> String {
        lock.lock()
        defer { lock.unlock() }

        let models = byModel
            .map { dto($0.value, name: $0.key) }
            .sorted { ($0["tokens"] as! Int) > ($1["tokens"] as! Int) }
        let projects = mergedProjects()

        let snap: [String: Any] = [
            "total": dto(total, name: nil),
            "models": models,
            "projects": projects,
            "daily": dailySeries(371),
            "lastActivity": lastActivity as Any,
            "startedAt": startedAt,
            "projectsDir": projectsDir,
            "intervalMs": intervalMs,
            "pricing": pricing.map { ["key": $0.key, "in": $0.inP, "out": $0.outP] as [String: Any] },
            "ui": uiObject ?? NSNull(),
            "now": isoOut.string(from: Date()),
            "scan": [
                "scanning": scanning,
                "filesDone": scanFilesDone,
                "filesTotal": scanFilesTotal,
                "bytesDone": scanBytesDone,
                "bytesTotal": scanBytesTotal,
                "fromCache": false,
            ] as [String: Any],
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: snap, options: []),
              let s = String(data: data, encoding: .utf8) else { return "{}" }
        return s
    }

    // basename(真のルート) でグルーピングし、移動(存在1+消滅n)だけを1行へ統合する。呼び出しは lock 内。
    private func mergedProjects() -> [[String: Any]] {
        let fm = FileManager.default
        func canonical(_ folder: String) -> String { byProjectCanonical[folder] ?? folder }
        var existsCache: [String: Bool] = [:]
        func dirExists(_ path: String) -> Bool {
            if let c = existsCache[path] { return c }
            var isDir: ObjCBool = false
            let r = fm.fileExists(atPath: path, isDirectory: &isDir) && isDir.boolValue
            existsCache[path] = r
            return r
        }

        var groups: [String: [String]] = [:]
        for folder in byProject.keys {
            groups[Stats.baseName(canonical(folder)), default: []].append(folder)
        }

        var rows: [(name: String, bucket: Bucket)] = []
        for (_, folders) in groups {
            let existing = folders.filter { dirExists(canonical($0)) }
            let gone = folders.filter { !dirExists(canonical($0)) }
            if existing.count == 1 && gone.count >= 1 {
                let target = existing[0]
                var merged = Bucket()
                for f in folders { if let b = byProject[f] { addBucket(&merged, b) } }
                rows.append((displayPath(canonical(target)), merged))
            } else {
                for f in folders {
                    if let b = byProject[f] { rows.append((displayPath(canonical(f)), b)) }
                }
            }
        }
        return rows
            .sorted { $0.bucket.tokens > $1.bucket.tokens }
            .map { dto($0.bucket, name: $0.name) }
    }

    private func dto(_ b: Bucket, name: String?) -> [String: Any] {
        var d: [String: Any] = [
            "input": b.input,
            "output": b.output,
            "cacheWrite5m": b.cacheWrite5m,
            "cacheWrite1h": b.cacheWrite1h,
            "cacheRead": b.cacheRead,
            "cost": b.cost,
            "messages": b.messages,
            "tokens": b.tokens,
        ]
        d["name"] = name as Any? ?? NSNull()
        return d
    }

    // 直近 days 日分の日別系列（データの無い日も0埋め、古い→新しい順）。呼び出しは lock 内で。
    private func dailySeries(_ days: Int) -> [[String: Any]] {
        var list: [[String: Any]] = []
        list.reserveCapacity(days)
        let cal = Calendar.current
        let today = cal.startOfDay(for: Date())
        for i in stride(from: days - 1, through: 0, by: -1) {
            guard let day = cal.date(byAdding: .day, value: -i, to: today) else { continue }
            let key = dayFmt.string(from: day)
            if let b = byDay[key] {
                list.append(["date": key, "tokens": b.tokens, "cost": b.cost, "messages": b.messages])
            } else {
                list.append(["date": key, "tokens": 0, "cost": 0.0, "messages": 0])
            }
        }
        return list
    }
}
