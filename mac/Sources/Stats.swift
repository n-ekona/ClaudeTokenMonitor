import Foundation

// Claude Code のトランスクリプト(~/.claude/projects/**/*.jsonl)を集計する。
// windows 版 Stats.cs (server.js からの移植) を Swift へ移植したもの。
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

    var projectsDir: String
    private let defaultProjectsDir: String          // 既定の監視ルート(env or ~/.claude/projects)
    private let homeDir: String                    // displayPath の ~ 短縮基準(projectsDir 上書きと無関係に実 home)
    private let configPath: String                  // ~/Library/Application Support/ClaudeTokenMonitor/config.json
    var onChanged: (() -> Void)?

    private let lock = NSLock()
    private var total = Bucket()
    private var byModel: [String: Bucket] = [:]
    private var byProject: [String: Bucket] = [:]
    private var byDay: [String: Bucket] = [:]      // "yyyy-MM-dd"(ローカル日付) -> bucket
    // フォルダ(プロジェクトキー) -> 真のルート cwd と、それが encode(cwd)==folder か。移動統合用。
    private var byProjectCanonical: [String: String] = [:]
    private var byProjectCanonicalMatch: [String: Bool] = [:]
    private var seenIds = Set<String>()
    private var offsets: [String: Int] = [:]
    // 「最後に処理した行の timestamp」ではなく「timestamp の最大値」。前者は走査順に
    // 依存するため、並列パースにも永続キャッシュにも乗らない。
    private var lastActivity: String?
    private var lastActivityAt: Date?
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
    private var lastProgressPush = 0.0

    private let isoOut: ISO8601DateFormatter
    private let isoParse: ISO8601DateFormatter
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
        isoParse = ISO8601DateFormatter()
        isoParse.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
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

    // 集計状態を全消去（パス変更・再スキャン・単価変更で使う）。呼び出しは lock 内。
    private func clearState() {
        total = Bucket()
        byModel.removeAll()
        byProject.removeAll()
        byDay.removeAll()
        byProjectCanonical.removeAll()
        byProjectCanonicalMatch.removeAll()
        seenIds.removeAll()
        offsets.removeAll()
        lastActivity = nil
        lastActivityAt = nil
    }

    // 監視対象パスを変更し、全クリアして再スキャン。空文字なら既定へ戻す。
    // 再スキャンは timerQueue 上で走らせ、UI スレッドを塞がない。
    func setProjectsDir(_ path: String?) {
        let trimmed = path?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.projectsDir = trimmed.isEmpty ? self.defaultProjectsDir : trimmed
            self.clearState()
            self.lock.unlock()
            self.fullScan()
            self.saveConfig()
        }
    }

    // 集計を全クリアして再スキャン（リセット）。
    func rescan() {
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.clearState()
            self.lock.unlock()
            self.fullScan()
        }
    }

    // モデル単価を上書きし、コスト再計算のため全クリアして再スキャン。設定ファイルへ保存。
    func setPricing(_ list: [(key: String, inP: Double, outP: Double)]) {
        timerQueue.async { [weak self] in
            guard let self = self else { return }
            self.lock.lock()
            self.pricing = list.isEmpty ? Stats.DEFAULT_PRICING : list
            self.clearState()
            self.lock.unlock()
            self.fullScan()
            self.saveConfig()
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

    private func tick() {
        // タイマーコールバックの再入を防止
        if ticking { return }
        ticking = true
        defer { ticking = false }
        // ロックはファイル単位で取る。スキャン全体を囲うと snapshotJson が
        // 同じロックで待たされ、UI がスキャン中ずっと止まる。
        for f in enumerateFiles() {
            lock.lock()
            _ = ingestFile(f)
            lock.unlock()
        }
        // 変化の有無に関わらず毎ティック通知（UIのハートビート＆相対時刻更新のため）
        onChanged?()
    }

    private struct FileEntry {
        let path: String
        let size: Int
        let sortKey: [UInt8]   // フルパスの UTF-8 バイト列。走査順はこれで決める。
    }

    // projectsDir 配下の *.jsonl を列挙し、サイズも取る（進捗バーの分母になる）。
    // 全 4,875 ファイルの stat スイープは実測 21ms で、最速のパースより 300 倍安い。
    //
    // 走査順はフルパスの UTF-8 バイト昇順に固定する（= scripts/ref_merge.py が
    // sorted() で採っている順序）。重複排除が message.id の先勝ちで、重複コピー間で
    // usage が食い違う ID が 15,757 件あるため、走査順は表示される金額を左右する。
    // OS の列挙順(FileManager.enumerator)に任せると 3 版で数値がずれる。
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
            out.append(FileEntry(path: p, size: size, sortKey: Array(p.utf8)))
        }
        out.sort { $0.sortKey.lexicographicallyPrecedes($1.sortKey) }
        return out
    }

    // timerQueue 上でのみ呼ぶ。UI スレッドからは決して呼ばない。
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

        for f in files {
            lock.lock()
            _ = ingestFile(f)
            scanFilesDone += 1
            scanBytesDone += f.size
            lock.unlock()
            pushProgress(force: false)
        }

        lock.lock()
        scanning = false
        lock.unlock()
        onChanged?()
    }

    // 進捗を UI へ流す。200ms 間隔で間引く（timerQueue 上でのみ呼ぶ）。
    private func pushProgress(force: Bool) {
        let now = Date().timeIntervalSince1970
        if !force && now - lastProgressPush < 0.2 { return }
        lastProgressPush = now
        onChanged?()
    }

    // 前回オフセット以降の追記分だけ、1MiB ずつストリーミングで読む。反映があれば true。
    //
    // 旧実装はファイル全体を Data -> subdata -> String -> split(Character) と 3〜4 重に
    // コピーしていた（21MB のファイルではそれらが同時に生存する）。ここでは生バイトのまま
    // 改行で切り、JSON パースに渡す行だけをコピーする。
    @discardableResult
    private func ingestFile(_ entry: FileEntry) -> Bool {
        let size = entry.size
        var offset = offsets[entry.path] ?? 0
        if size < offset { offset = 0 }   // 縮んだ(再生成)ならリセット
        if size == offset { return false } // 変化なし

        guard let fh = FileHandle(forReadingAtPath: entry.path) else { return false }
        defer { try? fh.close() }
        do { try fh.seek(toOffset: UInt64(offset)) } catch { return false }

        let project = projectName(from: entry.path)
        var changed = false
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
                var i = 0
                while i < buf.count {
                    guard let nl = Stats.findByte(buf, 0x0a, from: i) else { break }
                    if carry.isEmpty {
                        let slice = UnsafeBufferPointer(rebasing: buf[start..<nl])
                        if processLineBytes(slice, project: project) { changed = true }
                    } else {
                        carry.append(contentsOf: buf[start..<nl])
                        carry.withUnsafeBufferPointer { c in
                            if processLineBytes(c, project: project) { changed = true }
                        }
                        carry.removeAll(keepingCapacity: true)
                    }
                    start = nl + 1
                    i = start
                }
                if start < buf.count { carry.append(contentsOf: buf[start...]) }
            }
            }
        }

        // 完全行(最後の改行まで)のバイト数 = 読んだ総量 - 末尾の未完行。
        // 旧実装はここでデコード後の文字列を再エンコードした長さを使っていたため、
        // 不正な UTF-8 が U+FFFD(3 バイト)に化けるとオフセットが実データを飛び越え、
        // 以後そのファイルへの追記を永久に取りこぼしていた。
        let consumed = totalRead - carry.count
        if consumed <= 0 { return false }
        offsets[entry.path] = offset + consumed
        return changed
    }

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

    // 生バイトの 1 行を処理する。
    //
    // 前置フィルタの健全性: バイト列 `"usage"`(引用符込み 7 バイト)は JSON 文字列の内側には
    // 出現しえない。文字列中の `"` は `\"` にエスケープされるからである。よってこの 7 バイトを
    // 含まない行に usage キーは存在しえず、JSON パースを省いてよい。経験則ではなく健全性の議論。
    // 実コーパスではこれによりパーサに渡るバイトが 69% 減る。
    private func processLineBytes(_ line: UnsafeBufferPointer<UInt8>, project: String) -> Bool {
        // 空行・空白のみの行を生バイトで弾く（旧実装は trimmingCharacters で数MBの行を
        // 空判定のためだけに丸ごと複製していた）。
        var firstNonWS = -1
        for i in 0..<line.count {
            let b = line[i]
            if b != 0x20 && b != 0x09 && b != 0x0d && b != 0x0a { firstNonWS = i; break }
        }
        if firstNonWS < 0 { return false }

        // cwd は集計可否・dedup と独立に、全行種から捕捉する（フォルダの真のルート特定用）。
        // 同じ論法で `"cwd":"` も JSON 文字列の内側には出現しえない。実コーパス 345,120 行で
        // このバイト抽出器の結果は JSON パース結果と完全一致した。
        if let cwd = extractCwd(line), !cwd.isEmpty {
            updateCanonical(project: project, cwd: cwd)
        }

        if Stats.find(line, Stats.usagePattern) == nil { return false }

        guard let root = (try? JSONSerialization.jsonObject(with: Data(buffer: line))) as? [String: Any]
        else { return false }
        return aggregate(root, project: project)
    }

    // `"cwd":"` の直後から、エスケープを保ったまま閉じ引用符までを取り出し、
    // JSON 文字列として正しくデコードする（\uXXXX や \\ を自前で解釈しない）。
    private func extractCwd(_ line: UnsafeBufferPointer<UInt8>) -> String? {
        guard let i = Stats.find(line, Stats.cwdPattern) else { return nil }
        var j = i + Stats.cwdPattern.count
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

    // パース済みの 1 行を集計へ反映する。cwd の捕捉は processLineBytes 側で済んでいる。
    private func aggregate(_ root: [String: Any], project: String) -> Bool {
        guard (root["type"] as? String) == "assistant" else { return false }
        guard let msg = root["message"] as? [String: Any] else { return false }
        guard let usage = msg["usage"] as? [String: Any] else { return false }
        guard let model = msg["model"] as? String, !model.isEmpty, model != "<synthetic>" else { return false }

        // メッセージIDで重複排除
        if let id = msg["id"] as? String {
            if !seenIds.insert(id).inserted { return false }
        }

        let input = getInt(usage, "input_tokens")
        let output = getInt(usage, "output_tokens")
        let cacheRead = getInt(usage, "cache_read_input_tokens")
        let cacheCreateTotal = getInt(usage, "cache_creation_input_tokens")

        var w5 = 0, w1 = 0
        if let cc = usage["cache_creation"] as? [String: Any] {
            w5 = getInt(cc, "ephemeral_5m_input_tokens")
            w1 = getInt(cc, "ephemeral_1h_input_tokens")
        } else {
            w5 = cacheCreateTotal
        }

        let (inP, outP) = priceFor(model)
        let cost =
            Double(input) / 1e6 * inP +
            Double(output) / 1e6 * outP +
            Double(w5) / 1e6 * inP * Stats.cacheWrite5mMult +
            Double(w1) / 1e6 * inP * Stats.cacheWrite1hMult +
            Double(cacheRead) / 1e6 * inP * Stats.cacheReadMult

        apply(&total, input, output, w5, w1, cacheRead, cost)
        applyKey(&byModel, model, input, output, w5, w1, cacheRead, cost)
        applyKey(&byProject, project, input, output, w5, w1, cacheRead, cost)

        if let ts = root["timestamp"] as? String, let date = parseTimestamp(ts) {
            if lastActivityAt == nil || date > lastActivityAt! {
                lastActivityAt = date
                lastActivity = ts
            }
            let dayKey = dayFmt.string(from: date)
            applyKey(&byDay, dayKey, input, output, w5, w1, cacheRead, cost)
        }
        return true
    }

    private func parseTimestamp(_ ts: String) -> Date? {
        if let d = isoParse.date(from: ts) { return d }
        // 小数秒なしの ISO8601 もフォールバックで受ける
        let alt = ISO8601DateFormatter()
        alt.formatOptions = [.withInternetDateTime]
        return alt.date(from: ts)
    }

    private func getInt(_ obj: [String: Any], _ name: String) -> Int {
        if let n = obj[name] as? NSNumber { return n.intValue }
        return 0
    }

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

    private func addBucket(_ acc: inout Bucket, _ b: Bucket) {
        acc.input += b.input
        acc.output += b.output
        acc.cacheWrite5m += b.cacheWrite5m
        acc.cacheWrite1h += b.cacheWrite1h
        acc.cacheRead += b.cacheRead
        acc.cost += b.cost
        acc.messages += b.messages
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
