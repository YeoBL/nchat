// Native cache viewer. Downloads and explicit replies use narrow nchat bridges;
// previews never select a chat or issue read receipts.
import AppKit
import SQLite3
import ImageIO
import Darwin
import QuartzCore

struct UnreadChat: Codable, Equatable {
    let id: String
    let name: String
    let service: String
    let count: Int
    let latest: Int64
    let cachePath: String
    var revision: Int64 = 0
    var messageIDs: [String] = []
    var isFavourite: Bool? = nil
    var key: String { cachePath + "\n" + id }
}

struct PreviewMessage {
    let sender: String
    let text: String
    let time: Int64
    let attachment: Bool
    var image: NSImage? = nil
    var imageURL: URL? = nil
    var id: String = ""
    var needsDownload = false
    var attachmentStatus: String? = nil
    var isViewOnce = false
}

let messageLinkDetector = try? NSDataDetector(types: NSTextCheckingResult.CheckingType.link.rawValue)

func clean(_ value: String) -> String {
    value.components(separatedBy: .controlCharacters).joined(separator: " ")
}

func messageDate(_ milliseconds: Int64) -> Date {
    Date(timeIntervalSince1970: Double(milliseconds) / 1000)
}

func decodedFileField(_ info: String, index: Int) -> String? {
    let parts = info.trimmingCharacters(in: .whitespacesAndNewlines).split(separator: ",", omittingEmptySubsequences: false)
    guard parts.indices.contains(index), parts[index].count <= 32768, parts[index].count % 2 == 0 else { return nil }
    let hex = Array(parts[index].utf8)
    var bytes: [UInt8] = []
    for i in stride(from: 0, to: hex.count, by: 2) {
        guard let byte = UInt8(String(decoding: hex[i...i+1], as: UTF8.self), radix: 16) else { return nil }
        bytes.append(byte)
    }
    return String(bytes: bytes, encoding: .utf8)
}

func decodedFilePath(_ info: String) -> String? {
    guard let path = decodedFileField(info, index: 2), path.hasPrefix("/"), !path.contains("\0") else { return nil }
    return path
}

func isViewOnce(_ info: String, text: String = "") -> Bool {
    let label = text.trimmingCharacters(in: .whitespacesAndNewlines)
    return decodedFileField(info, index: 4) == "1" || label.hasPrefix("[View once]") ||
        label.hasPrefix("[View-once ")
}

func isImageReference(_ info: String) -> Bool {
    let name = (decodedFileField(info, index: 2) ?? "").lowercased()
    let mime = decodedFileField(info, index: 3) ?? ""
    return ["[photo]", "[sticker]"].contains(name) || mime.hasPrefix("image/") ||
        ["jpg", "jpeg", "png", "webp", "gif", "heic", "avif", "tiff", "bmp"].contains((name as NSString).pathExtension)
}

func cachedImageURL(_ fileURL: URL, cacheRoot: String) -> URL? {
    guard fileURL.isFileURL else { return nil }
    let url = fileURL.resolvingSymlinksInPath()
    let root = URL(fileURLWithPath: cacheRoot).resolvingSymlinksInPath().path + "/"
    // Only nchat-owned local files; never fetch a URL or follow an outside symlink.
    guard url.path.hasPrefix(root),
          let values = try? url.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey]),
          values.isRegularFile == true, (values.fileSize ?? Int.max) <= 50_000_000,
          let source = CGImageSourceCreateWithURL(url as CFURL, [kCGImageSourceShouldCache: false] as CFDictionary),
          CGImageSourceGetCount(source) > 0 else { return nil }
    return url
}

func cachedThumbnail(_ info: String, cacheRoot: String) -> NSImage? {
    guard !isViewOnce(info), let path = decodedFilePath(info),
          let url = cachedImageURL(URL(fileURLWithPath: path), cacheRoot: cacheRoot),
          let source = CGImageSourceCreateWithURL(url as CFURL, [kCGImageSourceShouldCache: false] as CFDictionary),
          let cg = CGImageSourceCreateThumbnailAtIndex(source, 0, [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 640
          ] as CFDictionary) else { return nil }
    return NSImage(cgImage: cg, size: NSSize(width: cg.width, height: cg.height))
}

// Shared by the badge and expanded rows: a filtered event must not reappear on expansion.
let unreadCandidatePredicate = """
    m.isOutgoing = 0 AND m.isRead = 0 AND COALESCE(m.isDeleted, 0) = 0
    AND COALESCE(ch.isArchived, 0) = 0 AND COALESCE(ch.isMuted, 0) = 0
    AND m.chatId != 'status@broadcast'
    AND COALESCE(m.text, '') NOT IN ('[Joined]', '[Left]')
    AND COALESCE(m.text, '') NOT GLOB '[[]Added *]'
    AND COALESCE(m.text, '') NOT GLOB '[[]Removed *]'
    """

struct Snapshot: Codable {
    var chats: [UnreadChat] = []
    var error: String? = nil
    var syncOffline = false
    // Keep the frozen order and upper bound, dropping IDs no longer listed.
    func eligible(_ frozen: UnreadChat) -> UnreadChat? {
        guard error == nil, let current = chats.first(where: { $0.key == frozen.key }) else { return nil }
        var listed = Set(current.messageIDs)
        var target = frozen
        target.messageIDs = frozen.messageIDs.filter { listed.remove($0) != nil }
        return target.messageIDs.isEmpty ? nil : target
    }

    var total: Int { chats.reduce(0) { $0 + $1.count } }
    var hasFavouriteUnread: Bool {
        !syncOffline && error == nil && chats.contains { $0.isFavourite == true && $0.count > 0 }
    }
    // Services whose favourite chats have unreads; each gets an amber star on the icon.
    var favouriteUnreadServices: Set<String> {
        hasFavouriteUnread ? Set(chats.filter { $0.isFavourite == true && $0.count > 0 }.map(\.service)) : []
    }
    var title: String { syncOffline ? "nchat offline" : (error == nil ? "nchat \(total)" : "nchat ?") }
    // Which services the unread chats come from, for the menu-bar icon colour.
    var unreadServices: Set<String> {
        syncOffline || error != nil ? [] : Set(chats.filter { $0.count > 0 }.map(\.service))
    }
}

struct CacheError: Error, CustomStringConvertible {
    let description: String
}

// The companion can miss a cross-device read receipt during a disconnect.
// Only the native Mac app's up-to-date, explicit zero can retire its stale badge.
func whatsappChatsConfirmedRead(_ chats: [UnreadChat], databasePath: String) -> Set<String> {
    guard chats.contains(where: { $0.service == "WhatsApp" }) else { return [] }
    var db: OpaquePointer?
    guard sqlite3_open_v2(databasePath, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nil) == SQLITE_OK,
          let db = db else { sqlite3_close(db); return [] }
    defer { sqlite3_close(db) }
    sqlite3_busy_timeout(db, 100)
    var statement: OpaquePointer?
    guard sqlite3_prepare_v2(db, "SELECT ZUNREADCOUNT,ZLASTMESSAGEDATE FROM ZWACHATSESSION WHERE ZCONTACTJID=?1", -1, &statement, nil) == SQLITE_OK,
          let statement = statement else { sqlite3_finalize(statement); return [] }
    defer { sqlite3_finalize(statement) }
    let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
    // The Mac app can use a linked ID for a chat that nchat stores by phone (or vice versa).
    // Require every pending incoming message to match in one native chat before using its read state.
    var byMessage: OpaquePointer?
    sqlite3_prepare_v2(db, """
        WITH wanted AS (SELECT DISTINCT value FROM json_each(?1))
        SELECT c.ZUNREADCOUNT, c.ZLASTMESSAGEDATE FROM wanted w
        CROSS JOIN ZWAMESSAGE m ON m.ZSTANZAID = w.value AND m.ZISFROMME = 0
        JOIN ZWACHATSESSION c ON c.Z_PK = m.ZCHATSESSION
        WHERE c.ZCONTACTJID LIKE ?2
        GROUP BY c.Z_PK
        HAVING COUNT(DISTINCT m.ZSTANZAID) = (SELECT COUNT(*) FROM wanted)
        LIMIT 2
        """, -1, &byMessage, nil)
    defer { sqlite3_finalize(byMessage) }
    func isCaughtUp(_ row: OpaquePointer, through timestamp: Int64) -> Bool {
        guard sqlite3_column_type(row, 0) != SQLITE_NULL,
              sqlite3_column_type(row, 1) != SQLITE_NULL else { return false }
        let nativeLatestUnix = sqlite3_column_double(row, 1) + 978_307_200 // Core Data epoch.
        return sqlite3_column_int64(row, 0) == 0 && nativeLatestUnix >= Double(timestamp / 1000)
    }
    var confirmed: Set<String> = []
    for chat in chats where chat.service == "WhatsApp" {
        sqlite3_reset(statement)
        sqlite3_clear_bindings(statement)
        guard sqlite3_bind_text(statement, 1, chat.id, -1, transient) == SQLITE_OK else { continue }
        let direct = sqlite3_step(statement)
        if direct == SQLITE_ROW {
            if isCaughtUp(statement, through: chat.latest) { confirmed.insert(chat.key) }
            continue
        }
        guard direct == SQLITE_DONE, let byMessage, !chat.messageIDs.isEmpty else { continue }
        let alternateAddress: String
        if chat.id.hasSuffix("@s.whatsapp.net") { alternateAddress = "%@lid" }
        else if chat.id.hasSuffix("@lid") { alternateAddress = "%@s.whatsapp.net" }
        else { continue }
        guard let ids = try? JSONEncoder().encode(chat.messageIDs) else { continue }
        sqlite3_reset(byMessage)
        sqlite3_clear_bindings(byMessage)
        guard sqlite3_bind_text(byMessage, 1, String(decoding: ids, as: UTF8.self), -1, transient) == SQLITE_OK,
              sqlite3_bind_text(byMessage, 2, alternateAddress, -1, transient) == SQLITE_OK,
              sqlite3_step(byMessage) == SQLITE_ROW,
              isCaughtUp(byMessage, through: chat.latest), sqlite3_step(byMessage) == SQLITE_DONE else { continue }
        confirmed.insert(chat.key)
    }
    return confirmed
}

final class Cache {
    var dismissed: Set<String> = [] {
        didSet { if oldValue != dismissed { version = -1 } }
    }
    private var dismissalPredicate: String {
        guard !dismissed.isEmpty, let data = try? JSONEncoder().encode(Array(dismissed)) else { return "" }
        // Hex-encoded JSON is data, never interpolated SQL identifiers/text.
        let hex = data.map { String(format: "%02x", $0) }.joined()
        return " AND (m.chatId || char(10) || m.id) NOT IN (SELECT value FROM json_each(CAST(X'\(hex)' AS TEXT)))"
    }
    // Telegram now backfills full settings on sync. Unknown is not unarchived.
    private var knownSettingsPredicate: String {
        service == "Telegram" ? " AND ch.isArchived IS NOT NULL AND ch.isMuted IS NOT NULL" : ""
    }
    private var membershipPredicate: String {
        // Older caches still open while nchat upgrades them on its next start.
        guard service == "Telegram", let check = try? prepare("SELECT 1 FROM sqlite_master WHERE type='table' AND name='chat_membership'") else { return "" }
        defer { sqlite3_finalize(check) }
        guard sqlite3_step(check) == SQLITE_ROW else { return "" }
        return " AND NOT EXISTS (SELECT 1 FROM chat_membership cm WHERE cm.chatId=m.chatId AND cm.isMember=0)"
    }
    let path: String
    let service: String
    private var db: OpaquePointer?
    private var version: Int64 = -1
    private var cached: [UnreadChat] = []
    private let inode: NSNumber?
    private let readTimeout: TimeInterval

    init(path: String, service: String, readTimeout: TimeInterval = 3) throws {
        self.path = path
        self.service = service
        self.readTimeout = readTimeout
        inode = (try FileManager.default.attributesOfItem(atPath: path))[.systemFileNumber] as? NSNumber
        guard sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nil) == SQLITE_OK else {
            let detail = db.map { String(cString: sqlite3_errmsg($0)) } ?? "Cannot open cache"
            sqlite3_close(db); db = nil
            throw CacheError(description: detail)
        }
        sqlite3_busy_timeout(db, 250)
    }

    deinit { sqlite3_close(db) }

    func replaced() -> Bool {
        let current = try? FileManager.default.attributesOfItem(atPath: path)[.systemFileNumber] as? NSNumber
        return current != inode
    }

    func prepare(_ sql: String) throws -> OpaquePointer {
        var statement: OpaquePointer?
        guard sqlite3_prepare_v2(db, sql, -1, &statement, nil) == SQLITE_OK, let result = statement else {
            throw CacheError(description: String(cString: sqlite3_errmsg(db)))
        }
        return result
    }

    func rows() throws -> [UnreadChat] {
        let currentVersion: Int64 = try {
            let check = try prepare("PRAGMA data_version")
            defer { sqlite3_finalize(check) }
            guard sqlite3_step(check) == SQLITE_ROW else { throw CacheError(description: "Cache is busy") }
            return sqlite3_column_int64(check, 0)
        }()
        if currentVersion == version { return cached }

        // Still bounded for nchat's writer, with scheduling headroom under load.
        // Use a monotonic clock so wall-clock corrections cannot cancel reads.
        var deadline = ProcessInfo.processInfo.systemUptime + readTimeout
        return try withUnsafeMutablePointer(to: &deadline) { deadline in
            sqlite3_progress_handler(db, 2000, { raw in
                guard let raw = raw else { return 0 }
                return ProcessInfo.processInfo.systemUptime > raw.assumingMemoryBound(to: Double.self).pointee ? 1 : 0
            }, deadline)
            defer { sqlite3_progress_handler(db, 0, nil, nil) }
            return try queryRows(version: currentVersion)
        }
    }

    private func queryRows(version currentVersion: Int64) throws -> [UnreadChat] {
        // A later incoming read retires older orphaned WhatsApp unread flags.
        // Outgoing messages are not read progress. This never rewrites flags.
        let statement = try prepare("""
            WITH candidates AS MATERIALIZED (
                SELECT m.chatId, m.id, COALESCE(NULLIF(c.name, ''), m.chatId) AS name, m.timeSent
                FROM messages m
                LEFT JOIN chats2 ch ON ch.id = m.chatId
                LEFT JOIN contacts2 c ON c.id = m.chatId
                WHERE \(unreadCandidatePredicate)\(knownSettingsPredicate)\(dismissalPredicate)\(membershipPredicate)
            ), progress AS (
                SELECT chatId, MAX(timeSent) AS time FROM messages
                WHERE isOutgoing = 0 AND isRead = 1
                    AND chatId IN (SELECT chatId FROM candidates)
                GROUP BY chatId
            )
            SELECT m.chatId, m.name, COUNT(*), MAX(m.timeSent), json_group_array(m.id)
            FROM candidates m
            LEFT JOIN progress p ON p.chatId = m.chatId
            WHERE \(service == "Telegram" ? "1" : "m.timeSent > COALESCE(p.time, 0)")
            GROUP BY m.chatId
            ORDER BY MAX(m.timeSent) DESC, m.chatId
            """)
        defer { sqlite3_finalize(statement) }
        var result: [UnreadChat] = []
        var step = sqlite3_step(statement)
        while step == SQLITE_ROW {
            result.append(UnreadChat(id: String(cString: sqlite3_column_text(statement, 0)),
                name: String(cString: sqlite3_column_text(statement, 1)), service: service,
                count: Int(sqlite3_column_int64(statement, 2)), latest: sqlite3_column_int64(statement, 3), cachePath: path, revision: currentVersion,
                messageIDs: try JSONDecoder().decode([String].self, from: Data(String(cString: sqlite3_column_text(statement, 4)).utf8))))
            step = sqlite3_step(statement)
        }
        guard step == SQLITE_DONE else { throw CacheError(description: String(cString: sqlite3_errmsg(db))) }
        cached = result
        version = currentVersion
        return result
    }

    func preview(chatID: String) throws -> [PreviewMessage] {
        // A separate bounded SELECT, fully finalized before decoding images.
        // No open-chat action, downloads, or read-state changes are involved.
        var deadline = ProcessInfo.processInfo.systemUptime + readTimeout
        let records: [(PreviewMessage, String)] = try withUnsafeMutablePointer(to: &deadline) { deadline in
            sqlite3_progress_handler(db, 2000, { raw in
                guard let raw = raw else { return 0 }
                return ProcessInfo.processInfo.systemUptime > raw.assumingMemoryBound(to: Double.self).pointee ? 1 : 0
            }, deadline)
            defer { sqlite3_progress_handler(db, 0, nil, nil) }
            let statement = try prepare("""
                WITH progress AS (
                    SELECT MAX(timeSent) AS time FROM messages
                    WHERE chatId = ?1 AND isOutgoing = 0 AND isRead = 1
                )
                SELECT COALESCE(NULLIF(c.name, ''), NULLIF(m.senderId, ''), 'Unknown sender'),
                       COALESCE(m.text, ''), m.timeSent,
                       COALESCE(m.fileInfo, ''), m.id
                FROM messages m LEFT JOIN contacts2 c ON c.id = m.senderId
                LEFT JOIN chats2 ch ON ch.id = m.chatId CROSS JOIN progress p
                WHERE m.chatId = ?1 AND \(unreadCandidatePredicate)\(knownSettingsPredicate)\(dismissalPredicate)\(membershipPredicate)
                    \(service == "Telegram" ? "" : "AND m.timeSent > COALESCE(p.time, 0)")
                ORDER BY m.timeSent DESC, m.id DESC LIMIT 200
                """)
            defer { sqlite3_finalize(statement) }
            let transient = unsafeBitCast(-1, to: sqlite3_destructor_type.self)
            guard sqlite3_bind_text(statement, 1, chatID, -1, transient) == SQLITE_OK else {
                throw CacheError(description: "Cannot select chat")
            }
            var messages: [(PreviewMessage, String)] = []
            var step = sqlite3_step(statement)
            while step == SQLITE_ROW {
                let info = String(cString: sqlite3_column_text(statement, 3))
                let text = String(cString: sqlite3_column_text(statement, 1))
                let hidden = isViewOnce(info, text: text)
                messages.append((PreviewMessage(sender: String(cString: sqlite3_column_text(statement, 0)),
                    text: hidden ? (isImageReference(info) || text.hasPrefix("[View-once photo]") ?
                        "View-once photo" : "View-once attachment") : text, time: sqlite3_column_int64(statement, 2),
                    attachment: !info.isEmpty || hidden, id: String(cString: sqlite3_column_text(statement, 4)),
                    isViewOnce: hidden), info))
                step = sqlite3_step(statement)
            }
            guard step == SQLITE_DONE else { throw CacheError(description: String(cString: sqlite3_errmsg(db))) }
            return messages.reversed()
        }
        let cacheRoot = URL(fileURLWithPath: path).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().path
        // ponytail: cap thumbnail decoding at 20 per expansion; remaining attachments stay labelled.
        var images = 0
        return records.map { message, info in
            var result = message
            if result.isViewOnce {
                result.attachmentStatus = "Hidden · Ctrl+V in nchat to view"
                return result
            }
            if images < 20, let image = cachedThumbnail(info, cacheRoot: cacheRoot) {
                result.image = image
                result.imageURL = decodedFilePath(info).map { URL(fileURLWithPath: $0) }
                images += 1
            }
            let local = decodedFilePath(info).map { FileManager.default.fileExists(atPath: $0) } ?? false
            result.needsDownload = !local && isImageReference(info) && !(decodedFileField(info, index: 1) ?? "").isEmpty
            return result
        }
    }
}

final class Reader {
    let root: String
    let checkBackend: Bool
    private var caches: [String: Cache] = [:]
    private var dismissed: [String: Set<String>] = [:]
    private var dismissalURL: URL { URL(fileURLWithPath: root).deletingLastPathComponent().appendingPathComponent("widget-dismissed.json") }
    init(root: String, checkBackend: Bool = true) {
        self.root = root
        self.checkBackend = checkBackend
        if let data = try? Data(contentsOf: dismissalURL), let stored = try? JSONDecoder().decode([String: Set<String>].self, from: data) {
            dismissed = stored
        }
    }

    // Returns exactly the entries this dismissal added, for Undo.
    @discardableResult
    func clear(_ chat: UnreadChat) throws -> Set<String> {
        var next = dismissed
        let added = Set(chat.messageIDs.map { chat.id + "\n" + $0 }).subtracting(next[chat.cachePath] ?? [])
        next[chat.cachePath, default: []].formUnion(added)
        try save(next)
        return added
    }

    func restore(cachePath: String, entries: Set<String>) throws {
        var next = dismissed
        next[cachePath]?.subtract(entries)
        if next[cachePath]?.isEmpty == true { next.removeValue(forKey: cachePath) }
        try save(next)
    }

    private func save(_ next: [String: Set<String>]) throws {
        try JSONEncoder().encode(next).write(to: dismissalURL, options: .atomic)
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: dismissalURL.path)
        dismissed = next
    }

    func preview(_ chat: UnreadChat) throws -> [PreviewMessage] {
        let cache = try Cache(path: chat.cachePath, service: chat.service)
        cache.dismissed = dismissed[chat.cachePath] ?? []
        return try cache.preview(chatID: chat.id)
    }

    private func favouriteChatIDs(profile: String) -> Set<String> {
        let path = URL(fileURLWithPath: root).deletingLastPathComponent()
            .appendingPathComponent("profiles").appendingPathComponent(profile)
            .appendingPathComponent("widget-favorites")
        guard let text = try? String(contentsOf: path, encoding: .utf8) else { return [] }
        return Set(text.split(whereSeparator: \.isNewline).map(String.init))
    }

    func snapshot() -> Snapshot {
        let offline = checkBackend && !WidgetReplyBridge.backendRunning(configRoot: URL(fileURLWithPath: root).deletingLastPathComponent().path)
        do {
            let profiles = try FileManager.default.contentsOfDirectory(atPath: root).filter {
                $0.hasPrefix("Telegram_") || $0.hasPrefix("WhatsAppMd_")
            }.sorted()
            guard !profiles.isEmpty else { throw CacheError(description: "No nchat caches found") }
            var chats: [UnreadChat] = []
            for profile in profiles {
                let path = root + "/" + profile + "/db.sqlite"
                if caches[path] == nil || caches[path]!.replaced() {
                    caches[path] = try Cache(path: path, service: profile.hasPrefix("Telegram_") ? "Telegram" : "WhatsApp")
                }
                caches[path]!.dismissed = dismissed[path] ?? []
                let favourites = favouriteChatIDs(profile: profile)
                chats += try caches[path]!.rows().map { row in
                    var chat = row
                    chat.isFavourite = favourites.contains(chat.id)
                    return chat
                }
            }
            let nativeWhatsAppPath = FileManager.default.homeDirectoryForCurrentUser.path +
                "/Library/Group Containers/group.net.whatsapp.WhatsApp.shared/ChatStorage.sqlite"
            let confirmedRead = whatsappChatsConfirmedRead(chats, databasePath: nativeWhatsAppPath)
            chats.removeAll { confirmedRead.contains($0.key) }
            return Snapshot(chats: chats.sorted {
                $0.latest != $1.latest ? $0.latest > $1.latest : ($0.name, $0.service, $0.id) < ($1.name, $1.service, $1.id)
            }, syncOffline: offline)
        } catch {
            // Never label an unreadable/busy database as 'all read'. Retry next poll.
            return Snapshot(error: String(describing: error), syncOffline: offline)
        }
    }
}

// First tooltip line: what the icon's colour means (see unreadStatusColours).
func colourLegend(_ state: Snapshot) -> String? {
    guard unreadStatusColours(state) != nil else { return nil }
    switch state.unreadServices {
    case ["WhatsApp"]: return "Green · unread messages from WhatsApp"
    case ["Telegram"]: return "Blue · unread messages from Telegram"
    default: return "Green and blue · unread messages from WhatsApp and Telegram"
    }
}

// Second tooltip line, present only when the icon carries a favourite star.
func favouriteLegend(_ state: Snapshot) -> String? {
    switch state.favouriteUnreadServices {
    case []: return nil
    case ["WhatsApp"]: return "Amber star · a favourite WhatsApp chat has unread messages"
    case ["Telegram"]: return "Amber star · a favourite Telegram chat has unread messages"
    default: return "Amber stars · favourite WhatsApp and Telegram chats have unread messages"
    }
}

func menuLines(_ snapshot: Snapshot) -> [String] {
    if snapshot.syncOffline { return ["nchat is not running — unread count may be out of date", "Start nchat to resume syncing."] }
    if let error = snapshot.error { return ["Cache unavailable — retrying", error] }
    if snapshot.chats.isEmpty { return ["No unread messages"] }
    let pinned = snapshot.chats.filter { $0.isFavourite == true } + snapshot.chats.filter { $0.isFavourite != true }
    return [colourLegend(snapshot), favouriteLegend(snapshot)].compactMap { $0 } + pinned.map {
        // Control characters in a chat name must not create fake menu rows.
        let name = $0.name.components(separatedBy: .controlCharacters).joined(separator: " ")
        let favourite = $0.isFavourite == true ? " · Favourite" : ""
        return "\($0.count) · \(name) — \($0.service)\(favourite)"
    }
}

// Softened status colours, chosen by a design panel on 27 Dec 2026: the system
// green read as neon and the system blue nearly vanished on a blue-tinted bar.
// Dark-appearance values are light enough to read on a translucent bar; the
// light-appearance values are darker so they hold on a pale bar.
func statusColour(dark: UInt32, light: UInt32) -> NSColor {
    func rgb(_ v: UInt32) -> NSColor {
        NSColor(srgbRed: CGFloat(v >> 16 & 0xff) / 255, green: CGFloat(v >> 8 & 0xff) / 255, blue: CGFloat(v & 0xff) / 255, alpha: 1)
    }
    let darkColour = rgb(dark), lightColour = rgb(light)
    return NSColor(name: nil) { $0.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua ? darkColour : lightColour }
}
let whatsAppStatusColour = statusColour(dark: 0x57C485, light: 0x1E8A4E)
let telegramStatusColour = statusColour(dark: 0x7CC4FF, light: 0x1F6FD1)
let favouriteStatusColour = statusColour(dark: 0xFFC857, light: 0xA65E00) // "Amber"; also the popover ★.

// Green means only WhatsApp, blue only Telegram, and both services show a
// green-and-blue double bubble. A favourite adds an amber star to its service's
// bubble (unreadStatusImage). No unreads, offline and errors keep the template icon.
func unreadStatusColours(_ state: Snapshot) -> [NSColor]? {
    let services = state.unreadServices
    if services.isEmpty { return nil }
    if services == ["WhatsApp"] { return [whatsAppStatusColour] }
    if services == ["Telegram"] { return [telegramStatusColour] }
    return [whatsAppStatusColour, telegramStatusColour]
}

func unreadStatusImage(_ state: Snapshot) -> NSImage? {
    let colours = unreadStatusColours(state)
    let symbol = state.syncOffline || state.error != nil ? "exclamationmark.bubble" :
        colours?.count == 2 ? "bubble.left.and.bubble.right.fill" :
        (state.total > 0 ? "bubble.left.fill" : "bubble.left")
    let services = state.unreadServices
    let favourites = state.favouriteUnreadServices
    let description = favourites == ["WhatsApp"] ? "Unread from a favourite WhatsApp chat" :
        favourites == ["Telegram"] ? "Unread from a favourite Telegram chat" :
        !favourites.isEmpty ? "Unread from favourite WhatsApp and Telegram chats" :
        services == ["WhatsApp"] ? "nchat unread WhatsApp messages" :
        services == ["Telegram"] ? "nchat unread Telegram messages" :
        services.isEmpty ? "nchat unread messages" : "nchat unread WhatsApp and Telegram messages"
    let image = NSImage(systemSymbolName: symbol, accessibilityDescription: description)
    if let colours = colours {
        let coloured = image?.withSymbolConfiguration(.init(paletteColors: colours))
        coloured?.isTemplate = false
        if let coloured = coloured, !favourites.isEmpty {
            let starred = favouriteStarred(coloured, stars: favouriteStarCorners(services: services, favourites: favourites))
            starred.accessibilityDescription = description
            return starred
        }
        if let coloured = coloured { return coloured }
    }
    image?.isTemplate = true
    return image
}

enum StarCorner: Equatable { case bottomTrailing, topLeading }

// In the double bubble the front (lower right) bubble is WhatsApp's and the back
// (upper left) one Telegram's, so each favourite's star sits on its own bubble.
func favouriteStarCorners(services: Set<String>, favourites: Set<String>) -> [StarCorner] {
    if services.count < 2 { return favourites.isEmpty ? [] : [.bottomTrailing] }
    return (favourites.contains("WhatsApp") ? [StarCorner.bottomTrailing] : []) +
        (favourites.contains("Telegram") ? [StarCorner.topLeading] : [])
}

// Draws amber stars over the coloured bubble, each cut out of the bubble behind
// it so it stays legible on any menu-bar background.
func favouriteStarred(_ bubble: NSImage, stars: [StarCorner]) -> NSImage {
    let star = NSImage(systemSymbolName: "star.fill", accessibilityDescription: nil)?
        .withSymbolConfiguration(NSImage.SymbolConfiguration(pointSize: 8, weight: .bold)
            .applying(.init(paletteColors: [favouriteStatusColour])))
    let side: CGFloat = 9, ring: CGFloat = 1.5, overhang: CGFloat = 3
    let size = NSSize(width: bubble.size.width + overhang * 2, height: bubble.size.height + overhang * 2)
    let image = NSImage(size: size, flipped: false) { _ in
        let body = NSRect(x: overhang, y: overhang, width: bubble.size.width, height: bubble.size.height)
        bubble.draw(in: body)
        for corner in stars {
            let rect = corner == .bottomTrailing ?
                NSRect(x: body.maxX - side + overhang, y: body.minY - overhang, width: side, height: side) :
                NSRect(x: body.minX - overhang, y: body.maxY - side + overhang, width: side, height: side)
            NSGraphicsContext.current?.compositingOperation = .destinationOut
            NSBezierPath(ovalIn: rect.insetBy(dx: -ring, dy: -ring)).fill()
            NSGraphicsContext.current?.compositingOperation = .sourceOver
            star?.draw(in: rect)
        }
        return true
    }
    image.isTemplate = false
    return image
}

final class FlippedView: NSView { override var isFlipped: Bool { true } }

func relativeAge(_ latest: Int64, now: Date = Date()) -> String {
    let age = max(0, Int(now.timeIntervalSince(messageDate(latest))))
    return age < 60 ? "now" : age < 3600 ? "\(age / 60)m" : age < 86400 ? "\(age / 3600)h" : "\(age / 86400)d"
}

final class ImageButton: NSButton {
    var imageURL: URL?
    var cacheRoot = ""
    override func resetCursorRects() {
        super.resetCursorRects()
        if isEnabled { addCursorRect(bounds, cursor: .pointingHand) }
    }
}

func imageOpenError(_ detail: String) {
    let alert = NSAlert()
    alert.messageText = "Couldn't open image in Preview"
    alert.informativeText = detail
    alert.runModal()
}

func openFullImageInPreview(_ url: URL) {
    guard let preview = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.apple.Preview") else {
        imageOpenError("macOS Preview could not be found.")
        return
    }
    // Open the original cache file, never the resized widget thumbnail.
    NSWorkspace.shared.open([url], withApplicationAt: preview, configuration: NSWorkspace.OpenConfiguration()) { _, error in
        if let error = error { DispatchQueue.main.async { imageOpenError(error.localizedDescription) } }
    }
}

// Results of sends, dismissals and read requests are spoken by VoiceOver;
// otherwise they would only change a label the user may not be focused on.
func announceToVoiceOver(_ text: String) {
    NSAccessibility.post(element: NSApplication.shared, notification: .announcementRequested,
                         userInfo: [.announcement: text, .priority: NSAccessibilityPriorityLevel.high.rawValue])
}

// Drafts live only in memory; quitting is the one action that loses them.
func confirmQuitLosingDrafts(_ count: Int) -> Bool {
    let alert = NSAlert()
    alert.messageText = "Quit nchat Unread?"
    alert.informativeText = count == 1 ? "You have an unsent draft. Drafts are kept only while the widget runs and will be lost." :
        "You have \(count) unsent drafts. Drafts are kept only while the widget runs and will be lost."
    alert.addButton(withTitle: "Cancel")
    alert.addButton(withTitle: "Quit")
    NSApplication.shared.activate(ignoringOtherApps: true)
    return alert.runModal() == .alertSecondButtonReturn
}

final class MessageCard: NSView {
    override func draw(_ dirtyRect: NSRect) {
        NSColor.labelColor.withAlphaComponent(0.05).setFill()
        NSBezierPath(roundedRect: bounds, xRadius: 8, yRadius: 8).fill()
    }
}

final class ChatActionButton: NSButton {
    var chat: UnreadChat?
}

struct DismissedChat {
    let id = UUID()
    let chat: UnreadChat
    let entries: Set<String>
    let expires: Date
    var restoring = false
    var error: String? = nil
}

final class UndoButton: NSButton {
    var dismissal: UUID?
}

// A follow-up can finish after the composer has already sent another draft.
struct WidgetAction {
    let id = UUID()
    var chat: UnreadChat
    let sendID: UUID?
}

struct ReadConfirmation {
    let id = UUID()
    var chat: UnreadChat
}

// Cancel owns Return unless the user is typing in the composer.
final class ConfirmButton: NSButton {
    var confirmationID: UUID?
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        if let text = window?.firstResponder as? NSTextView, text.isEditable { return false }
        return super.performKeyEquivalent(with: event)
    }
}

let markReadOfflineText = "Start nchat to mark messages as read"
let markReadAcceptedText = "Read request accepted · waiting for nchat to update"
let markReadUnknownText = "Read status not confirmed. Check the app before retrying."

func markReadPrompt(_ chat: UnreadChat) -> String {
    let count = chat.messageIDs.count
    return "Mark \(count) \(count == 1 ? "message" : "messages") in \(clean(chat.name)) on \(chat.service) as read? " +
        "This sends read receipts, even with receipts off in nchat."
}

enum SendMode { case send, sendAndDismiss, sendAndMarkRead }

enum AfterSend {
    case markRead(UnreadChat)
    case dismiss(UnreadChat)
    case note(String) // The follow-up was skipped; explain why after the send.
}

let composerHint = "⌘↩ Send · ⌥⌘↩ Send and dismiss · ⌃⌘↩ Send and mark read"

final class PollButton: NSButton {
    var chat: UnreadChat?
    var messageID = ""
    var optionIndex = -1
}

struct WidgetPollState {
    var token = UUID()
    var info: WidgetPollInfo?
    var selected: Set<Int> = []
    var touched = false
    var loading = false
    var voting = false
    var unconfirmed = false
    var notice = ""
    var canSubmit: Bool {
        guard let info = info, !loading, !voting, !unconfirmed,
              info.canVote, info.selectionKnown, info.maxChoices >= 0 else { return false }
        if selected.isEmpty { return info.canRetract && !info.selected.isEmpty }
        return selected != Set(info.selected) && selected.allSatisfy { info.options.indices.contains($0) } &&
            (info.maxChoices == 0 || selected.count <= info.maxChoices)
    }
}

final class ChatButton: NSButton {
    var chat: UnreadChat?
    var expandedHighlight = false { didSet { updateHighlight() } }
    private var hover = false
    private var tracking: NSTrackingArea?
    override func updateTrackingAreas() {
        if let tracking = tracking { removeTrackingArea(tracking) }
        let area = NSTrackingArea(rect: .zero, options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect], owner: self, userInfo: nil)
        tracking = area
        addTrackingArea(area)
        super.updateTrackingAreas()
    }
    override func mouseEntered(with event: NSEvent) { hover = true; updateHighlight() }
    override func mouseExited(with event: NSEvent) { hover = false; updateHighlight() }
    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        updateHighlight()
    }
    private func updateHighlight() {
        wantsLayer = true
        layer?.cornerRadius = 8
        effectiveAppearance.performAsCurrentDrawingAppearance {
            layer?.backgroundColor = (expandedHighlight ? NSColor.controlAccentColor.withAlphaComponent(0.12) :
                hover ? NSColor.labelColor.withAlphaComponent(0.07) : .clear).cgColor
        }
    }
    override var isFlipped: Bool { true }
    // Labels/icons are decorative; the entire row is one accessible button.
    override func hitTest(_ point: NSPoint) -> NSView? {
        super.hitTest(point) == nil ? nil : self
    }
}

class ReplyTextView: NSTextView {
    var onSubmit: ((SendMode) -> Void)?
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        let modifiers = event.modifierFlags.intersection([.command, .shift, .option, .control])
        if window?.firstResponder === self, event.type == .keyDown, modifiers == [.command] || modifiers == [.command, .shift] {
            // Handled here as well as in the Edit menu: a popover's text view
            // cannot rely on the hidden menu bar of an accessory app.
            switch (event.charactersIgnoringModifiers?.lowercased(), modifiers.contains(.shift)) {
            case ("a", false): selectAll(nil); return true
            case ("x", false): cut(nil); return true
            case ("v", false): paste(nil); return true
            case ("z", false): undoManager?.undo(); return true
            case ("z", true): undoManager?.redo(); return true
            default: break
            }
        }
        guard window?.firstResponder === self, event.type == .keyDown,
              event.keyCode == 36 || event.keyCode == 76,
              modifiers == [.command] || modifiers == [.command, .control] || modifiers == [.command, .option] else {
            return super.performKeyEquivalent(with: event)
        }
        if !event.isARepeat {
            onSubmit?(modifiers.contains(.control) ? .sendAndMarkRead : modifiers.contains(.option) ? .sendAndDismiss : .send)
        }
        return true
    }
}

final class UnreadPopoverController: NSViewController, NSTextViewDelegate {
    let scroll = NSScrollView()
    let document = FlippedView()
    let backButton = NSButton(title: "", target: nil, action: nil)
    let header = FlippedView()
    let heading = NSTextField(labelWithString: "Unread")
    let receiptNote = NSTextField(labelWithString: "Previewing sends no read receipts")
    let options = NSPopUpButton(frame: .zero, pullsDown: true)
    let closeButton = NSButton(title: "", target: nil, action: nil)
    let headerRule = NSBox()
    let composer = FlippedView()
    let replyTitle = NSTextField(labelWithString: "")
    let replyField = ReplyTextView()
    let replyScroll = NSScrollView()
    let sendButton = NSButton(title: "Send", target: nil, action: nil)
    let closeReplyButton = NSButton(title: "×", target: nil, action: nil)
    let replyStatus = NSTextField(wrappingLabelWithString: "")
    var replyChat: UnreadChat?
    var replyReference = ""
    var drafts: [String: String] = [:]
    var draftChats: [String: UnreadChat] = [:]
    var draftReferences: [String: String] = [:]
    var sending: Set<String> = []
    var latestSend: [String: UUID] = [:]
    var sendStatuses: [String: String] = [:]
    var unconfirmedTexts: [String: String] = [:]
    var afterSend: [String: AfterSend] = [:]
    var state = Snapshot() {
        didSet { pruneTransientState() }
    }
    var expanded: Set<String> = [] {
        didSet { validateConfirmation() }
    }
    var previews: [String: [PreviewMessage]] = [:]
    var errors: [String: String] = [:]
    var onToggle: ((UnreadChat) -> Void)?
    var onClose: (() -> Void)?
    var onCollapse: (() -> Void)?
    var onQuit: (() -> Void)?
    var onSend: ((UnreadChat, String, String) -> Void)?
    var onClear: ((WidgetAction) -> Void)?
    var onMarkRead: ((WidgetAction) -> Void)?
    var onLoadPoll: ((UnreadChat, String) -> Void)?
    var onVotePoll: ((UnreadChat, String, [Int]) -> Void)?
    var polls: [String: WidgetPollState] = [:]
    var markingRead: [String: WidgetAction] = [:]
    var dismissing: [String: WidgetAction] = [:]
    var actionErrors: [String: String] = [:]
    // Frozen when the confirmation opens; later arrivals never enlarge it.
    var confirmingRead: ReadConfirmation?
    var readStatuses: [String: (action: WidgetAction, text: String)] = [:]
    // Recent dismissals outlive the popover closing, but only for the Undo window.
    var dismissals: [DismissedChat] = []
    var undoWindow: TimeInterval = 10
    var onUndoDismiss: ((DismissedChat) -> Void)?
    private weak var cancelButton: ConfirmButton?
    private var confirmationFrame = NSRect.zero
    var onResize: ((NSSize) -> Void)?
    var onOpenImage: (URL) -> Void = openFullImageInPreview
    var onImageOpenError: (String) -> Void = imageOpenError
    var confirmQuitWithDrafts: (Int) -> Bool = confirmQuitLosingDrafts
    var onAnnounce: (String) -> Void = announceToVoiceOver
    var maxHeight: CGFloat = 760
    var width: CGFloat = 454
    var targetContentSize = NSSize(width: 454, height: 100)
    private var serviceIcons: [String: NSImage] = [:]
    // Age labels are refreshed in place so a timer never rebuilds the list,
    // which would disturb text selection or the composer.
    private(set) var ageLabels: [(field: NSTextField, latest: Int64)] = []

    override func loadView() {
        view = FlippedView(frame: NSRect(x: 0, y: 0, width: width, height: 100))
        scroll.frame = view.bounds
        scroll.drawsBackground = false
        scroll.hasVerticalScroller = true
        scroll.autohidesScrollers = true
        scroll.automaticallyAdjustsContentInsets = false
        scroll.documentView = document
        view.addSubview(scroll)
        view.addSubview(header)
        heading.font = .systemFont(ofSize: 13, weight: .semibold)
        header.addSubview(heading)
        receiptNote.font = .systemFont(ofSize: 10.5)
        receiptNote.textColor = .secondaryLabelColor
        receiptNote.lineBreakMode = .byTruncatingTail
        receiptNote.toolTip = "Opening chats here never marks them read. Only Mark as read and ⌃⌘↩ send receipts."
        receiptNote.alignment = .center
        options.isBordered = false
        options.addItem(withTitle: "")
        options.item(at: 0)?.image = NSImage(systemSymbolName: "ellipsis", accessibilityDescription: "Options")
        options.addItem(withTitle: "Quit nchat Unread")
        options.item(at: 1)?.target = self
        options.item(at: 1)?.action = #selector(quitApp)
        options.setAccessibilityLabel("Widget options")
        options.toolTip = "Widget options"
        header.addSubview(options)
        closeButton.image = NSImage(systemSymbolName: "xmark", accessibilityDescription: "Close")
        closeButton.isBordered = false
        closeButton.target = self
        closeButton.action = #selector(closePopover)
        closeButton.toolTip = "Close preview (Esc)"
        closeButton.setAccessibilityLabel("Close preview")
        header.addSubview(closeButton)
        headerRule.boxType = .separator
        header.addSubview(headerRule)
        backButton.bezelStyle = .rounded
        backButton.isBordered = false
        backButton.title = "All chats"
        backButton.imagePosition = .imageLeading
        backButton.image = NSImage(systemSymbolName: "chevron.left", accessibilityDescription: "All chats")
        backButton.toolTip = "Back to all chats"
        backButton.font = .systemFont(ofSize: 13, weight: .medium)
        backButton.target = self
        backButton.action = #selector(collapseAll)
        backButton.setAccessibilityLabel("All chats — collapse message previews")
        backButton.isHidden = true
        header.addSubview(backButton)
        composer.isHidden = true
        view.addSubview(composer)
        replyTitle.font = .systemFont(ofSize: 12, weight: .medium)
        replyTitle.lineBreakMode = .byTruncatingTail
        composer.addSubview(replyTitle)
        replyScroll.borderType = .bezelBorder
        replyScroll.hasVerticalScroller = true
        replyScroll.autohidesScrollers = true
        replyField.isRichText = false
        replyField.font = .systemFont(ofSize: 13)
        replyField.textColor = .textColor
        replyField.backgroundColor = .textBackgroundColor
        replyField.textContainerInset = NSSize(width: 6, height: 6)
        replyField.isHorizontallyResizable = false
        replyField.isVerticallyResizable = true
        replyField.autoresizingMask = [.width]
        replyField.textContainer?.widthTracksTextView = true
        replyField.delegate = self
        replyField.allowsUndo = true
        replyField.setAccessibilityLabel("Message text. Command Return sends; Option Command Return sends and dismisses; Control Command Return sends and marks as read.")
        replyField.onSubmit = { [weak self] mode in self?.submitReply(mode) }
        replyScroll.documentView = replyField
        composer.addSubview(replyScroll)
        sendButton.bezelStyle = .rounded
        sendButton.target = self
        sendButton.action = #selector(sendReply)
        sendButton.toolTip = "Send (⌘↩). Send and dismiss: ⌥⌘↩. Send and mark read: ⌃⌘↩."
        sendButton.setAccessibilityLabel("Send message")
        sendButton.setAccessibilityHelp("Command Return sends; Option Command Return sends and dismisses; Control Command Return sends and marks as read.")
        composer.addSubview(sendButton)
        replyStatus.font = .systemFont(ofSize: 11)
        replyStatus.textColor = .secondaryLabelColor
        replyStatus.maximumNumberOfLines = 3
        composer.addSubview(replyStatus)
        let cancel = closeReplyButton
        cancel.target = self
        cancel.action = #selector(closeComposer)
        cancel.isBordered = false
        cancel.frame = NSRect(x: width - 36, y: 5, width: 24, height: 24)
        cancel.toolTip = "Close and keep draft"
        cancel.setAccessibilityLabel("Close message and keep draft")
        composer.addSubview(cancel)
    }

    override func viewDidLayout() {
        super.viewDidLayout()
        layoutScroll()
    }

    private func layoutScroll() {
        let top: CGFloat = 46
        let bottom: CGFloat = replyChat == nil ? 0 : 158
        backButton.isHidden = expanded.isEmpty
        header.frame = NSRect(x: 0, y: 0, width: width, height: top)
        backButton.frame = NSRect(x: 10, y: 7, width: 88, height: 30)
        heading.frame = NSRect(x: expanded.isEmpty ? 18 : 110, y: 14, width: expanded.isEmpty ? width - 100 : width - 192, height: 20)
        heading.stringValue = state.syncOffline ? "Unread · offline" : (state.error == nil ? "Unread · \(state.total)" : "Unread · unavailable")
        options.frame = NSRect(x: width - 77, y: 7, width: 32, height: 30)
        closeButton.frame = NSRect(x: width - 40, y: 7, width: 30, height: 30)
        headerRule.frame = NSRect(x: 14, y: 45, width: width - 28, height: 1)
        scroll.frame = NSRect(x: 0, y: top, width: width, height: max(0, view.bounds.height - top - bottom))
        composer.isHidden = replyChat == nil
        composer.frame = NSRect(x: 0, y: view.bounds.height - bottom, width: width, height: bottom)
        replyTitle.frame = NSRect(x: 16, y: 10, width: width - 58, height: 18)
        closeReplyButton.frame = NSRect(x: width - 36, y: 5, width: 24, height: 24)
        replyScroll.frame = NSRect(x: 16, y: 36, width: width - 32, height: 65)
        replyField.setFrameSize(NSSize(width: replyScroll.contentSize.width, height: max(65, replyField.frame.height)))
        replyField.textContainer?.containerSize = NSSize(width: replyScroll.contentSize.width, height: .greatestFiniteMagnitude)
        replyStatus.frame = NSRect(x: 16, y: 109, width: width - 108, height: 45)
        sendButton.frame = NSRect(x: width - 88, y: 109, width: 72, height: 30)
        // Short lists must never retain a scrolled origin after the popover resizes.
        if document.frame.height <= scroll.contentView.bounds.height {
            scroll.contentView.scroll(to: .zero)
        }
    }

    override func cancelOperation(_ sender: Any?) {
        if confirmingRead != nil { confirmingRead = nil; rebuild() }
        else if replyChat != nil { closeComposer() }
        else if expanded.isEmpty { onClose?() } else { onCollapse?() }
    }

    func pollKey(_ chat: UnreadChat, _ messageID: String) -> String { chat.key + "\n" + messageID }

    @discardableResult
    func pollButton(_ title: String, chat: UnreadChat, messageID: String, x: CGFloat, y: CGFloat,
                    width: CGFloat, action: Selector, enabled: Bool = true) -> PollButton {
        let button = PollButton(title: title, target: self, action: action)
        button.chat = chat; button.messageID = messageID
        button.bezelStyle = .rounded
        button.font = .systemFont(ofSize: 12)
        button.frame = NSRect(x: x, y: y, width: width, height: 28)
        button.isEnabled = enabled
        button.setAccessibilityLabel(title)
        document.addSubview(button)
        return button
    }

    func drawPoll(_ chat: UnreadChat, messageID: String, y start: CGFloat) -> CGFloat {
        let state = polls[pollKey(chat, messageID)]
        var y = start
        guard let info = state?.info else {
            if let notice = state?.notice, !notice.isEmpty {
                y += label(notice, x: 60, y: y, width: width - 86, size: 11, secondary: true, lines: 0) + 5
            }
            pollButton(state?.loading == true ? "Loading poll…" : "Vote / results", chat: chat, messageID: messageID,
                       x: 60, y: y, width: 142, action: #selector(loadPoll(_:)), enabled: state?.loading != true)
            return y + 32
        }
        let stateValue = state!
        let editable = info.canVote && info.selectionKnown && info.maxChoices >= 0 &&
            !stateValue.loading && !stateValue.voting && !stateValue.unconfirmed
        for (index, title) in info.options.enumerated() {
            let button = pollButton(title, chat: chat, messageID: messageID, x: 60, y: y,
                                    width: width - 86, action: #selector(choosePollOption(_:)), enabled: editable)
            button.setButtonType(info.maxChoices == 1 ? .radio : .switch)
            button.alignment = .left
            button.cell?.wraps = true
            button.cell?.lineBreakMode = .byWordWrapping
            button.optionIndex = index
            button.state = stateValue.selected.contains(index) ? .on : .off
            let height = max(28, ceil((title as NSString).boundingRect(with: NSSize(width: width - 116, height: .greatestFiniteMagnitude),
                options: [.usesLineFragmentOrigin, .usesFontLeading], attributes: [.font: NSFont.systemFont(ofSize: 12)]).height) + 10)
            button.frame.size.height = height
            y += height + 3
        }
        if !info.summary.isEmpty {
            y += label(info.summary, x: 60, y: y + 3, width: width - 86, size: 11, secondary: true, lines: 0) + 8
        } else if !info.options.isEmpty {
            y += label("Results aren’t available yet.", x: 60, y: y + 3, width: width - 86, size: 11, secondary: true, lines: 0) + 8
        }
        if info.canVote && info.maxChoices > 1 {
            y += label("Choose up to \(info.maxChoices)", x: 60, y: y, width: width - 86, size: 11, secondary: true) + 5
        }
        if !stateValue.notice.isEmpty {
            y += label(stateValue.notice, x: 60, y: y, width: width - 86, size: 11, secondary: true, lines: 0) + 5
        } else if !info.note.isEmpty {
            y += label(info.note, x: 60, y: y, width: width - 86, size: 11, secondary: true, lines: 0) + 5
        }
        if info.canVote {
            let title = stateValue.voting ? "Submitting…" : stateValue.selected.isEmpty && !info.selected.isEmpty ?
                "Remove vote" : info.selected.isEmpty ? "Vote" : "Update vote"
            pollButton(title, chat: chat, messageID: messageID, x: 60, y: y, width: 110,
                       action: #selector(submitPollVote(_:)), enabled: stateValue.canSubmit)
            if !stateValue.selected.isEmpty {
                pollButton("Clear selection", chat: chat, messageID: messageID, x: 177, y: y, width: 125,
                           action: #selector(clearPollSelection(_:)), enabled: editable)
            }
            y += 31
        }
        pollButton(stateValue.loading ? "Refreshing…" : "Refresh results", chat: chat, messageID: messageID,
                   x: 60, y: y, width: 142, action: #selector(loadPoll(_:)),
                   enabled: !stateValue.loading && !stateValue.voting)
        return y + 32
    }

    @objc func loadPoll(_ sender: PollButton) {
        guard let chat = sender.chat else { return }
        let key = pollKey(chat, sender.messageID)
        var state = polls[key] ?? WidgetPollState()
        guard !state.loading && !state.voting else { return }
        state.loading = true; state.token = UUID(); state.notice = ""
        polls[key] = state
        rebuild()
        onLoadPoll?(chat, sender.messageID)
    }

    func completePollLoad(_ chat: UnreadChat, messageID: String, token: UUID, outcome: PollLoadOutcome) {
        let key = pollKey(chat, messageID)
        guard var state = polls[key], state.token == token else { return }
        state.loading = false
        switch outcome {
        case .loaded(let info):
            guard info.valid else { state.notice = "Invalid poll results. Refresh to retry."; polls[key] = state; rebuild(); return }
            if !state.touched || state.info?.options.count != info.options.count || state.unconfirmed {
                state.selected = Set(info.selected); state.touched = false
            }
            state.unconfirmed = false
            state.info = info
        case .failed(let error): state.notice = error
        }
        polls[key] = state
        rebuild()
    }

    @objc func choosePollOption(_ sender: PollButton) {
        guard let chat = sender.chat else { return }
        let key = pollKey(chat, sender.messageID)
        guard var state = polls[key], let info = state.info, info.canVote, info.selectionKnown,
              !state.voting, !state.loading, !state.unconfirmed, info.options.indices.contains(sender.optionIndex) else { return }
        if info.maxChoices == 1 { state.selected = [sender.optionIndex] }
        else if state.selected.contains(sender.optionIndex) { state.selected.remove(sender.optionIndex) }
        else if info.maxChoices == 0 || state.selected.count < info.maxChoices { state.selected.insert(sender.optionIndex) }
        state.touched = true
        polls[key] = state
        rebuild() // Selecting a choice never submits it.
    }

    @objc func clearPollSelection(_ sender: PollButton) {
        guard let chat = sender.chat else { return }
        let key = pollKey(chat, sender.messageID)
        guard var state = polls[key], !state.voting, !state.loading, !state.unconfirmed else { return }
        state.selected = []; state.touched = true; polls[key] = state; rebuild()
    }

    @objc func submitPollVote(_ sender: PollButton) {
        guard let chat = sender.chat else { return }
        let key = pollKey(chat, sender.messageID)
        guard var state = polls[key], state.canSubmit else { return }
        state.voting = true; state.notice = "Submitting vote…"
        polls[key] = state; rebuild()
        onVotePoll?(chat, sender.messageID, state.selected.sorted())
    }

    func completePollVote(_ chat: UnreadChat, messageID: String, outcome: ReplyOutcome) {
        let key = pollKey(chat, messageID)
        guard var state = polls[key] else { return }
        state.voting = false
        switch outcome {
        case .accepted: state.notice = "Vote submitted."; state.touched = false
        case .failed(let error): state.notice = error
        case .unknown: state.notice = "Vote not confirmed. Refresh results before voting again."; state.unconfirmed = true
        }
        polls[key] = state
        rebuild()
        if case .accepted = outcome {
            let button = PollButton(); button.chat = chat; button.messageID = messageID
            loadPoll(button)
        }
    }

    @objc func collapseAll() { onCollapse?() }
    @objc func closePopover() { onClose?() }

    func revealChat(_ chat: UnreadChat) {
        view.layoutSubtreeIfNeeded()
        guard let row = document.subviews.compactMap({ $0 as? ChatButton }).first(where: { $0.chat?.key == chat.key }) else { return }
        // Scroll only our message viewport, never the popover's ancestor clip view.
        let y = min(row.frame.minY, max(0, document.frame.height - scroll.contentView.bounds.height))
        scroll.contentView.scroll(to: NSPoint(x: 0, y: y))
        scroll.reflectScrolledClipView(scroll.contentView)
    }

    // Limit scrolling to the message viewport. For an oversized confirmation
    // keep its action buttons visible even with the composer open.
    private func revealFeedback(_ frame: NSRect) {
        view.layoutSubtreeIfNeeded()
        let clip = scroll.contentView
        let visible = clip.bounds
        guard !visible.contains(frame) else { return }
        let desired = frame.maxY > visible.maxY || frame.height > visible.height
            ? frame.maxY - visible.height : frame.minY
        clip.scroll(to: NSPoint(x: 0, y: max(0, min(desired, document.frame.height - visible.height))))
        scroll.reflectScrolledClipView(clip)
    }

    @discardableResult
    func label(_ text: String, x: CGFloat, y: CGFloat, width: CGFloat, size: CGFloat = 13,
               bold: Bool = false, secondary: Bool = false, lines: Int = 1,
               selectable: Bool = false, parent: NSView? = nil, alignment: NSTextAlignment = .natural) -> CGFloat {
        let field = NSTextField(wrappingLabelWithString: text)
        field.alignment = alignment
        field.font = .systemFont(ofSize: size, weight: bold ? .semibold : .regular)
        field.textColor = secondary ? .secondaryLabelColor : .labelColor
        field.isSelectable = selectable
        if selectable, let detector = messageLinkDetector {
            let paragraph = NSMutableParagraphStyle()
            paragraph.lineBreakMode = .byWordWrapping
            let linked = NSMutableAttributedString(string: text, attributes: [.font: field.font!,
                .foregroundColor: field.textColor!, .paragraphStyle: paragraph])
            for match in detector.matches(in: text, range: NSRange(text.startIndex..., in: text)) {
                guard let url = match.url, ["http", "https"].contains(url.scheme?.lowercased() ?? "") else { continue }
                linked.addAttributes([.link: url, .foregroundColor: NSColor.linkColor,
                                      .underlineStyle: NSUnderlineStyle.single.rawValue], range: match.range)
            }
            field.allowsEditingTextAttributes = true
            field.attributedStringValue = linked
        }
        field.maximumNumberOfLines = lines
        field.lineBreakMode = lines == 1 ? .byTruncatingTail : .byWordWrapping
        field.cell?.truncatesLastVisibleLine = lines > 0
        // Measure the same native wrapping layout that will actually be drawn.
        let height = max(size + 4, ceil(field.sizeThatFits(NSSize(width: width, height: .greatestFiniteMagnitude)).height))
        field.frame = NSRect(x: x, y: y, width: width, height: height)
        if lines > 0 { field.toolTip = text }
        (parent ?? document).addSubview(field)
        return height
    }

    func serviceIcon(_ service: String) -> NSImage? {
        if let icon = serviceIcons[service] { return icon }
        let id = service == "WhatsApp" ? "net.whatsapp.WhatsApp" : "ru.keepcoder.Telegram"
        let icon = NSWorkspace.shared.urlForApplication(withBundleIdentifier: id).map { NSWorkspace.shared.icon(forFile: $0.path) }
            ?? NSImage(systemSymbolName: service == "WhatsApp" ? "phone.bubble.fill" : "paperplane.fill", accessibilityDescription: service)
        serviceIcons[service] = icon
        return icon
    }

    func rebuild() {
        _ = view
        width = 454
        let offset = scroll.contentView.bounds.origin.y
        document.subviews.forEach { $0.removeFromSuperview() }
        ageLabels.removeAll()
        var y: CGFloat = 8
        if state.syncOffline {
            y += label("nchat is not running", x: 20, y: y + 16, width: width - 40, size: 14, bold: true) + 28
            y += label("Start nchat to sync. Cached messages below may be out of date.", x: 20, y: y, width: width - 40, size: 12, secondary: true) + 20
        } else if state.error != nil || state.chats.isEmpty {
            y += label(state.error == nil ? "You're all caught up" : "Couldn't load messages", x: 20, y: y + 16, width: width - 40, size: 14, bold: true) + 28
            y += label(state.error == nil ? "New messages will appear here." : "Retrying the local cache…", x: 20, y: y, width: width - 40, size: 12, secondary: true) + 20
        }
        for dismissal in dismissals where dismissal.expires > Date() {
            y = drawDismissal(dismissal, y: y)
        }
        // Favourites are pinned in their own group; newest first within each.
        let favourites = state.chats.filter { $0.isFavourite == true }
        let ordered = favourites + state.chats.filter { $0.isFavourite != true }
        var showReceiptNote = state.error == nil && state.total > 0
        for (index, chat) in ordered.enumerated() {
            if !favourites.isEmpty && (index == 0 || index == favourites.count) {
                y += label(index == 0 ? "★ Favourites" : "Other chats", x: 20, y: y + 6, width: width - 40,
                           size: 11, bold: true, secondary: true) + 10
            }
            let isFavourite = chat.isFavourite == true
            let button = ChatButton(frame: NSRect(x: 8, y: y, width: width - 16, height: 62))
            button.title = ""
            button.isBordered = false
            button.chat = chat
            button.target = self
            button.action = #selector(toggle(_:))
            let isExpanded = expanded.contains(chat.key)
            button.expandedHighlight = isExpanded
            button.setAccessibilityLabel("\(clean(chat.name)), \(isFavourite ? "Favourite, " : "")\(chat.count) unread messages, \(chat.service), \(isExpanded ? "expanded" : "collapsed")")
            button.toolTip = "\(isExpanded ? "Collapse" : "Expand") unread messages"
            let icon = NSImageView(frame: NSRect(x: 10, y: 17, width: 28, height: 28))
            icon.image = serviceIcon(chat.service)
            icon.imageScaling = .scaleProportionallyUpOrDown
            button.addSubview(icon)
            let nameFont = NSFont.systemFont(ofSize: 14, weight: .semibold)
            let nameWidth = isFavourite ? min(width - 175, ceil((clean(chat.name) as NSString).size(withAttributes: [.font: nameFont]).width) + 4) : width - 155
            label(clean(chat.name), x: 50, y: 11, width: nameWidth, size: 14, bold: true, parent: button)
            if isFavourite {
                let star = NSImageView(frame: NSRect(x: 50 + nameWidth + 3, y: 14, width: 13, height: 13))
                star.image = NSImage(systemSymbolName: "star.fill", accessibilityDescription: nil)
                star.contentTintColor = favouriteStatusColour // The amber menu-bar colour.
                button.addSubview(star)
            }
            label("\(chat.count) unread · \(chat.service)", x: 50, y: 32, width: width - 135, size: 12, secondary: true, parent: button)
            label(relativeAge(chat.latest), x: width - 98, y: 28, width: 45, size: 12, secondary: true, parent: button)
            if let age = button.subviews.last as? NSTextField { ageLabels.append((age, chat.latest)) }
            let chevron = NSImageView(frame: NSRect(x: width - 49, y: 26, width: 13, height: 13))
            chevron.image = NSImage(systemSymbolName: isExpanded ? "chevron.down" : "chevron.right", accessibilityDescription: nil)
            chevron.contentTintColor = .secondaryLabelColor
            button.addSubview(chevron)
            document.addSubview(button)
            y += 66
            // Rows offer only the receipt-free Dismiss; marking read needs an
            // expanded chat and an explicit confirmation.
            let dismiss = ChatActionButton(title: "Dismiss", target: self, action: #selector(clearChat(_:)))
            dismiss.chat = chat
            dismiss.bezelStyle = .rounded
            dismiss.font = .systemFont(ofSize: 11)
            dismiss.frame = NSRect(x: 58, y: y, width: 76, height: 24)
            dismiss.isEnabled = markingRead[chat.key] == nil && dismissing[chat.key] == nil
            dismiss.toolTip = "Hide these notifications from the widget. Messages stay unread in the app."
            dismiss.setAccessibilityLabel("Dismiss: \(clean(chat.name))")
            document.addSubview(dismiss)
            y += 30
            if let error = actionErrors[chat.key] {
                y += label(error, x: 60, y: y, width: width - 85, size: 11, secondary: true, lines: 3) + 8
            }
            if !isExpanded, let status = readStatus(chat) {
                y += label(status, x: 60, y: y, width: width - 85, size: 11, secondary: true, lines: 3) + 8
            }
            if isExpanded {
                if let messages = previews[chat.key] {
                    if messages.isEmpty {
                        y += label("No unread messages remain in the cache.", x: 60, y: y + 6, width: width - 85, secondary: true, lines: 2) + 18
                    }
                    if chat.count > 200 {
                        y += label("Latest 200 of \(chat.count) unread messages", x: 60, y: y + 6, width: width - 85, secondary: true) + 14
                    }
                    let date = DateFormatter()
                    date.dateFormat = "HH:mm"
                    for message in messages {
                        let cardTop = y + 6
                        y += 12
                        label(clean(message.sender), x: 60, y: y, width: width - 143, size: 12, bold: true)
                        label(date.string(from: messageDate(message.time)), x: width - 68, y: y, width: 48, size: 11, secondary: true)
                        y += 22
                        let isPoll = message.text.hasPrefix("[Poll] ") && !message.id.isEmpty && !message.isViewOnce
                        let text = isPoll ? "Poll · " + String(message.text.dropFirst(7)).components(separatedBy: "\n• ")[0] : message.text
                        if !text.isEmpty {
                            y += label(text, x: 60, y: y, width: width - 86,
                                       lines: 0, selectable: true) + 5
                        }
                        if isPoll { y = drawPoll(chat, messageID: message.id, y: y) }
                        if !message.isViewOnce, let image = message.image {
                            let scale = min((width - 86) / image.size.width, 200 / image.size.height, 1)
                            let size = NSSize(width: image.size.width * scale, height: image.size.height * scale)
                            let photo = ImageButton(frame: NSRect(origin: NSPoint(x: 60, y: y + 3), size: size))
                            photo.title = ""
                            photo.isBordered = false
                            photo.imagePosition = .imageOnly
                            photo.imageURL = message.imageURL
                            photo.cacheRoot = URL(fileURLWithPath: chat.cachePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().path
                            photo.isEnabled = message.imageURL != nil
                            photo.target = self
                            photo.action = #selector(openImage(_:))
                            photo.image = image
                            photo.imageScaling = .scaleProportionallyUpOrDown
                            photo.wantsLayer = true
                            photo.layer?.cornerRadius = 6
                            photo.layer?.masksToBounds = true
                            photo.toolTip = "Open full image in Preview"
                            photo.setAccessibilityLabel("Open full image in Preview")
                            document.addSubview(photo)
                            y += size.height + 9
                        } else if message.attachment || message.isViewOnce {
                            let status = message.isViewOnce ? "Hidden · Ctrl+V in nchat to view" :
                                (message.attachmentStatus ?? "Attachment · preview not cached or unsupported")
                            y += label(status, x: 60, y: y, width: width - 86, size: 12, secondary: true, lines: 2) + 5
                        }
                        y += 12
                        let card = MessageCard(frame: NSRect(x: 46, y: cardTop, width: width - 62, height: y - cardTop - 3))
                        document.addSubview(card, positioned: .below, relativeTo: nil)
                    }
                } else {
                    showReceiptNote = false
                    y += label(errors[chat.key] ?? "Loading unread messages…", x: 60, y: y + 8, width: width - 85, secondary: true, lines: 2) + 24
                }
                var actionsHeight: CGFloat = 0
                if let reference = previews[chat.key]?.last, !reference.id.isEmpty {
                    let reply = ChatButton(frame: NSRect(x: 54, y: y + 3, width: 96, height: 28))
                    reply.title = "Message…"
                    reply.bezelStyle = .rounded
                    reply.isBordered = true
                    reply.alignment = .left
                    reply.font = .systemFont(ofSize: 12)
                    reply.chat = chat
                    reply.target = self
                    reply.action = #selector(beginReply(_:))
                    reply.setAccessibilityLabel("Message \(clean(chat.name)) on \(chat.service)")
                    reply.toolTip = "Write a new message to this chat (not a quoted reply)"
                    document.addSubview(reply)
                    actionsHeight = 38
                }
                if previews[chat.key] != nil, !chat.messageIDs.isEmpty {
                    y = drawMarkRead(chat, y: y, actionsHeight: &actionsHeight)
                } else { y += actionsHeight }
            }
            y += 6
        }
        for chat in draftChats.values.sorted(by: { $0.name < $1.name }) where
            !state.chats.contains(where: { $0.key == chat.key }) && !(drafts[chat.key] ?? "").isEmpty && replyChat?.key != chat.key {
            let resume = ChatButton(frame: NSRect(x: 16, y: y + 4, width: width - 32, height: 28))
            resume.title = "Resume draft to \(clean(chat.name)) · \(chat.service)"
            resume.bezelStyle = .rounded
            resume.isBordered = true
            resume.font = .systemFont(ofSize: 12)
            resume.alignment = .left
            resume.lineBreakMode = .byTruncatingTail
            resume.sizeToFit()
            resume.frame = NSRect(x: 16, y: y + 4, width: min(width - 32, resume.frame.width + 16), height: 28)
            resume.toolTip = resume.title
            resume.setAccessibilityLabel(resume.title)
            resume.chat = chat
            resume.target = self
            resume.action = #selector(beginReply(_:))
            document.addSubview(resume)
            y += 38
        }
        if showReceiptNote {
            receiptNote.frame = NSRect(x: 16, y: y, width: width - 32, height: 15)
            document.addSubview(receiptNote)
            y = receiptNote.frame.maxY
        }
        y += 8
        document.frame = NSRect(x: 0, y: 0, width: width, height: y)
        let bottom: CGFloat = replyChat == nil ? 0 : 158
        let size = NSSize(width: 454, height: min(maxHeight, y + bottom + 46))
        // Do not publish the final size via preferredContentSize: AppKit can
        // apply that separately and bypass the intermediate animation frames.
        targetContentSize = size
        // A hosted popover must resize its window before its content view.
        // Pre-sizing the view makes NSPopover treat contentSize as unchanged,
        // leaving the old small window clipping the expanded content.
        if let resize = onResize { resize(size) }
        else { view.setFrameSize(size) }
        layoutScroll()
        scroll.contentView.scroll(to: NSPoint(x: 0, y: min(offset, max(0, y - scroll.contentView.bounds.height))))
        scroll.reflectScrolledClipView(scroll.contentView)
        updateComposer()
    }

    func drawDismissal(_ dismissal: DismissedChat, y start: CGFloat) -> CGFloat {
        let top = start + 4
        let text = dismissal.error ?? "Dismissed \(clean(dismissal.chat.name))"
        let height = max(34, label(text, x: 22, y: top + 9, width: width - 128, size: 12, secondary: true, lines: 2) + 16)
        let undo = UndoButton(title: dismissal.restoring ? "Undoing…" : "Undo", target: self, action: #selector(undoDismiss(_:)))
        undo.dismissal = dismissal.id
        undo.bezelStyle = .rounded
        undo.font = .systemFont(ofSize: 12)
        undo.frame = NSRect(x: width - 98, y: top + (height - 26) / 2, width: 78, height: 26)
        undo.isEnabled = !dismissal.restoring
        undo.toolTip = "Show these notifications in the widget again"
        undo.setAccessibilityLabel("Undo dismissing \(clean(dismissal.chat.name))")
        document.addSubview(undo)
        let card = MessageCard(frame: NSRect(x: 8, y: top, width: width - 16, height: height))
        document.addSubview(card, positioned: .below, relativeTo: nil)
        return top + height + 6
    }

    private func reportFollowUp(_ chat: UnreadChat, sendID: UUID, detail: String) {
        guard latestSend[chat.key] == sendID else { return }
        let message = "Submitted to \(chat.service). \(detail)"
        sendStatuses[chat.key] = message
        updateComposer()
        onAnnounce(message)
    }

    func requestDismiss(_ frozen: UnreadChat, sendID: UUID? = nil) {
        let key = frozen.key
        let refusal: String?
        if markingRead[key] != nil { refusal = "A read request is already in progress." }
        else if dismissing[key] != nil { refusal = "A dismissal is already in progress." }
        else if onClear == nil { refusal = "Dismissal is unavailable." }
        else { refusal = nil }
        guard refusal == nil, let target = state.eligible(frozen) else {
            dismissFailed(frozen, error: refusal ?? "No selected messages remain in the widget.", sendID: sendID)
            return
        }
        if confirmingRead?.chat.key == key { confirmingRead = nil }
        let action = WidgetAction(chat: target, sendID: sendID)
        dismissing[key] = action
        actionErrors[key] = nil
        rebuild()
        onClear?(action)
    }

    func completeDismiss(_ action: WidgetAction, entries: Set<String> = [], error: String? = nil) {
        let chat = action.chat
        guard dismissing[chat.key]?.id == action.id else { return }
        dismissing[chat.key] = nil
        guard error == nil, !entries.isEmpty else {
            dismissFailed(chat, error: error ?? "No selected messages remain in the widget.", sendID: action.sendID)
            return
        }
        didDismiss(chat, entries: entries, sendID: action.sendID)
    }

    func didDismiss(_ chat: UnreadChat, entries: Set<String>, sendID: UUID? = nil, now: Date = Date()) {
        actionErrors[chat.key] = nil
        guard !entries.isEmpty else { rebuild(); return }
        if let sendID = sendID {
            reportFollowUp(chat, sendID: sendID, detail: "Dismissed from the widget.")
        } else {
            onAnnounce("Dismissed \(clean(chat.name)). Undo is available for 10 seconds.")
        }
        // Each Undo covers only the IDs newly persisted by this action.
        dismissals.insert(DismissedChat(chat: chat, entries: entries, expires: now.addingTimeInterval(undoWindow)), at: 0)
        rebuild()
        if let undo = document.subviews.compactMap({ $0 as? UndoButton }).first(where: { $0.dismissal == dismissals.first?.id }) {
            revealFeedback(undo.frame.insetBy(dx: 0, dy: -5))
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + undoWindow + 0.1) { [weak self] in self?.pruneDismissals() }
    }

    func dismissFailed(_ chat: UnreadChat, error: String, sendID: UUID? = nil) {
        if let sendID = sendID {
            reportFollowUp(chat, sendID: sendID, detail: "Not dismissed: \(error)")
        } else {
            actionErrors[chat.key] = error
            onAnnounce("\(clean(chat.name)): \(error)")
        }
        rebuild()
    }

    func pruneDismissals(now: Date = Date()) {
        let before = dismissals.count
        dismissals.removeAll { $0.expires <= now && !$0.restoring }
        if dismissals.count != before { rebuild() }
    }

    @objc func undoDismiss(_ sender: UndoButton) {
        guard let index = dismissals.firstIndex(where: { $0.id == sender.dismissal }),
              !dismissals[index].restoring, dismissals[index].expires > Date() else { return }
        dismissals[index].restoring = true
        dismissals[index].error = nil
        rebuild()
        onUndoDismiss?(dismissals[index])
    }

    func completeUndo(_ id: UUID, error: String?) {
        guard let index = dismissals.firstIndex(where: { $0.id == id }) else { return }
        let name = clean(dismissals[index].chat.name)
        if let error = error {
            dismissals[index].restoring = false
            dismissals[index].error = error
            onAnnounce(error)
        } else {
            dismissals.remove(at: index)
            onAnnounce("Restored \(name) to the widget.")
        }
        rebuild()
    }

    func refreshAges(now: Date = Date()) {
        for entry in ageLabels where entry.field.superview != nil {
            let text = relativeAge(entry.latest, now: now)
            if entry.field.stringValue != text { entry.field.stringValue = text }
        }
    }

    func readStatus(_ chat: UnreadChat) -> String? {
        readStatuses[chat.key]?.text
    }

    // Bottom of an expanded chat: "Mark N as read…" sits opposite Message…,
    // with its offline reason, outcome and inline confirmation beneath.
    func drawMarkRead(_ chat: UnreadChat, y start: CGFloat, actionsHeight: inout CGFloat) -> CGFloat {
        var y = start
        let busy = markingRead[chat.key] != nil
        let count = chat.messageIDs.count
        let mark = ChatActionButton(title: busy ? "Marking as read…" : "Mark \(count) as read…", target: self, action: #selector(beginMarkRead(_:)))
        mark.chat = chat
        mark.bezelStyle = .rounded
        mark.font = .systemFont(ofSize: 12)
        mark.sizeToFit()
        let markWidth = max(120, mark.frame.width + 12)
        mark.frame = NSRect(x: width - 16 - markWidth, y: y + 3, width: markWidth, height: 28)
        mark.isEnabled = canBeginRead(chat.key) && !state.syncOffline
        mark.toolTip = state.syncOffline ? markReadOfflineText :
            "Mark these messages as read in \(chat.service). Sends read receipts; asks first."
        mark.setAccessibilityLabel("Mark \(count) \(count == 1 ? "message" : "messages") in \(clean(chat.name)) as read. Asks for confirmation.")
        document.addSubview(mark)
        actionsHeight = max(actionsHeight, 38)
        y += actionsHeight
        if state.syncOffline {
            y += label(markReadOfflineText, x: 60, y: y - 4, width: width - 76, size: 11, secondary: true, alignment: .right) + 6
        }
        if let status = readStatus(chat) {
            y += label(status, x: 60, y: y, width: width - 76, size: 11, secondary: true, lines: 3, alignment: .right) + 8
        }
        guard let confirmation = confirmingRead, confirmation.chat.key == chat.key else { return y }
        let frozen = confirmation.chat
        let top = y + 2
        y += 12
        y += label(markReadPrompt(frozen), x: 60, y: y, width: width - 86, size: 12, lines: 0) + 4
        if frozen.service == "Telegram" {
            y += label("Telegram may also mark older messages read.", x: 60, y: y, width: width - 86, size: 11, secondary: true, lines: 0) + 4
        }
        if frozen.messageIDs.count > WidgetReplyBridge.markReadBatchSize {
            y += label("Sent in batches of 100.", x: 60, y: y, width: width - 86, size: 11, secondary: true, lines: 0) + 4
        }
        y += 6
        let cancel = ConfirmButton(title: "Cancel", target: self, action: #selector(cancelMarkRead(_:)))
        let confirm = ConfirmButton(title: "Mark as read", target: self, action: #selector(confirmMarkRead(_:)))
        for (button, x, buttonWidth) in [(confirm, width - 230, CGFloat(118)), (cancel, width - 106, CGFloat(84))] {
            button.confirmationID = confirmation.id
            button.bezelStyle = .rounded
            button.font = .systemFont(ofSize: 12)
            button.frame = NSRect(x: x, y: y, width: buttonWidth, height: 28)
            document.addSubview(button)
        }
        cancel.keyEquivalent = "\r"
        cancel.toolTip = "Keep messages unread (Esc)"
        cancel.setAccessibilityLabel("Cancel, keep \(clean(frozen.name)) unread")
        confirm.toolTip = "Send read receipts for these \(frozen.messageIDs.count) messages"
        confirm.setAccessibilityLabel("Mark as read and send read receipts")
        y += 40
        let card = MessageCard(frame: NSRect(x: 46, y: top, width: width - 62, height: y - top - 4))
        document.addSubview(card, positioned: .below, relativeTo: nil)
        cancelButton = cancel
        confirmationFrame = card.frame
        return y
    }

    @objc func clearChat(_ sender: ChatActionButton) {
        if let chat = sender.chat { requestDismiss(chat) }
    }
    private func canBeginRead(_ key: String) -> Bool {
        if case .markRead? = afterSend[key] { return false }
        return expanded.contains(key) && markingRead[key] == nil && dismissing[key] == nil && confirmingRead?.chat.key != key
    }

    private func validateConfirmation() {
        guard let confirmation = confirmingRead else { return }
        let key = confirmation.chat.key
        guard expanded.contains(key), !state.syncOffline, let eligible = state.eligible(confirmation.chat) else {
            confirmingRead = nil
            return
        }
        confirmingRead?.chat = eligible
    }

    @objc func beginMarkRead(_ sender: ChatActionButton) {
        guard let key = sender.chat?.key, let current = state.chats.first(where: { $0.key == key }),
              canBeginRead(key), !current.messageIDs.isEmpty else { return }
        if state.syncOffline {
            onAnnounce(markReadOfflineText)
            rebuild()
            return
        }
        confirmingRead = ReadConfirmation(chat: current)
        rebuild()
        if let cancel = cancelButton {
            view.window?.makeFirstResponder(cancel)
            revealFeedback(confirmationFrame)
        }
    }

    @objc func cancelMarkRead(_ sender: ConfirmButton) {
        guard let active = confirmingRead, sender.confirmationID == active.id else { return }
        confirmingRead = nil
        rebuild()
    }

    @objc func confirmMarkRead(_ sender: ConfirmButton) {
        guard let active = confirmingRead, sender.confirmationID == active.id else { return }
        confirmingRead = nil
        guard canBeginRead(active.chat.key), !state.syncOffline, let target = state.eligible(active.chat) else {
            rebuild()
            return
        }
        requestMarkRead(target)
    }

    func requestMarkRead(_ frozen: UnreadChat, sendID: UUID? = nil) {
        let key = frozen.key
        if confirmingRead?.chat.key == key { confirmingRead = nil }
        let refusal: String?
        if markingRead[key] != nil { refusal = "A read request is already in progress." }
        else if dismissing[key] != nil { refusal = "A dismissal is already in progress." }
        else if state.syncOffline { refusal = markReadOfflineText }
        else if onMarkRead == nil { refusal = "Read requests are unavailable." }
        else { refusal = nil }
        guard refusal == nil, let target = state.eligible(frozen) else {
            let detail = refusal ?? "No selected messages remain in the widget."
            if let sendID = sendID { reportFollowUp(frozen, sendID: sendID, detail: "Read skipped. \(detail)") }
            else if markingRead[key] == nil { onAnnounce(detail) }
            rebuild()
            return
        }
        if let previous = readStatuses.removeValue(forKey: key) { retireReadFeedback(previous.action) }
        let action = WidgetAction(chat: target, sendID: sendID)
        markingRead[key] = action
        rebuild()
        onMarkRead?(action)
    }

    func completeMarkRead(_ action: WidgetAction, outcome: ReplyOutcome) {
        let chat = action.chat
        guard let pending = markingRead[chat.key], pending.id == action.id else { return }
        markingRead[chat.key] = nil
        let detail: String
        switch outcome {
        case .accepted: detail = markReadAcceptedText
        case .failed(let error): detail = error
        case .unknown: detail = markReadUnknownText
        }
        readStatuses[chat.key] = (pending, detail)
        if let sendID = action.sendID {
            reportFollowUp(chat, sendID: sendID, detail: detail == markReadAcceptedText ? detail + "." : detail)
        } else { onAnnounce("\(clean(chat.name)): \(detail)") }
        rebuild()
    }

    private func retireReadFeedback(_ action: WidgetAction) {
        if let id = action.sendID, latestSend[action.chat.key] == id {
            sendStatuses[action.chat.key] = "Submitted to \(action.chat.service)."
        }
    }

    // Once an ID disappears, a later refresh (including Undo) cannot re-add
    // it to a pending operation. Retire stale feedback in both UI locations.
    private func pruneTransientState() {
        validateConfirmation()
        let keys = Set(state.chats.map(\.key))
        actionErrors = actionErrors.filter { keys.contains($0.key) }
        for (key, next) in afterSend {
            switch next {
            case .markRead(let frozen):
                afterSend[key] = state.eligible(frozen).map(AfterSend.markRead)
                    ?? .note("Read skipped. No selected messages remain in the widget.")
            case .dismiss(let frozen):
                afterSend[key] = state.eligible(frozen).map(AfterSend.dismiss)
                    ?? .note("Nothing dismissed. No selected messages remain in the widget.")
            case .note: break
            }
        }
        func retainListed(_ action: WidgetAction) -> WidgetAction? {
            guard let remaining = state.eligible(action.chat) else {
                retireReadFeedback(action)
                return nil
            }
            var updated = action
            updated.chat = remaining
            return updated
        }
        markingRead = markingRead.compactMapValues(retainListed)
        readStatuses = readStatuses.compactMapValues { feedback in
            retainListed(feedback.action).map { ($0, feedback.text) }
        }
    }

    @objc func toggle(_ sender: ChatButton) {
        if let chat = sender.chat { onToggle?(chat) }
    }
    @objc func openImage(_ sender: ImageButton) {
        // Recheck at click time in case the cache was cleared or the file replaced.
        guard let original = sender.imageURL,
              let url = cachedImageURL(original, cacheRoot: sender.cacheRoot) else {
            onImageOpenError("The cached image is no longer available. Close and reopen this chat's preview to reload it.")
            return
        }
        onOpenImage(url)
    }
    @objc func quitApp() {
        let count = unsentDraftCount
        if count > 0 && !confirmQuitWithDrafts(count) { return }
        onQuit?()
    }

    @objc func beginReply(_ sender: ChatButton) {
        guard let chat = sender.chat, let reference = previews[chat.key]?.last?.id ?? draftReferences[chat.key], !reference.isEmpty else { return }
        saveDraft()
        replyChat = chat
        replyReference = reference
        setReplyText(drafts[chat.key] ?? "")
        rebuild()
        view.window?.makeFirstResponder(replyField)
    }

    // Programmatic replacements start a fresh undo history, so ⌘Z cannot
    // replay another chat's typing into this draft.
    func setReplyText(_ text: String) {
        replyField.string = text
        replyField.undoManager?.removeAllActions()
    }

    var unsentDraftCount: Int {
        saveDraft()
        return drafts.values.filter { !$0.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty }.count
    }

    func saveDraft() {
        if let chat = replyChat {
            drafts[chat.key] = replyField.string
            draftChats[chat.key] = chat
            draftReferences[chat.key] = replyReference
        }
    }

    func textDidChange(_ notification: Notification) { saveDraft(); updateComposer() }

    func updateComposer() {
        guard let chat = replyChat else { return }
        replyTitle.stringValue = "Message \(clean(chat.name)) · \(chat.service)"
        replyTitle.toolTip = replyTitle.stringValue
        let text = replyField.string
        let busy = sending.contains(chat.key)
        sendButton.title = busy ? "Sending…" : "Send"
        sendButton.isEnabled = !busy && !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty &&
            text.utf16.count <= 4000 && unconfirmedTexts[chat.key] != text
        replyStatus.stringValue = text.utf16.count > 4000 ? "Message is too long (maximum 4,000 characters)." :
            (sendStatuses[chat.key] ?? composerHint)
        replyStatus.toolTip = replyStatus.stringValue
    }

    @objc func closeComposer() {
        saveDraft()
        replyChat = nil
        rebuild()
    }

    @objc func sendReply() {
        submitReply(.send)
    }

    func submitReply(_ mode: SendMode) {
        guard let chat = replyChat, sendButton.isEnabled else { return }
        saveDraft()
        afterSend.removeValue(forKey: chat.key)
        // The composer can outlive multiple unread-list refreshes. Capture
        // the visible notification snapshot now, not when the composer was
        // opened or after a delayed send acknowledgement (which could cover
        // new arrivals). A resumed draft whose chat is no longer listed has
        // nothing current to mark or dismiss: send only.
        let current = state.chats.first { $0.key == chat.key }
        switch (mode, current) {
        case (.send, _): break
        case (.sendAndMarkRead, nil): afterSend[chat.key] = .note("Not marked as read: this chat is no longer in the unread list.")
        case (.sendAndDismiss, nil): afterSend[chat.key] = .note("Nothing dismissed: this chat is no longer in the unread list.")
        case (.sendAndMarkRead, _?) where markingRead[chat.key] != nil:
            afterSend[chat.key] = .note("Read skipped. A read request is already in progress.")
        case (.sendAndMarkRead, let target?):
            afterSend[chat.key] = .markRead(target)
            if confirmingRead?.chat.key == chat.key { confirmingRead = nil }
            rebuild()
        case (.sendAndDismiss, let target?): afterSend[chat.key] = .dismiss(target)
        }
        latestSend[chat.key] = UUID()
        sending.insert(chat.key)
        sendStatuses[chat.key] = "Submitting message…"
        updateComposer()
        onSend?(chat, replyReference, replyField.string)
    }

    func completeReply(_ chat: UnreadChat, sendID: UUID, text: String, outcome: ReplyOutcome) {
        guard latestSend[chat.key] == sendID, sending.remove(chat.key) != nil else { return }
        let next = afterSend.removeValue(forKey: chat.key)
        if case .markRead? = next { rebuild() }
        let followUpSuffix: String
        switch next {
        case .markRead?: followUpSuffix = " Nothing was marked as read."
        case .dismiss?: followUpSuffix = " Nothing was dismissed."
        default: followUpSuffix = ""
        }
        var readTarget: UnreadChat?, dismissTarget: UnreadChat?
        switch outcome {
        case .accepted:
            sendStatuses[chat.key] = "Submitted to \(chat.service)."
            if drafts[chat.key] == text { drafts[chat.key] = "" }
            if replyChat?.key == chat.key && replyField.string == text { setReplyText("") }
            switch next {
            case .markRead(let target)?:
                sendStatuses[chat.key] = "Submitted to \(chat.service). Marking as read…"
                readTarget = target
            case .dismiss(let target)?:
                sendStatuses[chat.key] = "Submitted to \(chat.service). Dismissing…"
                dismissTarget = target
            case .note(let note)?:
                sendStatuses[chat.key] = "Submitted to \(chat.service). \(note)"
            case nil: break
            }
        case .failed(let detail): sendStatuses[chat.key] = detail + followUpSuffix
        case .unknown:
            sendStatuses[chat.key] = "Message may still be sent; check the chat before resending." + followUpSuffix
            unconfirmedTexts[chat.key] = text
        }
        updateComposer()
        onAnnounce(sendStatuses[chat.key]!)
        // Failed or ambiguous sends preserve unread state; never retry a send
        // automatically just to complete the separate read action.
        if let target = readTarget { requestMarkRead(target, sendID: sendID) }
        if let target = dismissTarget { requestDismiss(target, sendID: sendID) }
    }
}

final class PopoverSizer: NSObject {
    private var displayLink: CADisplayLink?
    private weak var popover: NSPopover?
    private var target = NSSize.zero
    private var height: CGFloat = 0
    private var velocity: CGFloat = 0
    private var previousTick: CFTimeInterval?
    var onFrame: ((NSSize) -> Void)?
    func resize(_ popover: NSPopover, to size: NSSize) {
        self.popover = popover
        target = size
        guard popover.isShown, let screen = popover.contentViewController?.view.window?.screen ?? NSScreen.main else {
            stop()
            popover.contentSize = size
            return
        }
        // Cache/thumbnail updates retarget the motion without stopping and easing
        // in again. Repeated requests for the same height do not restart it.
        guard displayLink == nil else { return }
        guard popover.contentSize != size else { return }
        height = popover.contentSize.height
        velocity = 0
        previousTick = nil
        let link = screen.displayLink(target: self, selector: #selector(step(_:)))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 30, maximum: 120, preferred: 120)
        displayLink = link
        link.add(to: .main, forMode: .common)
    }

    @objc private func step(_ link: CADisplayLink) {
        guard let popover = popover, popover.isShown else { stop(); return }
        let dt = min(1.0 / 60, max(0, link.targetTimestamp - (previousTick ?? link.targetTimestamp)))
        previousTick = link.targetTimestamp
        // Exact critically damped spring: smooth velocity through new targets,
        // no fixed-rate timer competing with the MacBook display's refresh.
        let omega: CGFloat = 18
        let displacement = height - target.height
        let common = velocity + omega * displacement
        let decay = exp(-omega * dt)
        height = target.height + (displacement + common * dt) * decay
        velocity = (velocity - omega * common * dt) * decay
        let finished = abs(height - target.height) < 0.2 && abs(velocity) < 2
        let next = finished ? target : NSSize(width: target.width, height: height.rounded())
        if popover.contentSize != next {
            popover.contentSize = next
            onFrame?(popover.contentSize)
        }
        if finished { stop() }
    }

    private func stop() { displayLink?.invalidate(); displayLink = nil }
    deinit { displayLink?.invalidate() }
}

final class MenuBar: NSObject, NSApplicationDelegate, NSPopoverDelegate {
    let reader: Reader
    let diagnosticPath: String
    private var item: NSStatusItem!
    private var timer: DispatchSourceTimer?
    private var previous = ""
    private let cacheQueue = DispatchQueue(label: "nchat.cache-reader", qos: .utility)
    let content = UnreadPopoverController()
    let popover = NSPopover()
    private var previewRequests: [String: UUID] = [:]
    private var imageRequests: [String: Set<String>] = [:]
    private let sizer = PopoverSizer()
    private var outsideClickMonitor: Any?
    private var localClickMonitor: Any?
    private var ageTimer: Timer?
    var replyTransport: (UnreadChat, String, String) -> ReplyOutcome = { chat, reference, text in
        WidgetReplyBridge.submit(cachePath: chat.cachePath, chatID: chat.id, referenceID: reference, text: text)
    }
    var readSnapshot: () -> Snapshot
    var markReadTransport: ((UnreadChat) -> ReplyOutcome)?
    var pollLoadTransport: (UnreadChat, String) -> PollLoadOutcome = { chat, id in
        WidgetReplyBridge.loadPoll(cachePath: chat.cachePath, chatID: chat.id, messageID: id)
    }
    var pollVoteTransport: (UnreadChat, String, [Int]) -> ReplyOutcome = { chat, id, choices in
        WidgetReplyBridge.votePoll(cachePath: chat.cachePath, chatID: chat.id, messageID: id, choices: choices)
    }

    init(root: String, diagnosticPath: String) {
        reader = Reader(root: root)
        readSnapshot = reader.snapshot
        self.diagnosticPath = diagnosticPath
        super.init()
        content.onSend = { [weak self] chat, reference, text in self?.sendReply(chat, reference: reference, text: text) }
        content.onLoadPoll = { [weak self] chat, id in self?.loadPoll(chat, messageID: id) }
        content.onVotePoll = { [weak self] chat, id, choices in self?.votePoll(chat, messageID: id, choices: choices) }
        content.onClear = { [weak self] action in self?.dismissChat(action) }
        content.onMarkRead = { [weak self] action in self?.markChatRead(action) }
        content.onUndoDismiss = { [weak self] dismissal in self?.undoDismiss(dismissal) }
    }

    func undoDismiss(_ dismissal: DismissedChat) {
        cacheQueue.async { [weak self] in
            guard let self = self else { return }
            do {
                try self.reader.restore(cachePath: dismissal.chat.cachePath, entries: dismissal.entries)
                let state = self.reader.snapshot()
                DispatchQueue.main.async {
                    self.content.completeUndo(dismissal.id, error: nil)
                    self.render(state)
                }
            } catch {
                DispatchQueue.main.async { self.content.completeUndo(dismissal.id, error: "Couldn't undo. Please retry.") }
            }
        }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        // Stable AppKit identity; seed near the right edge only on first run.
        let positionKey = "NSStatusItem Preferred Position nchatUnread"
        if UserDefaults.standard.object(forKey: positionKey) == nil {
            UserDefaults.standard.set(0, forKey: positionKey)
        }
        // Tahoe hosts status items through Control Center, which has its own
        // visibility preference. Seed both the implicit and stable identities.
        for name in ["Item-0", "nchatUnread"] {
            let key = "NSStatusItem VisibleCC \(name)"
            if UserDefaults.standard.object(forKey: key) == nil {
                UserDefaults.standard.set(true, forKey: key)
            }
        }
        item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        item.autosaveName = "nchatUnread"
        item.button?.title = "nchat …"
        item.button?.target = self
        item.button?.action = #selector(togglePopover)
        popover.behavior = .transient
        popover.animates = false
        popover.delegate = self
        popover.contentViewController = content
        content.onResize = { [weak self] size in
            if let self = self { self.sizer.resize(self.popover, to: size) }
            self?.recordUIState()
        }
        content.onToggle = { [weak self] chat in self?.toggleChat(chat) }
        content.onClose = { [weak self] in self?.popover.performClose(nil) }
        content.onCollapse = { [weak self] in self?.collapseChats() }
        content.onQuit = { NSApplication.shared.terminate(nil) }
        if let index = CommandLine.arguments.firstIndex(of: "--demo") {
            let service = index + 1 < CommandLine.arguments.count ? CommandLine.arguments[index + 1] : "both"
            render(demoSnapshot(service))
            item.button?.title = "Test \(content.state.total)"
            return
        }
        let source = DispatchSource.makeTimerSource(queue: cacheQueue)
        source.schedule(deadline: .now(), repeating: 2, leeway: .milliseconds(200))
        source.setEventHandler { [weak self] in
            guard let self = self else { return }
            let state = self.reader.snapshot()
            DispatchQueue.main.async { self.render(state) }
        }
        timer = source
        source.resume()
    }

    func render(_ state: Snapshot) {
        let lines = menuLines(state)
        let signature = state.title + lines.joined(separator: "\n") + state.chats.map { "\($0.cachePath):\($0.id):\($0.latest):\($0.revision)" }.joined(separator: "\n")
        if signature == previous && content.state.chats == state.chats { return }
        previous = signature
        // The status item is absent only in self-tests that drive the real pipeline.
        item?.button?.title = state.syncOffline ? "–" : (state.error == nil ? "\(state.total)" : "?")
        item?.button?.image = unreadStatusImage(state)
        item?.button?.imagePosition = .imageLeading
        item?.button?.toolTip = lines.joined(separator: "\n")
        item?.button?.setAccessibilityLabel(state.title + ". " + lines.joined(separator: ". "))
        let oldChats = content.state.chats
        content.state = state
        let keys = Set(state.chats.map { $0.key })
        content.expanded.formIntersection(keys)
        content.previews = content.previews.filter { keys.contains($0.key) }
        content.errors = content.errors.filter { keys.contains($0.key) }
        content.polls = content.polls.filter { entry in state.chats.contains { entry.key.hasPrefix($0.key + "\n") } }
        previewRequests = previewRequests.filter { keys.contains($0.key) }
        content.rebuild()
        for chat in state.chats where content.expanded.contains(chat.key) {
            if oldChats.first(where: { $0.key == chat.key }) != chat { loadPreview(chat) }
        }
        // Diagnostic records the same title/rows assigned to the native widget.
        if let data = try? JSONEncoder().encode(state) {
            try? data.write(to: URL(fileURLWithPath: diagnosticPath), options: [.atomic])
            try? FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: diagnosticPath)
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
            guard let self = self, self.item != nil else { return }
            let placement: [String: Any] = ["visible": self.item.isVisible,
                "window": self.item.button?.window.map { NSStringFromRect($0.frame) } ?? "none",
                "screens": NSScreen.screens.map { NSStringFromRect($0.frame) },
                "title": self.item.button?.title ?? "none"]
            if let data = try? JSONSerialization.data(withJSONObject: placement) {
                try? data.write(to: URL(fileURLWithPath: self.diagnosticPath + ".placement"), options: .atomic)
            }
        }
    }

    @objc func togglePopover() {
        if popover.isShown {
            popover.performClose(nil)
            return
        }
        guard let button = item.button else { return }
        content.maxHeight = min(760, max(200, (button.window?.screen?.visibleFrame.height ?? 800) - 60))
        content.rebuild()
        NSApplication.shared.activate(ignoringOtherApps: true)
        popover.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        content.view.window?.makeKey()
        for chat in content.state.chats where content.expanded.contains(chat.key) { loadPreview(chat) }
    }

    func toggleChat(_ chat: UnreadChat) {
        // Never leave the composer addressed to a chat that is closed or no longer the one opened.
        if let active = content.replyChat, active.key == chat.key || !content.expanded.contains(chat.key) {
            content.closeComposer() // Keeps the draft under its own chat.
        }
        if content.expanded.contains(chat.key) {
            imageRequests.removeValue(forKey: chat.key)
            content.expanded.remove(chat.key)
            previewRequests.removeValue(forKey: chat.key)
            content.previews.removeValue(forKey: chat.key)
            content.polls = content.polls.filter { !$0.key.hasPrefix(chat.key + "\n") }
        } else {
            content.expanded.insert(chat.key)
            content.errors.removeValue(forKey: chat.key)
            loadPreview(chat)
        }
        content.rebuild()
        // Preserve the clicked header, not the old bottom edge, after AppKit's resize pass.
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            self.content.revealChat(chat)
        }
    }

    func collapseChats() {
        imageRequests.removeAll()
        if content.replyChat != nil { content.closeComposer() }
        previewRequests.removeAll()
        content.expanded.removeAll()
        content.previews.removeAll()
        content.polls.removeAll()
        content.errors.removeAll()
        content.rebuild()
        content.scroll.contentView.scroll(to: .zero)
    }

    func loadPreview(_ chat: UnreadChat) {
        if CommandLine.arguments.contains("--demo") {
            content.previews[chat.key] = Array(demoMessages().prefix(chat.count))
            content.rebuild()
            return
        }
        let request = UUID()
        previewRequests[chat.key] = request
        cacheQueue.async { [weak self] in
            let messages: [PreviewMessage]?
            let issue: String?
            do {
                messages = try self?.reader.preview(chat)
                issue = nil
            } catch {
                messages = nil
                issue = "Cache unavailable. Collapse and expand to retry."
            }
            DispatchQueue.main.async {
                guard let self = self, self.previewRequests[chat.key] == request,
                      self.content.expanded.contains(chat.key) else { return }
                var prepared = messages
                if prepared != nil {
                    for index in prepared!.indices where prepared![index].needsDownload && !prepared![index].isViewOnce {
                        let id = prepared![index].id
                        if !(self.imageRequests[chat.key] ?? []).contains(id), (self.imageRequests[chat.key]?.count ?? 0) < 20,
                           WidgetReplyBridge.queueImage(cachePath: chat.cachePath, chatID: chat.id, messageID: id) {
                            self.imageRequests[chat.key, default: []].insert(id)
                        }
                        prepared![index].attachmentStatus = (self.imageRequests[chat.key] ?? []).contains(id) ?
                            "Photo requested — waiting for nchat to cache it" : "Photo not cached — keep nchat running and reopen this preview"
                    }
                }
                self.content.previews[chat.key] = prepared
                self.content.errors[chat.key] = issue
                self.content.rebuild()
            }
        }
    }

    func dismissChat(_ action: WidgetAction) {
        if CommandLine.arguments.contains("--demo") {
            content.completeDismiss(action, error: "Demo only — nothing dismissed.")
            return
        }
        cacheQueue.async { [weak self] in
            guard let self = self else { return }
            do {
                // A refresh or another local action may have run ahead of us on the cache queue.
                let target = self.reader.snapshot().eligible(action.chat)
                let added = try target.map { try self.reader.clear($0) } ?? []
                let state = self.reader.snapshot()
                DispatchQueue.main.async {
                    self.render(state)
                    self.content.completeDismiss(action, entries: added)
                }
            } catch {
                DispatchQueue.main.async { self.content.completeDismiss(action, error: "Couldn't save the dismissal. Please retry.") }
            }
        }
    }

    // The controller has already confirmed, frozen the IDs and claimed the busy flag.
    func markChatRead(_ action: WidgetAction) {
        if CommandLine.arguments.contains("--demo") {
            content.completeMarkRead(action, outcome: .failed("Demo only — no read receipts sent."))
            return
        }
        let chat = action.chat
        let submitBatch = markReadTransport.map { transport in
            { (ids: [String]) -> ReplyOutcome in
                var batch = chat
                batch.messageIDs = ids
                return transport(batch)
            }
        }
        DispatchQueue.global(qos: .utility).async { [weak self] in
            guard let self = self else { return }
            let outcome = WidgetReplyBridge.markRead(cachePath: chat.cachePath, chatID: chat.id,
                messageIDs: chat.messageIDs, eligibleIDs: {
                    // Read the same filtered cache as the widget, serialized
                    // with Dismiss/Undo. Never hold that queue while waiting
                    // for the UI or for nchat's acknowledgement.
                    let fresh = self.cacheQueue.sync { self.readSnapshot() }
                    return DispatchQueue.main.sync {
                        guard !fresh.syncOffline, !self.content.state.syncOffline else { return nil }
                        guard let pending = self.content.markingRead[chat.key], pending.id == action.id,
                              let target = fresh.eligible(pending.chat) else { return [] }
                        return Set(target.messageIDs)
                    }
                }, submitBatch: submitBatch)
            DispatchQueue.main.async { self.content.completeMarkRead(action, outcome: outcome) }
        }
    }

    func loadPoll(_ chat: UnreadChat, messageID: String) {
        let key = content.pollKey(chat, messageID)
        guard let token = content.polls[key]?.token else { return }
        let transport = pollLoadTransport
        let demo = CommandLine.arguments.contains("--demo")
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let result: PollLoadOutcome = demo ? .failed("Demo only — no account queried.") : transport(chat, messageID)
            DispatchQueue.main.async { self?.content.completePollLoad(chat, messageID: messageID, token: token, outcome: result) }
        }
    }

    func votePoll(_ chat: UnreadChat, messageID: String, choices: [Int]) {
        let key = content.pollKey(chat, messageID)
        guard let token = content.polls[key]?.token else { return }
        let transport = pollVoteTransport
        let demo = CommandLine.arguments.contains("--demo")
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let result: ReplyOutcome = demo ? .failed("Demo only — nothing submitted.") : transport(chat, messageID, choices)
            DispatchQueue.main.async {
                guard let self = self, self.content.polls[key]?.token == token else { return }
                self.content.completePollVote(chat, messageID: messageID, outcome: result)
            }
        }
    }

    func sendReply(_ chat: UnreadChat, reference: String, text: String) {
        guard let sendID = content.latestSend[chat.key] else { return }
        if CommandLine.arguments.contains("--demo") {
            content.completeReply(chat, sendID: sendID, text: text, outcome: .failed("Test mode — nothing sent."))
            return
        }
        let transport = replyTransport
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let outcome = transport(chat, reference, text)
            DispatchQueue.main.async { self?.content.completeReply(chat, sendID: sendID, text: text, outcome: outcome) }
        }
    }

    func popoverDidShow(_ notification: Notification) {
        stopDismissMonitors()
        // Mouse-only monitors exist solely while this popover is open. They do
        // not inspect text, save input, or require Computer Control permission.
        let clicks: NSEvent.EventTypeMask = [.leftMouseDown, .rightMouseDown, .otherMouseDown]
        outsideClickMonitor = NSEvent.addGlobalMonitorForEvents(matching: clicks) { [weak self] _ in
            self?.popover.performClose(nil)
        }
        localClickMonitor = NSEvent.addLocalMonitorForEvents(matching: clicks) { [weak self] event in
            guard let self = self else { return event }
            if event.window !== self.content.view.window && event.window !== self.item.button?.window {
                self.popover.performClose(nil)
            }
            return event
        }
        ageTimer?.invalidate()
        let ages = Timer(timeInterval: 30, repeats: true) { [weak self] _ in self?.content.refreshAges() }
        ages.tolerance = 5
        RunLoop.main.add(ages, forMode: .common)
        ageTimer = ages
        recordUIState()
    }

    func popoverDidClose(_ notification: Notification) {
        stopDismissMonitors()
        ageTimer?.invalidate()
        ageTimer = nil
        collapseChats() // Every dismissal reopens at the chat list; closeComposer preserves drafts.
        recordUIState()
    }

    func applicationDidResignActive(_ notification: Notification) { popover.performClose(nil) }

    func stopDismissMonitors() {
        if let monitor = outsideClickMonitor { NSEvent.removeMonitor(monitor) }
        if let monitor = localClickMonitor { NSEvent.removeMonitor(monitor) }
        outsideClickMonitor = nil
        localClickMonitor = nil
    }

    func recordUIState() {
        // Only geometry/counts, never message text or image contents.
        let state: [String: Any] = ["popoverShown": popover.isShown,
            "expandedChats": content.expanded.count,
            "previewMessages": content.previews.values.reduce(0) { $0 + $1.count },
            "inlineImages": content.previews.values.flatMap { $0 }.filter { $0.image != nil }.count,
            "width": content.targetContentSize.width, "height": content.targetContentSize.height,
            "documentHeight": content.document.frame.height,
            "viewportHeight": content.scroll.contentView.bounds.height,
            "scrollY": content.scroll.contentView.bounds.origin.y,
            "backButtonVisible": !content.backButton.isHidden]
        if let data = try? JSONSerialization.data(withJSONObject: state) {
            try? data.write(to: URL(fileURLWithPath: diagnosticPath + ".ui"), options: .atomic)
            try? FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: diagnosticPath + ".ui")
        }
    }
}

func testWidgetPolls(_ root: URL) {
    for service in ["WhatsApp", "Telegram"] {
        for maxChoices in [1, 2] {
            let pipeline = MenuBar(root: root.path, diagnosticPath: root.appendingPathComponent("poll-test-state").path)
            let ui = pipeline.content
            _ = ui.view
            let chat = UnreadChat(id: "exact-chat", name: "Synthetic group", service: service, count: 1,
                latest: 1, cachePath: root.appendingPathComponent("history/\(service)_test/db.sqlite").path)
            let id = "exact-poll", key = ui.pollKey(chat, "exact-poll")
            ui.state = Snapshot(chats: [chat]); ui.expanded = [chat.key]
            ui.previews[chat.key] = [PreviewMessage(sender: "Synthetic sender", text: "[Poll] Lunch?\n• Tea\n• Coffee\n• Water", time: 1, attachment: false, id: id)]
            ui.onMarkRead = { _ in preconditionFailure("A poll action must not mark the chat read") }
            ui.onSend = { _, _, _ in preconditionFailure("A poll action must not send a text reply") }
            let lock = NSLock()
            var loads = 0, votes = 0, selected = [0], closed = false
            var outcome = ReplyOutcome.accepted
            var release: DispatchSemaphore?
            pipeline.pollLoadTransport = { target, message in
                assert(target.key == chat.key && message == id)
                lock.lock(); defer { lock.unlock() }; loads += 1
                return .loaded(WidgetPollInfo(options: ["Tea 🍵 (2 votes, 67%)",
                    String(repeating: "Coffee with a long wrapped option label ", count: 4) + "(1 vote, 33%)", "Water (0 votes, 0%)"],
                    selected: selected, maxChoices: maxChoices, selectionKnown: true, canVote: !closed,
                    canRetract: !closed, summary: closed ? "3 total voters\n[Closed]" : "3 total voters", note: ""))
            }
            pipeline.pollVoteTransport = { target, message, choices in
                assert(target.key == chat.key && message == id)
                lock.lock(); votes += 1; selected = choices; let result = outcome; let gate = release; lock.unlock()
                if let gate = gate { assert(gate.wait(timeout: .now() + 3) == .success) }
                return result
            }
            func wait(_ ready: () -> Bool) {
                let deadline = Date().addingTimeInterval(3)
                while !ready() && Date() < deadline { RunLoop.current.run(until: Date().addingTimeInterval(0.01)) }
                precondition(ready(), "Poll callback did not finish")
            }
            func button(_ action: Selector, option: Int = -1) -> PollButton {
                ui.rebuild()
                return ui.document.subviews.compactMap { $0 as? PollButton }.first { $0.action == action && $0.optionIndex == option }!
            }
            ui.rebuild()
            assert(loads == 0 && votes == 0) // No lookup until explicit poll interaction.
            button(#selector(UnreadPopoverController.loadPoll(_:))).performClick(nil)
            wait { ui.polls[key]?.info != nil && ui.polls[key]?.loading == false }
            assert(ui.polls[key]?.selected == [0])
            button(#selector(UnreadPopoverController.choosePollOption(_:)), option: 1).performClick(nil)
            assert(votes == 0 && ui.polls[key]!.canSubmit)
            assert(ui.polls[key]!.selected == (maxChoices == 1 ? [1] : [0, 1]))
            if maxChoices == 2 {
                button(#selector(UnreadPopoverController.choosePollOption(_:)), option: 2).performClick(nil)
                assert(ui.polls[key]!.selected == [0, 1]) // Limit enforced without submitting.
            }
            let controls = ui.document.subviews.compactMap { $0 as? PollButton }
            assert(controls.allSatisfy { $0.frame.maxX <= 454 && $0.frame.minX >= 0 })
            assert(controls.first { $0.optionIndex == 1 }!.frame.height > 28) // Long labels wrap.
            let gate = DispatchSemaphore(value: 0)
            lock.lock(); release = gate; lock.unlock()
            let submit = button(#selector(UnreadPopoverController.submitPollVote(_:)))
            submit.performClick(nil)
            ui.submitPollVote(submit) // Busy guard blocks duplicate native clicks too.
            wait { lock.lock(); defer { lock.unlock() }; return votes == 1 }
            assert(ui.polls[key]!.voting)
            gate.signal()
            wait { ui.polls[key]?.voting == false && ui.polls[key]?.loading == false }
            assert(!ui.polls[key]!.canSubmit) // Refreshed current selection is preselected.
            lock.lock(); release = nil; lock.unlock()
            button(#selector(UnreadPopoverController.clearPollSelection(_:))).performClick(nil)
            let remove = button(#selector(UnreadPopoverController.submitPollVote(_:)))
            assert(remove.title == "Remove vote" && remove.isEnabled)
            remove.performClick(nil)
            wait { ui.polls[key]?.voting == false && ui.polls[key]?.loading == false }
            assert(ui.polls[key]!.selected.isEmpty)
            button(#selector(UnreadPopoverController.choosePollOption(_:)), option: 1).performClick(nil)
            lock.lock(); outcome = .failed("Synthetic rejection"); lock.unlock()
            button(#selector(UnreadPopoverController.submitPollVote(_:))).performClick(nil)
            wait { ui.polls[key]?.voting == false }
            assert(ui.polls[key]!.canSubmit && ui.polls[key]!.notice == "Synthetic rejection")
            lock.lock(); outcome = .unknown; lock.unlock()
            button(#selector(UnreadPopoverController.submitPollVote(_:))).performClick(nil)
            wait { ui.polls[key]?.voting == false }
            assert(ui.polls[key]!.unconfirmed && !ui.polls[key]!.canSubmit)
            let attempted = votes
            ui.submitPollVote(submit)
            assert(votes == attempted)
            button(#selector(UnreadPopoverController.loadPoll(_:))).performClick(nil)
            wait { ui.polls[key]?.loading == false }
            assert(!ui.polls[key]!.unconfirmed)
            lock.lock(); closed = true; lock.unlock()
            button(#selector(UnreadPopoverController.loadPoll(_:))).performClick(nil)
            wait { ui.polls[key]?.loading == false }
            assert(ui.polls[key]!.info!.summary.contains("Closed") && !ui.polls[key]!.canSubmit)
            assert(!button(#selector(UnreadPopoverController.choosePollOption(_:)), option: 0).isEnabled)
            let stale = ui.polls[key]!
            pipeline.collapseChats()
            ui.completePollLoad(chat, messageID: id, token: stale.token, outcome: .loaded(stale.info!))
            assert(ui.polls.isEmpty) // A late callback cannot reopen a collapsed poll.
        }
    }
    print("PASS: actual widget poll controls→MenuBar→async transport; single/multiple choice, limits, results, current votes, withdrawal, busy/rejection/unknown guards, closed polls, wrapping and stale callbacks; no read or text-send actions")
}

func testDelayedWidgetActions() {
    let chat = demoSnapshot().chats[1]
    let ui = UnreadPopoverController()
    let listed = Snapshot(chats: [chat])
    var reads: [WidgetAction] = [], clears: [WidgetAction] = [], spoken: [String] = []
    ui.state = listed
    ui.replyChat = chat
    ui.replyReference = "synthetic"
    ui.onSend = { _, _, _ in }
    ui.onMarkRead = { reads.append($0) }
    ui.onClear = { clears.append($0) }
    ui.onAnnounce = { spoken.append($0) }
    ui.rebuild()
    func start(_ mode: SendMode, _ text: String = "A") {
        ui.setReplyText(text)
        ui.updateComposer()
        ui.submitReply(mode)
        assert(ui.sending.contains(chat.key))
    }
    func finish(_ text: String = "A", _ outcome: ReplyOutcome = .accepted) {
        ui.completeReply(chat, sendID: ui.latestSend[chat.key]!, text: text, outcome: outcome)
    }
    for mode in [SendMode.sendAndMarkRead, .sendAndDismiss] {
        start(mode)
        ui.state = Snapshot()
        ui.state = listed // Relisting cannot revive the old target.
        finish()
        assert(reads.isEmpty && clears.isEmpty && ui.replyField.string.isEmpty)
        assert(ui.replyStatus.stringValue.contains("No selected messages remain"))
        start(mode)
        ui.state.chats[0].messageIDs = [chat.messageIDs[1], "new"]
        finish()
        switch mode {
        case .sendAndMarkRead:
            assert(reads.count == 1 && reads[0].chat.messageIDs == [chat.messageIDs[1]])
            ui.completeMarkRead(reads.removeLast(), outcome: .accepted)
        case .sendAndDismiss:
            assert(clears.count == 1 && clears[0].chat.messageIDs == [chat.messageIDs[1]])
            ui.completeDismiss(clears.removeLast(), entries: [])
            assert(ui.dismissing.isEmpty && ui.replyStatus.stringValue.contains("Not dismissed"))
        default: preconditionFailure()
        }
        ui.state = listed
    }
    start(.sendAndMarkRead)
    ui.requestDismiss(chat)
    finish()
    assert(reads.isEmpty && ui.replyStatus.stringValue.contains("dismissal is already in progress"))
    ui.state = Snapshot()
    ui.completeDismiss(clears.removeLast(), entries: ["study\ndemo-study-1"])
    ui.state = listed
    print("PASS: delayed sends intersect frozen IDs, skip removed or locally dismissing targets and exclude later arrivals")

    ui.requestMarkRead(chat)
    start(.sendAndMarkRead)
    ui.completeMarkRead(reads.removeLast(), outcome: .accepted)
    finish()
    assert(reads.isEmpty && ui.replyStatus.stringValue.contains("Read skipped"))
    ui.requestMarkRead(chat)
    start(.sendAndDismiss)
    finish()
    assert(clears.isEmpty && ui.dismissing.isEmpty && ui.replyStatus.stringValue.contains("Not dismissed"))
    ui.completeMarkRead(reads.removeLast(), outcome: .failed("Synthetic"))
    spoken.removeAll()
    ui.requestDismiss(chat)
    ui.requestDismiss(chat)
    assert(clears.count == 1 && ui.dismissals.count == 1 && !spoken.contains { $0.hasPrefix("Dismissed ") })
    ui.completeDismiss(clears.removeLast(), error: "Synthetic save failure")
    assert(ui.dismissing.isEmpty && spoken.last?.contains("save failure") == true)
    start(.sendAndDismiss)
    finish()
    assert(ui.replyStatus.stringValue.hasSuffix("Dismissing…") && !spoken.contains { $0.contains("Dismissed from") })
    let persisted = clears.removeLast()
    ui.completeDismiss(persisted, entries: ["study\ndemo-study-2"])
    ui.completeDismiss(persisted, entries: ["study\ndemo-study-2"])
    assert(ui.dismissing.isEmpty && spoken.filter { $0.contains("Dismissed from") }.count == 1)
    print("PASS: busy, empty and failed dismissals resolve without claiming success, persisted dismissal completes once")

    for mode in [SendMode.sendAndMarkRead, .sendAndDismiss] {
        start(mode)
        finish()
        start(.send, "B")
        finish("B", .failed("B failed. Draft kept."))
        let before = spoken
        if mode == .sendAndMarkRead {
            ui.completeMarkRead(reads.removeLast(), outcome: .accepted)
        } else {
            ui.completeDismiss(clears.removeLast(), error: "Synthetic save failure")
        }
        assert(ui.replyField.string == "B" && ui.replyStatus.stringValue == "B failed. Draft kept." && spoken == before)
    }
    print("PASS: older read and dismissal callbacks cannot replace a later send failure or its VoiceOver feedback")

    start(.sendAndMarkRead)
    finish()
    ui.completeMarkRead(reads.removeLast(), outcome: .accepted)
    assert(ui.replyStatus.stringValue.contains(markReadAcceptedText))
    ui.state.chats[0].messageIDs = ["replacement"]
    ui.rebuild()
    assert(ui.readStatus(chat) == nil && ui.replyStatus.stringValue == "Submitted to Telegram.")
    ui.requestMarkRead(ui.state.chats[0])
    let stale = reads.removeLast()
    ui.state = listed
    ui.requestMarkRead(chat)
    let before = spoken
    ui.completeMarkRead(stale, outcome: .accepted)
    assert(ui.markingRead[chat.key]?.id == reads.last?.id && ui.readStatus(chat) == nil && spoken == before)
    ui.completeMarkRead(reads.removeLast(), outcome: .accepted)
    assert(ui.readStatuses[chat.key]?.action.chat.messageIDs == chat.messageIDs)
    print("PASS: accepted feedback retires with its IDs and late callbacks cannot revive it or finish a newer read")
}

func testConfirmationLifetime(_ root: URL) {
    let pipeline = MenuBar(root: root.path, diagnosticPath: root.appendingPathComponent("confirmation").path)
    let ui = pipeline.content
    let window = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 454, height: 300),
                          styleMask: [.borderless], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.contentView = ui.view
    defer { window.contentView = nil; window.close() }
    let fixture = demoSnapshot()
    let first = fixture.chats[1], last = fixture.chats.last!
    var requests: [[String]] = []
    ui.onMarkRead = { requests.append($0.chat.messageIDs) }
    ui.onSend = { _, _, _ in }
    ui.onAnnounce = { _ in }
    ui.state = fixture
    ui.maxHeight = 300
    func expand() {
        ui.expanded = [first.key, last.key]
        ui.previews = [first.key: demoMessages(), last.key: demoMessages()]
        ui.rebuild()
    }
    func controls<T: NSButton>(_ type: T.Type) -> [T] { ui.document.subviews.compactMap { $0 as? T } }
    @discardableResult
    func open(_ chat: UnreadChat) -> ConfirmButton {
        let mark = controls(ChatActionButton.self).first { $0.chat?.key == chat.key && $0.title.hasPrefix("Mark ") }!
        ui.beginMarkRead(mark)
        return controls(ConfirmButton.self).first { $0.title == "Mark as read" }!
    }
    func scrollToEnd() {
        ui.scroll.contentView.scroll(to: NSPoint(x: 0, y: ui.document.frame.height - ui.scroll.contentView.bounds.height))
        assert(ui.scroll.contentView.bounds.minY > 0)
    }
    expand()
    let old = open(first)
    scrollToEnd()
    open(last)
    let buttons = controls(ConfirmButton.self)
    assert(buttons.count == 2 && ui.confirmingRead?.chat.key == last.key)
    assert(buttons.allSatisfy { $0.visibleRect.contains($0.bounds) && ui.scroll.documentVisibleRect.contains($0.frame) })
    let cancel = buttons.first { $0.title == "Cancel" }!
    assert(window.firstResponder === cancel || !cancel.acceptsFirstResponder)
    let enter = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [], timestamp: 0,
        windowNumber: window.windowNumber, context: nil, characters: "\r", charactersIgnoringModifiers: "\r", isARepeat: false, keyCode: 36)!
    assert(window.performKeyEquivalent(with: enter) && ui.confirmingRead == nil && requests.isEmpty)
    print("PASS: only the latest confirmation owns Return and Cancel, even across expanded chats")
    open(first)
    ui.confirmMarkRead(old)
    assert(ui.confirmingRead != nil && requests.isEmpty) // Same chat, obsolete button.
    pipeline.toggleChat(first)
    assert(ui.confirmingRead == nil)
    expand()
    open(first)
    pipeline.collapseChats()
    assert(ui.confirmingRead == nil)
    expand()
    open(first)
    pipeline.popoverDidClose(Notification(name: NSPopover.didCloseNotification, object: pipeline.popover))
    assert(ui.confirmingRead == nil)
    expand()
    let expired = open(first)
    ui.state.chats[1].messageIDs = ["replacement"]
    ui.state = fixture
    ui.confirmMarkRead(expired)
    assert(ui.confirmingRead == nil && requests.isEmpty)
    open(first)
    ui.state.chats[1].messageIDs = [first.messageIDs[1], "new"]
    ui.rebuild()
    ui.confirmMarkRead(controls(ConfirmButton.self).first { $0.title == "Mark as read" }!)
    assert(requests == [[first.messageIDs[1]]])
    ui.completeMarkRead(ui.markingRead[first.key]!, outcome: .failed("Synthetic failure"))
    ui.state = fixture
    ui.replyChat = first
    ui.replyField.string = "Synthetic"
    ui.rebuild()
    let competing = open(first)
    ui.submitReply(.sendAndMarkRead)
    assert(ui.confirmingRead == nil)
    ui.confirmMarkRead(competing)
    ui.completeReply(first, sendID: ui.latestSend[first.key]!, text: "Synthetic", outcome: .accepted)
    ui.completeMarkRead(ui.markingRead[first.key]!, outcome: .accepted)
    ui.confirmMarkRead(competing)
    assert(requests == [[first.messageIDs[1]], first.messageIDs])
    print("PASS: collapse, close, invalidation and competing sends retire frozen confirmations and stale buttons")
    scrollToEnd()
    open(last)
    assert(controls(ConfirmButton.self).count == 2 && controls(ConfirmButton.self).allSatisfy { $0.visibleRect.contains($0.bounds) })
    ui.cancelOperation(nil)
    scrollToEnd()
    ui.didDismiss(last, entries: [last.id + "\n" + last.messageIDs[0]])
    let undo = controls(UndoButton.self).first!
    assert(undo.visibleRect.contains(undo.bounds) && ui.scroll.documentVisibleRect.contains(undo.frame))
    print("PASS: confirmation buttons and lower-chat Undo are visible at 300 pt, including with the composer open")
}

func testMarkReadConfirmation() {
    _ = NSApplication.shared
    let window = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 454, height: 700),
                          styleMask: [.borderless], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    for service in ["WhatsApp", "Telegram"] {
        let ui = UnreadPopoverController()
        window.contentView = ui.view
        let chat = UnreadChat(id: "confirm-chat", name: "Synthetic chat", service: service, count: 3, latest: 1,
            cachePath: "/synthetic/\(service)_test/db.sqlite", messageIDs: ["a", "b", "c"])
        var requests: [[String]] = []
        ui.onMarkRead = { requests.append($0.chat.messageIDs) }
        ui.onSend = { _, _, _ in preconditionFailure("Mark as read must never send a message") }
        ui.state = Snapshot(chats: [chat])
        ui.rebuild()
        func buttons<T: NSButton>(_ type: T.Type) -> [T] { ui.document.subviews.compactMap { $0 as? T } }
        func markButton() -> ChatActionButton? { buttons(ChatActionButton.self).first { $0.action == #selector(UnreadPopoverController.beginMarkRead(_:)) } }
        func labels() -> [String] { ui.document.subviews.compactMap { ($0 as? NSTextField)?.stringValue } }
        assert(markButton() == nil) // Collapsed: no read action at all.
        ui.expanded = [chat.key]
        ui.previews[chat.key] = demoMessages()
        ui.rebuild()
        let mark = markButton()!
        let message = buttons(ChatButton.self).first { $0.title == "Message…" }!
        assert(mark.title == "Mark 3 as read…" && mark.isEnabled)
        assert(mark.frame.minX - message.frame.maxX > 100 && abs(mark.frame.minY - message.frame.minY) < 0.5) // Opposite ends.
        assert(mark.frame.maxX <= 454 - 16)
        let lastCard = ui.document.subviews.filter { $0 is MessageCard }.map(\.frame.maxY).max()!
        assert(mark.frame.minY >= lastCard) // After the messages.
        mark.performClick(nil)
        assert(requests.isEmpty && ui.confirmingRead?.chat.messageIDs == ["a", "b", "c"])
        let prompt = "Mark 3 messages in Synthetic chat on \(service) as read? This sends read receipts, even with receipts off in nchat."
        assert(labels().contains(prompt))
        assert(labels().contains("Telegram may also mark older messages read.") == (service == "Telegram"))
        assert(!markButton()!.isEnabled)
        let cancel = buttons(ConfirmButton.self).first { $0.title == "Cancel" }!
        let confirm = buttons(ConfirmButton.self).first { $0.title == "Mark as read" }!
        assert(cancel.keyEquivalent == "\r" && confirm.keyEquivalent.isEmpty && cancel.frame.minX > confirm.frame.maxX)
        assert(window.firstResponder === cancel || !cancel.acceptsFirstResponder) // Focus follows Full Keyboard Access.
        // Return in the message box types a newline; it never answers the prompt.
        ui.replyChat = chat; ui.replyReference = "demo3"; ui.rebuild()
        assert(window.makeFirstResponder(ui.replyField))
        let returnKey = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [], timestamp: 0,
            windowNumber: window.windowNumber, context: nil, characters: "\r", charactersIgnoringModifiers: "\r", isARepeat: false, keyCode: 36)!
        assert(!window.performKeyEquivalent(with: returnKey) && ui.confirmingRead != nil)
        // Esc cancels the confirmation before closing the composer.
        ui.cancelOperation(nil)
        assert(ui.confirmingRead == nil && ui.replyChat != nil && requests.isEmpty)
        ui.closeComposer()
        markButton()!.performClick(nil)
        assert(window.makeFirstResponder(nil))
        assert(window.performKeyEquivalent(with: returnKey) && ui.confirmingRead == nil && requests.isEmpty) // Return = Cancel.
        // Frozen IDs: arrivals after opening never enlarge the request.
        markButton()!.performClick(nil)
        var grown = chat; grown.messageIDs.append("arrived-later")
        ui.state = Snapshot(chats: [grown])
        ui.rebuild()
        assert(labels().contains(prompt) && markButton()!.title == "Mark 4 as read…") // Prompt stays at the frozen 3.
        let frozenConfirm = buttons(ConfirmButton.self).first { $0.title == "Mark as read" }!
        frozenConfirm.performClick(nil)
        ui.confirmMarkRead(frozenConfirm) // Double submission is ignored.
        assert(requests == [["a", "b", "c"]] && ui.markingRead[chat.key] != nil)
        assert(markButton()!.title == "Marking as read…" && !markButton()!.isEnabled)
        ui.completeMarkRead(ui.markingRead[grown.key]!, outcome: .accepted)
        assert(labels().contains(markReadAcceptedText) && ui.markingRead[chat.key] == nil)
        assert(ui.readStatuses[chat.key]?.action.chat.messageIDs == chat.messageIDs)
        ui.state.chats[0].messageIDs = ["arrived-later"]
        assert(ui.readStatuses.isEmpty && ui.readStatus(grown) == nil && ui.confirmingRead == nil)
        ui.state = Snapshot(chats: [grown])
        // Failure texts are read-specific, never the composer's "Draft kept".
        for (outcome, text) in [(ReplyOutcome.failed(WidgetReplyBridge.markReadNotRunning), WidgetReplyBridge.markReadNotRunning),
                                (.failed("Read request rejected. Reopen the widget and retry."), "Read request rejected. Reopen the widget and retry."),
                                (.unknown, markReadUnknownText)] {
            ui.markingRead[chat.key] = WidgetAction(chat: grown, sendID: nil)
            ui.completeMarkRead(ui.markingRead[grown.key]!, outcome: outcome)
            assert(labels().contains(text) && !text.contains("Draft"))
        }
        assert(!labels().contains("Sent in batches of 100.")) // 3 IDs: one request, no batch note.
        // More than 100: the whole frozen set goes to the bridge, which batches it.
        let large = UnreadChat(id: chat.id, name: chat.name, service: service, count: 250, latest: 1,
            cachePath: chat.cachePath, messageIDs: (0..<250).map { "id\($0)" })
        ui.state = Snapshot(chats: [large]); ui.rebuild()
        markButton()!.performClick(nil)
        assert(markButton()!.title == "Mark 250 as read…" && labels().contains("Sent in batches of 100."))
        assert(labels().contains("Mark 250 messages in Synthetic chat on \(service) as read? This sends read receipts, even with receipts off in nchat."))
        buttons(ConfirmButton.self).first { $0.title == "Mark as read" }!.performClick(nil)
        assert(requests.count == 2 && requests[1] == large.messageIDs)
        ui.completeMarkRead(ui.markingRead[large.key]!, outcome: .failed(WidgetReplyBridge.markReadPossiblePartial))
        assert(labels().contains(WidgetReplyBridge.markReadPossiblePartial))
        // Offline: disabled with its reason; Dismiss stays available.
        ui.readStatuses.removeAll()
        ui.state = Snapshot(chats: [chat], syncOffline: true); ui.rebuild()
        assert(!markButton()!.isEnabled && markButton()!.toolTip == markReadOfflineText && labels().contains(markReadOfflineText))
        assert(buttons(ChatActionButton.self).first { $0.title == "Dismiss" }!.isEnabled)
        ui.beginMarkRead(markButton()!)
        assert(ui.confirmingRead == nil && requests.count == 2)
        // Going offline while the prompt is open still refuses to send.
        ui.state = Snapshot(chats: [chat]); ui.rebuild()
        markButton()!.performClick(nil)
        let stale = buttons(ConfirmButton.self).first { $0.title == "Mark as read" }!
        ui.state = Snapshot(chats: [chat], syncOffline: true); ui.rebuild()
        ui.confirmMarkRead(stale)
        assert(requests.count == 2 && ui.confirmingRead == nil && labels().contains(markReadOfflineText))
        window.contentView = nil
    }
    window.close()
    do {
        let ui = UnreadPopoverController()
        var spoken: [String] = []
        ui.onAnnounce = { spoken.append($0) }
        let chat = UnreadChat(id: "spoken", name: "Spoken chat", service: "WhatsApp", count: 2, latest: 1,
                              cachePath: "/synthetic/WhatsAppMd_test/db.sqlite", messageIDs: ["a", "b"])
        ui.state = Snapshot(chats: [chat])
        ui.onMarkRead = { _ in }
        ui.onClear = { _ in }
        ui.replyChat = chat; ui.replyReference = "b"
        ui.onSend = { _, _, _ in }
        func send(_ mode: SendMode, _ outcome: ReplyOutcome) {
            ui.replyField.string = "x"
            ui.unconfirmedTexts.removeAll()
            ui.updateComposer()
            ui.submitReply(mode)
            ui.completeReply(chat, sendID: ui.latestSend[chat.key]!, text: "x", outcome: outcome)
        }
        send(.send, .accepted)
        send(.send, .failed("nchat is not running. Draft kept."))
        send(.send, .unknown)
        assert(spoken == ["Submitted to WhatsApp.", "nchat is not running. Draft kept.", "Message may still be sent; check the chat before resending."])
        spoken.removeAll()
        ui.requestMarkRead(chat)
        ui.completeMarkRead(ui.markingRead[chat.key]!, outcome: .accepted)
        ui.requestMarkRead(chat)
        ui.completeMarkRead(ui.markingRead[chat.key]!, outcome: .failed(WidgetReplyBridge.markReadNotRunning))
        assert(spoken == ["Spoken chat: \(markReadAcceptedText)", "Spoken chat: \(WidgetReplyBridge.markReadNotRunning)"])
        spoken.removeAll()
        send(.sendAndMarkRead, .accepted)
        ui.completeMarkRead(ui.markingRead[chat.key]!, outcome: .failed("Read request rejected. Reopen the widget and retry."))
        assert(spoken == ["Submitted to WhatsApp. Marking as read…",
                          "Submitted to WhatsApp. Read request rejected. Reopen the widget and retry."])
        spoken.removeAll()
        ui.didDismiss(chat, entries: ["spoken\na"])
        ui.undoDismiss({ let b = UndoButton(); b.dismissal = ui.dismissals[0].id; return b }())
        ui.completeUndo(ui.dismissals[0].id, error: nil)
        ui.dismissFailed(chat, error: "Couldn't save the dismissal. Please retry.")
        assert(spoken == ["Dismissed Spoken chat. Undo is available for 10 seconds.", "Restored Spoken chat to the widget.",
                          "Spoken chat: Couldn't save the dismissal. Please retry."])
        spoken.removeAll()
        ui.state = Snapshot(chats: [chat], syncOffline: true)
        ui.expanded = [chat.key]
        ui.beginMarkRead({ let b = ChatActionButton(); b.chat = chat; return b }())
        assert(spoken == [markReadOfflineText])
    }
    print("PASS: VoiceOver announcements for send, send-and-read, mark-read, dismiss, undo and refusal results")
    print("PASS: Mark N as read… only inside an expanded chat, opposite Message…; inline confirmation (Telegram note, batch note over 100, Cancel default, Return/Esc cancel, typing safe), frozen IDs, no double submission, 250-ID sets submitted whole, offline disabled, accepted/failed/partial read-specific texts")
}

func selfTest() throws {
    func expect(_ value: @autoclosure () throws -> Bool, line: UInt = #line) rethrows {
        let result = try value()
        precondition(result, line: line)
    }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: root) }
    let nativePath = root.appendingPathComponent("ChatStorage.sqlite").path
    var native: OpaquePointer?
    assert(sqlite3_open(nativePath, &native) == SQLITE_OK)
    defer { sqlite3_close(native) }
    func nativeSQL(_ value: String) {
        precondition(sqlite3_exec(native, value, nil, nil, nil) == SQLITE_OK)
    }
    nativeSQL("CREATE TABLE ZWACHATSESSION(ZCONTACTJID TEXT,ZUNREADCOUNT INT,ZLASTMESSAGEDATE REAL);")
    nativeSQL("INSERT INTO ZWACHATSESSION VALUES('wa-chat',0,1);")
    let waCandidate = UnreadChat(id: "wa-chat", name: "Test", service: "WhatsApp", count: 1,
        latest: 978_307_201_000, cachePath: "test")
    expect(whatsappChatsConfirmedRead([waCandidate], databasePath: nativePath) == [waCandidate.key])
    nativeSQL("UPDATE ZWACHATSESSION SET ZUNREADCOUNT=1;")
    expect(whatsappChatsConfirmedRead([waCandidate], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWACHATSESSION SET ZUNREADCOUNT=0,ZLASTMESSAGEDATE=0;")
    expect(whatsappChatsConfirmedRead([waCandidate], databasePath: nativePath).isEmpty)
    expect(whatsappChatsConfirmedRead([waCandidate], databasePath: nativePath + ".missing").isEmpty)
    print("PASS: native WhatsApp zero suppresses only caught-up chats; unread, stale and absent databases keep alerts")
    nativeSQL("""
        ALTER TABLE ZWACHATSESSION ADD COLUMN Z_PK INTEGER;
        CREATE TABLE ZWAMESSAGE(ZSTANZAID TEXT,ZISFROMME INT,ZCHATSESSION INT);
        INSERT INTO ZWACHATSESSION VALUES('native@lid',0,3,42);
        INSERT INTO ZWAMESSAGE VALUES('edited',0,42);
        """)
    var aliased = UnreadChat(id: "example@s.whatsapp.net", name: "Test", service: "WhatsApp", count: 1,
        latest: 978_307_203_200, cachePath: "test", messageIDs: ["edited"])
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath) == [aliased.key])
    var unmatched = aliased
    unmatched.messageIDs.append("new-absent")
    expect(whatsappChatsConfirmedRead([unmatched], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWACHATSESSION SET ZUNREADCOUNT=1 WHERE Z_PK=42;")
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWACHATSESSION SET ZUNREADCOUNT=0,ZLASTMESSAGEDATE=2 WHERE Z_PK=42;")
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWACHATSESSION SET ZLASTMESSAGEDATE=3 WHERE Z_PK=42;")
    nativeSQL("INSERT INTO ZWACHATSESSION VALUES('another@lid',0,3,43); INSERT INTO ZWAMESSAGE VALUES('edited',0,43);")
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath).isEmpty)
    nativeSQL("DELETE FROM ZWAMESSAGE WHERE ZCHATSESSION=43; UPDATE ZWAMESSAGE SET ZISFROMME=1;")
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWAMESSAGE SET ZISFROMME=0; INSERT INTO ZWACHATSESSION VALUES('example@s.whatsapp.net',1,3,44);")
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath).isEmpty)
    nativeSQL("UPDATE ZWACHATSESSION SET ZCONTACTJID='native@s.whatsapp.net' WHERE Z_PK=42;")
    aliased = UnreadChat(id: "example@lid", name: "Test", service: "WhatsApp", count: 1,
        latest: 978_307_203_200, cachePath: "test", messageIDs: ["edited"])
    expect(whatsappChatsConfirmedRead([aliased], databasePath: nativePath) == [aliased.key])
    print("PASS: native WhatsApp read reconciliation matches unique incoming messages across phone and linked IDs")
    var db: OpaquePointer?
    let profile = root.appendingPathComponent("history/Telegram_fixture")
    try FileManager.default.createDirectory(at: profile, withIntermediateDirectories: true)
    let path = profile.appendingPathComponent("db.sqlite").path
    assert(sqlite3_open(path, &db) == SQLITE_OK)
    defer { sqlite3_close(db) }
    func sql(_ value: String) {
        precondition(sqlite3_exec(db, value, nil, nil, nil) == SQLITE_OK, String(cString: sqlite3_errmsg(db)))
    }
    sql("CREATE TABLE messages(chatId TEXT, id TEXT, senderId TEXT, fileInfo TEXT, text TEXT, isOutgoing INT DEFAULT 0, isRead INT DEFAULT 0, isDeleted INT DEFAULT 0, timeSent INT);")
    sql("CREATE TABLE chats2(id TEXT, isArchived INT DEFAULT 0, isMuted INT DEFAULT 0); CREATE TABLE contacts2(id TEXT, name TEXT);")
    sql("INSERT INTO chats2(id) VALUES('one'),('two'),('events'),('archive'),('status@broadcast');")
    sql("UPDATE chats2 SET isArchived=1 WHERE id='archive'; INSERT INTO contacts2 VALUES('one','Friends 🐢');")
    sql("INSERT INTO messages(chatId,id,text,timeSent) VALUES('one','old','orphan',1),('one','read','read',2),('one','new','photo',3),('two','new','hello',4),('archive','new','hidden',5),('status@broadcast','x','hidden',6);")
    sql("UPDATE messages SET isRead=1 WHERE id='read';")
    for (i, event) in ["[Joined]", "[Left]", "[Added Alice]", "[Removed Bob]"].enumerated() {
        sql("INSERT INTO messages(chatId,id,text,timeSent) VALUES('events','\(i)','\(event)',10);")
    }
    let cache = try Cache(path: path, service: "Telegram")
    // Reading a later message in another forum topic must not hide this one.
    try expect(cache.preview(chatID: "one").count == 2)
    try expect(Snapshot(chats: cache.rows()).total == 3)
    let whatsappCache = try Cache(path: path, service: "WhatsApp")
    try expect(whatsappCache.preview(chatID: "one").count == 1)
    sql("UPDATE messages SET isRead=1 WHERE id='old';")
    print("PASS: Telegram topic reads preserve older unread messages; WhatsApp progress fallback unchanged")
    var rows = try cache.rows()
    assert(rows.count == 2 && rows[0].id == "two" && rows[1].name == "Friends 🐢")
    assert(Snapshot(chats: rows).total == 2)
    sql("CREATE TABLE chat_membership(chatId TEXT PRIMARY KEY,isMember INTEGER NOT NULL);")
    let bytesBeforeMembershipRead = try Data(contentsOf: URL(fileURLWithPath: path))
    try expect(cache.rows().count == 2) // Unknown membership is not a confirmed leave.
    try expect(Data(contentsOf: URL(fileURLWithPath: path)) == bytesBeforeMembershipRead)
    sql("INSERT INTO chat_membership VALUES('one',0);")
    try expect(cache.rows().map { $0.id } == ["two"])
    try expect(cache.preview(chatID: "one").isEmpty)
    let afterRestart = try Cache(path: path, service: "Telegram")
    try expect(afterRestart.rows().map { $0.id } == ["two"])
    sql("INSERT INTO messages(chatId,id,text,timeSent) VALUES('one','left-channel-post','new cached post',50);")
    try expect(cache.rows().map { $0.id } == ["two"])
    sql("UPDATE chats2 SET isMuted=0,isArchived=0 WHERE id='one';")
    try expect(cache.preview(chatID: "one").isEmpty)
    sql("UPDATE chat_membership SET isMember=1 WHERE chatId='one';")
    try expect(cache.preview(chatID: "one").count == 2) // Rejoining restores eligibility.
    sql("DELETE FROM messages WHERE id='left-channel-post';")
    print("PASS: left channels excluded from count/list/preview after restart and new cached posts; metadata refresh preserves leave; rejoin restores eligibility")
    let dismissReader = Reader(root: root.appendingPathComponent("history").path, checkBackend: false)
    let favoritesPath = root.appendingPathComponent("profiles/Telegram_fixture/widget-favorites")
    try FileManager.default.createDirectory(at: favoritesPath.deletingLastPathComponent(), withIntermediateDirectories: true)
    expect(!dismissReader.snapshot().hasFavouriteUnread)
    try "one\narchive\n".write(to: favoritesPath, atomically: true, encoding: .utf8)
    let favouriteState = dismissReader.snapshot()
    expect(favouriteState.hasFavouriteUnread && favouriteState.total == 2)
    expect(favouriteState.chats.filter { $0.isFavourite == true }.map(\.id) == ["one"])
    expect(menuLines(favouriteState).contains { $0.contains("Favourite") })
    expect(unreadStatusImage(favouriteState)?.isTemplate == false)
    expect(unreadStatusImage(Snapshot(chats: favouriteState.chats, syncOffline: true))?.isTemplate == true)
    try "".write(to: favoritesPath, atomically: true, encoding: .utf8)
    expect(!dismissReader.snapshot().hasFavouriteUnread) // Same unread count, new membership file.
    try "one\n".write(to: favoritesPath, atomically: true, encoding: .utf8)
    let selected = dismissReader.snapshot().chats.first { $0.id == "one" }!
    let cacheBeforeClear = try Data(contentsOf: URL(fileURLWithPath: path))
    try dismissReader.clear(selected)
    expect(dismissReader.snapshot().chats.map { $0.id } == ["two"])
    expect(!dismissReader.snapshot().hasFavouriteUnread)
    expect(unreadStatusColours(dismissReader.snapshot()) == [telegramStatusColour]) // Only Telegram's "two" remains.
    print("PASS: favourite unread badge updates with membership and dismissal; archived and offline states stay normal")
    let wa = UnreadChat(id: "w", name: "W", service: "WhatsApp", count: 1, latest: 1, cachePath: "wa")
    let tg = UnreadChat(id: "t", name: "T", service: "Telegram", count: 2, latest: 2, cachePath: "tg")
    let readTg = UnreadChat(id: "r", name: "R", service: "Telegram", count: 0, latest: 3, cachePath: "tg")
    var favouriteWa = wa; favouriteWa.isFavourite = true
    expect(unreadStatusColours(Snapshot(chats: [])) == nil)
    expect(unreadStatusImage(Snapshot(chats: []))?.isTemplate == true)
    expect(unreadStatusColours(Snapshot(chats: [wa])) == [whatsAppStatusColour])
    expect(unreadStatusColours(Snapshot(chats: [wa, readTg])) == [whatsAppStatusColour]) // Zero-count rows don't count.
    expect(unreadStatusColours(Snapshot(chats: [tg])) == [telegramStatusColour])
    expect(unreadStatusColours(Snapshot(chats: [wa, tg])) == [whatsAppStatusColour, telegramStatusColour])
    expect(unreadStatusImage(Snapshot(chats: [wa, tg]))?.accessibilityDescription == "nchat unread WhatsApp and Telegram messages")
    var favouriteTg = tg; favouriteTg.isFavourite = true
    expect(unreadStatusColours(Snapshot(chats: [favouriteWa, tg])) == [whatsAppStatusColour, telegramStatusColour]) // Service colours stay.
    expect(unreadStatusColours(Snapshot(chats: [favouriteWa])) == [whatsAppStatusColour])
    expect(Snapshot(chats: [favouriteWa, tg]).favouriteUnreadServices == ["WhatsApp"])
    expect(Snapshot(chats: [favouriteWa, favouriteTg]).favouriteUnreadServices == ["WhatsApp", "Telegram"])
    expect(Snapshot(chats: [favouriteWa], syncOffline: true).favouriteUnreadServices.isEmpty)
    expect(favouriteStarCorners(services: ["WhatsApp"], favourites: ["WhatsApp"]) == [.bottomTrailing])
    expect(favouriteStarCorners(services: ["Telegram"], favourites: ["Telegram"]) == [.bottomTrailing])
    expect(favouriteStarCorners(services: ["WhatsApp", "Telegram"], favourites: ["WhatsApp"]) == [.bottomTrailing])
    expect(favouriteStarCorners(services: ["WhatsApp", "Telegram"], favourites: ["Telegram"]) == [.topLeading])
    expect(favouriteStarCorners(services: ["WhatsApp", "Telegram"], favourites: ["WhatsApp", "Telegram"]) == [.bottomTrailing, .topLeading])
    expect(favouriteStarCorners(services: ["WhatsApp", "Telegram"], favourites: []).isEmpty)
    let plainBoth = unreadStatusImage(Snapshot(chats: [wa, tg]))!
    let starredBoth = unreadStatusImage(Snapshot(chats: [wa, favouriteTg]))!
    expect(starredBoth.isTemplate == false && starredBoth.size.width > plainBoth.size.width) // Room for the star.
    expect(starredBoth.accessibilityDescription == "Unread from a favourite Telegram chat")
    expect(unreadStatusImage(Snapshot(chats: [favouriteWa]))?.accessibilityDescription == "Unread from a favourite WhatsApp chat")
    expect(unreadStatusImage(Snapshot(chats: [favouriteWa, favouriteTg]))?.accessibilityDescription == "Unread from favourite WhatsApp and Telegram chats")
    expect(menuLines(Snapshot(chats: [favouriteTg])).prefix(2) == ["Blue · unread messages from Telegram",
        "Amber star · a favourite Telegram chat has unread messages"])
    expect(menuLines(Snapshot(chats: [favouriteWa, favouriteTg])).prefix(2) == ["Green and blue · unread messages from WhatsApp and Telegram",
        "Amber stars · favourite WhatsApp and Telegram chats have unread messages"])
    expect(unreadStatusColours(Snapshot(chats: [wa, tg], syncOffline: true)) == nil)
    expect(unreadStatusColours(Snapshot(chats: [wa], error: "busy")) == nil)
    expect(unreadStatusImage(Snapshot(chats: [tg]))?.isTemplate == false)
    expect(menuLines(Snapshot(chats: [wa])).first == "Green · unread messages from WhatsApp")
    expect(menuLines(Snapshot(chats: [tg])).first == "Blue · unread messages from Telegram")
    expect(menuLines(Snapshot(chats: [wa, tg])).first == "Green and blue · unread messages from WhatsApp and Telegram")
    expect(menuLines(Snapshot(chats: [tg, favouriteWa])) == ["Green and blue · unread messages from WhatsApp and Telegram",
        "Amber star · a favourite WhatsApp chat has unread messages",
        "1 · W — WhatsApp · Favourite", "2 · T — Telegram"]) // Favourites listed first, as in the popover.
    expect(menuLines(Snapshot(chats: [wa, tg], syncOffline: true)).first == "nchat is not running — unread count may be out of date")
    expect(menuLines(Snapshot(chats: [wa], error: "busy")).first == "Cache unavailable — retrying")
    expect(menuLines(Snapshot(chats: [readTg])) == ["0 · R — Telegram"]) // No colour, no legend.
    func hex(_ colour: NSColor, _ name: NSAppearance.Name) -> String {
        var out = ""
        NSAppearance(named: name)!.performAsCurrentDrawingAppearance {
            let c = colour.usingColorSpace(.sRGB)!
            out = String(format: "%02X%02X%02X", Int((c.redComponent * 255).rounded()), Int((c.greenComponent * 255).rounded()), Int((c.blueComponent * 255).rounded()))
        }
        return out
    }
    expect(hex(whatsAppStatusColour, .darkAqua) == "57C485" && hex(whatsAppStatusColour, .aqua) == "1E8A4E")
    expect(hex(telegramStatusColour, .darkAqua) == "7CC4FF" && hex(telegramStatusColour, .aqua) == "1F6FD1")
    expect(hex(favouriteStatusColour, .darkAqua) == "FFC857" && hex(favouriteStatusColour, .aqua) == "A65E00")
    print("PASS: softened status colours resolve to their dark and light values")
    print("PASS: status tooltip names the colour meaning (green, blue, green and blue), then any favourite star by service; per-chat lines follow, favourites first")
    print("PASS: menu-bar icon is green for WhatsApp-only, blue for Telegram-only, a green-and-blue double bubble for both; a favourite adds an amber star on its own service's bubble; empty/offline/error stay plain")
    try expect(dismissReader.preview(selected).isEmpty)
    try expect(Data(contentsOf: URL(fileURLWithPath: path)) == cacheBeforeClear)
    let reopened = Reader(root: root.appendingPathComponent("history").path, checkBackend: false)
    expect(reopened.snapshot().chats.map { $0.id } == ["two"])
    sql("INSERT INTO messages(chatId,id,text,timeSent) VALUES('one','same-time-new','new arrival',3);")
    expect(reopened.snapshot().chats.first { $0.id == "one" }?.count == 1)
    try expect(reopened.preview(selected).map { $0.id } == ["same-time-new"])
    sql("DELETE FROM messages WHERE id='same-time-new';")
    try FileManager.default.removeItem(at: root.appendingPathComponent("widget-dismissed.json"))
    print("PASS: Dismiss persists exact displayed IDs, keeps new arrivals (including equal timestamps), and never changes cache/read flags")
    do {
        let history = root.appendingPathComponent("history").path
        let undoReader = Reader(root: history, checkBackend: false)
        let listed = undoReader.snapshot().chats
        let one = listed.first { $0.id == "one" }!, two = listed.first { $0.id == "two" }!
        let cacheBytes = try Data(contentsOf: URL(fileURLWithPath: path))
        let addedTwo = try undoReader.clear(two)
        let addedOne = try undoReader.clear(one)
        assert(addedOne == Set(one.messageIDs.map { "one\n" + $0 }) && addedTwo == Set(two.messageIDs.map { "two\n" + $0 }))
        try expect(undoReader.clear(one).isEmpty) // Already dismissed: nothing new to undo.
        try undoReader.restore(cachePath: one.cachePath, entries: addedOne)
        assert(undoReader.snapshot().chats.map(\.id) == ["one"]) // Only that dismissal is undone.
        assert(Reader(root: history, checkBackend: false).snapshot().chats.map(\.id) == ["one"]) // Persisted.
        try undoReader.restore(cachePath: two.cachePath, entries: addedTwo)
        assert(undoReader.snapshot().chats.map(\.key) == listed.map(\.key))
        try expect(Data(contentsOf: URL(fileURLWithPath: path)) == cacheBytes)
        try FileManager.default.removeItem(at: root.appendingPathComponent("widget-dismissed.json"))
    }
    print("PASS: Dismiss returns exactly the IDs it added; restore removes only those, persists, and never touches the cache")
    do {
        // Real Dismiss button → MenuBar → Reader → Undo row → Undo → Reader, on the synthetic cache.
        let pipeline = MenuBar(root: root.appendingPathComponent("history").path, diagnosticPath: root.appendingPathComponent("undo-state").path)
        let ui = pipeline.content
        _ = ui.view
        ui.state = pipeline.reader.snapshot()
        let target = ui.state.chats.first { $0.id == "one" }!
        ui.rebuild()
        func waitUntil(_ ready: () -> Bool) {
            let deadline = Date().addingTimeInterval(3)
            while !ready() && Date() < deadline { RunLoop.current.run(until: Date().addingTimeInterval(0.01)) }
            precondition(ready(), "Dismiss pipeline did not finish")
        }
        ui.document.subviews.compactMap { $0 as? ChatActionButton }.first { $0.title == "Dismiss" && $0.chat?.key == target.key }!.performClick(nil)
        waitUntil { !ui.dismissals.isEmpty }
        assert(ui.dismissals.count == 1 && ui.dismissals[0].entries == Set(target.messageIDs.map { "one\n" + $0 }))
        assert(!pipeline.reader.snapshot().chats.contains { $0.key == target.key })
        func labels() -> [String] { ui.document.subviews.compactMap { ($0 as? NSTextField)?.stringValue } }
        ui.rebuild()
        assert(labels().contains("Dismissed Friends 🐢"))
        // Closing and reopening the popover keeps the Undo row within its window.
        pipeline.popoverDidClose(Notification(name: NSPopover.didCloseNotification, object: pipeline.popover))
        ui.rebuild()
        let undo = ui.document.subviews.compactMap { $0 as? UndoButton }.first!
        assert(undo.title == "Undo" && undo.isEnabled && undo.frame.maxX <= 454)
        undo.performClick(nil)
        ui.undoDismiss(undo) // Busy: no second restore.
        waitUntil { ui.dismissals.isEmpty }
        assert(pipeline.reader.snapshot().chats.contains { $0.key == target.key })
        // Expiry: rows vanish after the window, and late clicks restore nothing.
        var restores = 0
        ui.onUndoDismiss = { _ in restores += 1 }
        ui.didDismiss(target, entries: ["one\nx"], now: Date().addingTimeInterval(-11))
        ui.rebuild()
        assert(ui.document.subviews.compactMap { $0 as? UndoButton }.isEmpty)
        ui.pruneDismissals()
        assert(ui.dismissals.isEmpty && restores == 0)
        let now = Date()
        ui.didDismiss(target, entries: ["one\na"], now: now.addingTimeInterval(-3))
        let first = ui.dismissals[0]
        ui.didDismiss(target, entries: ["one\nb"], now: now)
        let second = ui.dismissals[0]
        assert(ui.dismissals.count == 2 && first.id != second.id && first.expires < second.expires)
        assert(first.entries == ["one\na"] && second.entries == ["one\nb"])
        ui.didDismiss(target, entries: []) // Nothing new: no extra row.
        assert(ui.dismissals.count == 2)
        ui.onUndoDismiss = { dismissal in
            assert(dismissal.id == second.id && dismissal.entries == ["one\nb"])
            restores += 1
        }
        ui.document.subviews.compactMap { $0 as? UndoButton }.first { $0.dismissal == second.id }!.performClick(nil)
        ui.completeUndo(second.id, error: nil)
        assert(restores == 1 && ui.dismissals.map(\.id) == [first.id] && ui.dismissals[0].expires == first.expires)
        print("PASS: Undo of a second dismissal in the same chat leaves the first dismissal and deadline intact")
        ui.completeUndo(ui.dismissals[0].id, error: "Couldn't undo. Please retry.")
        ui.rebuild()
        assert(labels().contains("Couldn't undo. Please retry.") && ui.dismissals.count == 1)
        ui.replyChat = target
        ui.latestSend[target.key] = UUID()
        ui.dismissFailed(target, error: "Couldn't save the dismissal. Please retry.", sendID: ui.latestSend[target.key])
        assert(ui.sendStatuses[target.key] == "Submitted to Telegram. Not dismissed: Couldn't save the dismissal. Please retry.")
        ui.replyChat = nil
        try? FileManager.default.removeItem(at: root.appendingPathComponent("widget-dismissed.json"))
    }
    print("PASS: Dismiss → \"Dismissed <Name> · Undo\" row restores exactly those IDs, survives the popover closing, ignores double clicks and expires after 10 s")
    for service in ["Telegram", "WhatsApp"] {
        let muteCache = try Cache(path: path, service: service)
        try expect(muteCache.rows().count == 2)
        sql("UPDATE chats2 SET isMuted=1 WHERE id='one';")
        let unmutedRows = try muteCache.rows()
        assert(unmutedRows.map { $0.id } == ["two"] && Snapshot(chats: unmutedRows).total == 1)
        try expect(muteCache.preview(chatID: "one").isEmpty)
        sql("UPDATE chats2 SET isMuted=1 WHERE id='two';")
        try expect(muteCache.rows().isEmpty)
        sql("UPDATE chats2 SET isMuted=0 WHERE id IN ('one','two');")
        try expect(muteCache.rows().count == 2)
        try expect(muteCache.preview(chatID: "one").count == 1)
    }
    print("PASS: Telegram/WhatsApp muted chats excluded from list, count and previews; live mute/unmute refreshes without marking read")
    for service in ["Telegram", "WhatsApp"] {
        let missingSettingsCache = try Cache(path: path, service: service)
        sql("DELETE FROM chats2 WHERE id='one';")
        let unknownVisible = service == "Telegram" ? 0 : 1
        try expect(missingSettingsCache.rows().count == 1 + unknownVisible)
        try expect(missingSettingsCache.preview(chatID: "one").count == unknownVisible)
        sql("INSERT INTO chats2(id,isMuted,isArchived) VALUES('one',0,NULL);")
        try expect(missingSettingsCache.rows().count == 1 + unknownVisible)
        try expect(missingSettingsCache.preview(chatID: "one").count == unknownVisible)
        sql("DELETE FROM chats2 WHERE id='one';")
        sql("INSERT INTO chats2(id,isMuted) VALUES('one',1);")
        try expect(missingSettingsCache.rows().map { $0.id } == ["two"])
        try expect(missingSettingsCache.preview(chatID: "one").isEmpty)
        sql("UPDATE chats2 SET isMuted=0,isArchived=1 WHERE id='one';")
        try expect(missingSettingsCache.preview(chatID: "one").isEmpty)
        try expect(missingSettingsCache.rows().map { $0.id } == ["two"])
        sql("UPDATE chats2 SET isArchived=0 WHERE id='one';")
        try expect(missingSettingsCache.rows().count == 2)
    }
    print("PASS: unknown Telegram settings wait for sync; archive/unarchive and mute updates refresh lists and previews; WhatsApp missing-row behavior preserved")
    sql("INSERT INTO contacts2 VALUES('alice','Alice 🐢'); UPDATE messages SET senderId='alice' WHERE chatId='one';")
    let beforePreview = try cache.rows()
    let bytesBeforePreview = try Data(contentsOf: URL(fileURLWithPath: path))
    let messages = try cache.preview(chatID: "one")
    try expect(Data(contentsOf: URL(fileURLWithPath: path)) == bytesBeforePreview)
    assert(messages.count == 1 && messages.first?.time == 3)
    assert(messages.first?.sender == "Alice 🐢")
    try expect(cache.rows() == beforePreview) // Preview must not change unread state.
    try expect(cache.preview(chatID: "one' OR 1=1 --").isEmpty) // Chat IDs are bound, not SQL.
    try expect(cache.preview(chatID: "missing").isEmpty)
    assert(clean("A\nB") == "A B")
    assert(messageDate(1_000).timeIntervalSince1970 == 1)
    try expect(cache.preview(chatID: "events").isEmpty)
    try expect(cache.preview(chatID: "archive").isEmpty)
    try expect(cache.preview(chatID: "status@broadcast").isEmpty)
    sql("INSERT INTO messages(chatId,id,text,isOutgoing,timeSent) VALUES('two','sent','outgoing',1,20);")
    try expect(cache.preview(chatID: "two").count == 1) // No outgoing or already-read messages.
    try expect(cache.rows().map { $0.count } == rows.map { $0.count }) // Sending does not erase incoming unread.
    sql("UPDATE messages SET isRead=1 WHERE chatId='two' AND id='new';")
    rows = try cache.rows(); assert(rows.count == 1 && rows[0].id == "one")
    sql("UPDATE messages SET isDeleted=1 WHERE chatId='one' AND id='new';")
    try expect(cache.preview(chatID: "one").isEmpty)
    try expect(cache.rows().isEmpty)
    sql("INSERT INTO messages(chatId,id,text,timeSent) VALUES('one','ordinary','[Left] literally means left',30);")
    try expect(cache.rows().count == 1) // Only exact service-event forms are suppressed.
    sql("UPDATE messages SET isRead=1 WHERE id='ordinary';")
    try expect(cache.rows().isEmpty)
    assert(menuLines(Snapshot()) == ["No unread messages"])
    assert(Snapshot(error: "busy").title == "nchat ?")
    let offlineReader = Reader(root: root.appendingPathComponent("history").path)
    assert(offlineReader.snapshot().syncOffline)
    assert(offlineReader.snapshot().title == "nchat offline")
    assert(!menuLines(offlineReader.snapshot()).contains("No unread messages"))
    let markerDirectory = root.appendingPathComponent("widget-replies")
    try FileManager.default.createDirectory(at: markerDirectory, withIntermediateDirectories: true)
    let marker = markerDirectory.appendingPathComponent("server").path
    for value in ["invalid", "2147483647 " + String(repeating: "a", count: 32), "\(getpid()) " + String(repeating: "a", count: 32)] {
        try WidgetReplyBridge.writeRequest(value, path: marker)
        assert(offlineReader.snapshot().syncOffline) // Missing/dead/reused PID is not a live nchat.
    }
    assert(!Reader(root: root.appendingPathComponent("history").path, checkBackend: false).snapshot().syncOffline)
    assert(Reader(root: root.appendingPathComponent("missing").path).snapshot().error != nil)
    sql("INSERT INTO chats2(id) VALUES('long'); WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<220) INSERT INTO messages(chatId,id,text,timeSent,isRead) SELECT 'long',printf('%03d',x),'message',x,0 FROM n;")
    let limited = try cache.preview(chatID: "long")
    assert(limited.count == 200 && limited.first?.time == 21 && limited.last?.time == 220)
    let expired = try Cache(path: path, service: "WhatsApp", readTimeout: 0)
    do { _ = try expired.rows(); assertionFailure("Expired query budget must interrupt") }
    catch { assert(String(describing: error) == "interrupted") }
    do { _ = try expired.preview(chatID: "long"); assertionFailure("Expired preview budget must interrupt") }
    catch { assert(String(describing: error) == "interrupted") }
    try expect(cache.preview(chatID: "long").count == 200)
    assert(offlineReader.snapshot().total == 220) // Retain cached unread messages while offline.
    print("PASS: list and preview deadlines still interrupt; subsequent normal reads succeed")
    do {
        // Preparing writes is allowed by SQLite, executing them must be rejected.
        let write = try cache.prepare("UPDATE messages SET isRead=1")
        defer { sqlite3_finalize(write) }
        assert(sqlite3_step(write) == SQLITE_READONLY)
    }
    sql("DROP TABLE messages;")
    do { _ = try cache.rows(); assertionFailure("Missing schema must fail") } catch { }
    do { _ = try cache.preview(chatID: "one"); assertionFailure("Preview schema errors must surface") } catch { }
    // Construct the real native view without activating it or opening a window.
    _ = NSApplication.shared
    let controller = UnreadPopoverController()
    let fixture = demoSnapshot()
    controller.state = fixture
    controller.rebuild()
    let collapsedHeight = controller.targetContentSize.height
    let chat = fixture.chats[1]
    controller.expanded.insert(chat.key)
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    controller.view.layoutSubtreeIfNeeded()
    assert(!controller.backButton.isHidden && controller.backButton.superview === controller.header)
    assert(controller.options.itemTitles.contains("Quit nchat Unread"))
    assert(!controller.document.subviews.compactMap { $0 as? NSButton }.contains { $0.title == "Quit nchat Unread" })
    var closedByButton = false
    controller.onClose = { closedByButton = true }
    controller.closeButton.performClick(nil)
    assert(closedByButton)
    assert(controller.view.hitTest(controller.closeButton.convert(NSPoint(x: controller.closeButton.bounds.midX, y: controller.closeButton.bounds.midY), to: controller.view.superview)) === controller.closeButton)
    assert(controller.header.frame.maxY == controller.scroll.frame.minY)
    assert(controller.document.subviews.filter { $0 is MessageCard }.count == demoMessages().count)
    assert(controller.scroll.contentView.bounds.origin.y == 0)
    assert(controller.targetContentSize.height > collapsedHeight)
    let afterText = controller.document.frame.height
    let testImage = NSImage(size: NSSize(width: 600, height: 400))
    controller.previews[chat.key]![2].image = testImage
    controller.rebuild()
    assert(controller.document.frame.height > afterText)
    let photo = controller.document.subviews.compactMap { $0 as? ImageButton }.first!
    assert(abs(photo.frame.width / photo.frame.height - 1.5) < 0.001)
    controller.previews[chat.key]![2].image = NSImage(size: NSSize(width: 400, height: 800))
    controller.rebuild()
    let portrait = controller.document.subviews.compactMap { $0 as? ImageButton }.first!
    assert(abs(portrait.frame.width / portrait.frame.height - 0.5) < 0.001)
    let caption = String(repeating: "A longer caption should wrap above the image, not leave unused space. ", count: 5)
    controller.previews[chat.key] = [PreviewMessage(sender: "Jamie", text: caption, time: 1000, attachment: true, image: testImage)]
    controller.rebuild()
    let captionField = controller.document.subviews.compactMap { $0 as? NSTextField }.first { $0.stringValue == caption }!
    let captionPhoto = controller.document.subviews.compactMap { $0 as? ImageButton }.first!
    assert(captionField.lineBreakMode == .byWordWrapping && captionField.maximumNumberOfLines == 0)
    assert(captionField.isSelectable && !captionField.cell!.truncatesLastVisibleLine)
    assert(captionField.frame.height > 60)
    assert(abs(captionPhoto.frame.minY - captionField.frame.maxY - 8) < 0.001)
    let webLink = "https://example.org/path/to/a/long/link?one=1&two=2"
    let linkedText = "See \(webLink) for details."
    controller.previews[chat.key] = [PreviewMessage(sender: "Jamie", text: linkedText, time: 1000, attachment: false)]
    controller.rebuild()
    let linkedField = controller.document.subviews.compactMap { $0 as? NSTextField }.first { $0.stringValue == linkedText }!
    let linkIndex = (linkedText as NSString).range(of: webLink).location
    assert(linkedField.isSelectable && linkedField.allowsEditingTextAttributes)
    assert((linkedField.attributedStringValue.attribute(.link, at: linkIndex, effectiveRange: nil) as? URL)?.absoluteString == webLink)
    assert((linkedField.attributedStringValue.attribute(.paragraphStyle, at: linkIndex, effectiveRange: nil) as? NSParagraphStyle)?.lineBreakMode == .byWordWrapping)
    controller.previews[chat.key] = (0..<200).map { _ in PreviewMessage(sender: "Long name 🐢", text: String(repeating: "Wrapped message ", count: 40), time: 1000, attachment: false) }
    controller.rebuild()
    assert(controller.targetContentSize.height == controller.maxHeight)
    assert(controller.document.frame.height > controller.maxHeight)
    controller.scroll.contentView.scroll(to: NSPoint(x: 0, y: 1000))
    assert(controller.backButton.frame.maxY < controller.scroll.frame.minY) // Pinned header, outside the scrolling messages.
    assert(controller.view.bounds.contains(controller.backButton.frame))
    let origin = controller.view.bounds.origin
    controller.revealChat(chat)
    assert(controller.view.bounds.origin == origin)
    assert(controller.view.hitTest(controller.backButton.convert(NSPoint(x: controller.backButton.bounds.midX, y: controller.backButton.bounds.midY), to: controller.view.superview)) === controller.backButton)
    var collapsed = false
    controller.onCollapse = { collapsed = true }
    controller.backButton.performClick(nil)
    assert(collapsed)
    collapsed = false
    controller.cancelOperation(nil)
    assert(collapsed) // Escape backs out of expanded messages before closing.
    controller.expanded.removeAll()
    controller.rebuild()
    assert(controller.targetContentSize.height == collapsedHeight)
    assert(controller.backButton.isHidden)
    var clicked = false
    controller.onToggle = { clicked = $0.key == fixture.chats[0].key }
    let button = controller.document.subviews.compactMap { $0 as? ChatButton }.first!
    button.performClick(nil)
    assert(clicked)
    var cleared: String?, marked: String?
    controller.onClear = { cleared = $0.chat.key }
    controller.onMarkRead = { marked = $0.chat.key }
    let actions = controller.document.subviews.compactMap { $0 as? ChatActionButton }
    assert(actions.count == fixture.chats.count && actions.allSatisfy { $0.title == "Dismiss" }) // No one-click receipts on rows.
    let clearControl = actions.first { $0.chat?.key == fixture.chats[0].key }!
    assert(clearControl.toolTip == "Hide these notifications from the widget. Messages stay unread in the app.")
    assert(controller.document.hitTest(NSPoint(x: clearControl.frame.midX, y: clearControl.frame.midY)) === clearControl)
    clearControl.performClick(nil)
    assert(cleared == fixture.chats[0].key && marked == nil)
    assert(controller.dismissing[fixture.chats[0].key] != nil)
    controller.completeDismiss(controller.dismissing[fixture.chats[0].key]!, error: "Synthetic")
    controller.actionErrors.removeAll()
    controller.markingRead[fixture.chats[0].key] = WidgetAction(chat: fixture.chats[0], sendID: nil)
    controller.rebuild()
    assert(controller.document.subviews.compactMap { $0 as? ChatActionButton }.filter { $0.chat?.key == fixture.chats[0].key }.allSatisfy { !$0.isEnabled })
    controller.markingRead.removeAll()
    controller.state = Snapshot(chats: fixture.chats, syncOffline: true)
    controller.rebuild()
    assert(controller.document.subviews.compactMap { $0 as? ChatActionButton }.allSatisfy { $0.title == "Dismiss" && $0.isEnabled })
    controller.state = fixture
    controller.rebuild()
    print("PASS: collapsed rows offer only Dismiss (receipt-free, also offline), which hits the correct chat; duplicate actions disabled while pending")
    do {
        func rows(_ ui: UnreadPopoverController) -> [ChatButton] {
            ui.document.subviews.compactMap { $0 as? ChatButton }.filter { $0.action == #selector(UnreadPopoverController.toggle(_:)) }
        }
        func headings(_ ui: UnreadPopoverController) -> [String] {
            ui.document.subviews.compactMap { ($0 as? NSTextField)?.stringValue }.filter { ["★ Favourites", "Other chats"].contains($0) }
        }
        let ui = UnreadPopoverController()
        var pinned = demoSnapshot()
        pinned.chats[2].isFavourite = true // Sam (older) and Alex (oldest) are favourites.
        pinned.chats[3].isFavourite = true
        ui.state = pinned
        ui.rebuild()
        assert(rows(ui).map { $0.chat!.id } == ["sam", "alex", "family", "study"])
        assert(headings(ui) == ["★ Favourites", "Other chats"])
        let favouriteHeading = ui.document.subviews.compactMap { $0 as? NSTextField }.first { $0.stringValue == "★ Favourites" }!
        let otherHeading = ui.document.subviews.compactMap { $0 as? NSTextField }.first { $0.stringValue == "Other chats" }!
        assert(favouriteHeading.frame.maxY <= rows(ui)[0].frame.minY && rows(ui)[1].frame.maxY < otherHeading.frame.minY &&
               otherHeading.frame.maxY <= rows(ui)[2].frame.minY)
        for row in rows(ui) {
            let favourite = row.chat!.isFavourite == true
            let stars = row.subviews.compactMap { $0 as? NSImageView }.filter { $0.contentTintColor == favouriteStatusColour }
            assert(stars.count == (favourite ? 1 : 0))
            assert(row.accessibilityLabel()!.contains("Favourite") == favourite)
            if let star = stars.first {
                let name = row.subviews.compactMap { $0 as? NSTextField }.first!
                assert(star.frame.minX >= name.frame.maxX && star.frame.maxX < row.bounds.width - 100) // Beside the name, clear of the age.
            }
        }
        pinned.chats = pinned.chats.map { var chat = $0; chat.isFavourite = true; return chat }
        ui.state = pinned; ui.rebuild()
        assert(headings(ui) == ["★ Favourites"] && rows(ui).map { $0.chat!.id } == ["family", "study", "sam", "alex"])
        ui.state = demoSnapshot(); ui.rebuild()
        assert(headings(ui).isEmpty && rows(ui).map { $0.chat!.id } == ["family", "study", "sam", "alex"])
        var long = demoSnapshot()
        long.chats[0] = UnreadChat(id: "long", name: String(repeating: "Very long favourite name ", count: 4), service: "WhatsApp",
                                   count: 1, latest: long.chats[0].latest, cachePath: "demo-wa", isFavourite: true)
        ui.state = long; ui.rebuild()
        let longRow = rows(ui)[0]
        let longStar = longRow.subviews.compactMap { $0 as? NSImageView }.first { $0.contentTintColor == favouriteStatusColour }!
        let ageLabel = longRow.subviews.compactMap { $0 as? NSTextField }.first { $0.frame.minX > 300 }!
        assert(longStar.frame.maxX < ageLabel.frame.minX) // Truncated name keeps its star visible.
    }
    do {
        let window = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 454, height: 700),
                              styleMask: [.borderless], backing: .buffered, defer: false)
        window.isReleasedWhenClosed = false
        let ui = UnreadPopoverController()
        window.contentView = ui.view
        let now = Date()
        let fresh = UnreadChat(id: "fresh", name: "Fresh", service: "WhatsApp", count: 1,
                               latest: Int64(now.timeIntervalSince1970 * 1000) - 10_000, cachePath: "demo-wa", messageIDs: ["f"])
        ui.state = Snapshot(chats: [fresh])
        ui.expanded = [fresh.key]
        ui.previews[fresh.key] = demoMessages()
        ui.rebuild()
        ui.beginReply(ui.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!)
        ui.replyField.string = "Half-typed draft"
        ui.replyField.setSelectedRange(NSRange(location: 5, length: 5))
        let ageField = ui.ageLabels[0].field
        assert(ageField.stringValue == "now")
        let before = ui.document.subviews
        ui.refreshAges(now: now.addingTimeInterval(5 * 60))
        assert(ageField.stringValue == "5m" && ui.ageLabels[0].field === ageField)
        assert(ui.document.subviews.count == before.count && zip(ui.document.subviews, before).allSatisfy { $0 === $1 }) // No rebuild.
        assert(ui.replyField.string == "Half-typed draft" && ui.replyField.selectedRange() == NSRange(location: 5, length: 5))
        assert(window.firstResponder === ui.replyField)
        ui.refreshAges(now: now.addingTimeInterval(3 * 3600))
        assert(ageField.stringValue == "3h")
        ui.refreshAges(now: now.addingTimeInterval(2 * 86400))
        assert(ageField.stringValue == "2d")
        assert(relativeAge(fresh.latest, now: now.addingTimeInterval(-60)) == "now") // Clock skew never shows a negative age.
        window.contentView = nil
        window.close()
    }
    print("PASS: relative ages refresh in place (now → 5m → 3h → 2d) without rebuilding the list or disturbing the composer, its draft, selection or focus")
    do {
        let ui = UnreadPopoverController()
        let cached = Snapshot(chats: [chat], syncOffline: true)
        func checkLayout(_ state: Snapshot, expanded: Bool = false, showsNote: Bool) {
            ui.state = state
            ui.expanded = expanded ? [chat.key] : []
            ui.rebuild()
            ui.view.layoutSubtreeIfNeeded()
            assert(ui.header.frame.height == 46 && ui.heading.frame.minY == 14 && ui.heading.frame.height == 20)
            assert(ui.header.subviews.compactMap { $0 as? NSTextField } == [ui.heading])
            assert(ui.heading.frame.maxX <= ui.options.frame.minX && (!expanded || ui.heading.frame.minX >= ui.backButton.frame.maxX))
            assert(ui.targetContentSize.height == min(ui.maxHeight, ui.header.frame.height + ui.document.frame.height))
            let note = ui.receiptNote
            guard showsNote else {
                assert(note.superview == nil)
                return
            }
            assert(note.superview === ui.document && note.stringValue == "Previewing sends no read receipts" && !note.isHidden)
            assert(ui.document.subviews.allSatisfy { $0 === note || $0.frame.maxY <= note.frame.minY })
            assert(note.frame.maxY + 8 == ui.document.frame.height)
            assert(note.alignment == .center && note.frame.midX == ui.document.bounds.midX)
            assert(note.font!.pointSize < ui.heading.font!.pointSize && note.textColor == .secondaryLabelColor)
            let needed = ceil((note.stringValue as NSString).size(withAttributes: [.font: note.font!]).width)
            assert(note.frame.width >= needed) // Never truncated at the fixed popover width.
        }
        checkLayout(fixture, showsNote: true)
        checkLayout(Snapshot(), showsNote: false)
        assert(ui.heading.stringValue == "Unread · 0")
        checkLayout(Snapshot(error: "busy"), showsNote: false)
        checkLayout(Snapshot(syncOffline: true), showsNote: false)
        checkLayout(cached, showsNote: true)
        checkLayout(fixture, expanded: true, showsNote: false) // Loading preview.
        ui.errors[chat.key] = "Preview unavailable"
        checkLayout(fixture, expanded: true, showsNote: false)
        ui.errors.removeAll()
        ui.previews[chat.key] = demoMessages()
        checkLayout(fixture, expanded: true, showsNote: true)
        checkLayout(cached, expanded: true, showsNote: true)
    }
    print("PASS: single-line header and centred read-receipt caption below unread chats, including cached rows, omitted when empty, loading or unavailable")
    print("PASS: favourites pinned under \"★ Favourites\" then \"Other chats\", newest first in each; headings omitted when empty or when there are no favourites; ★ beside the name and \"Favourite\" in the VoiceOver label")
    var closed = false
    controller.onClose = { closed = true }
    controller.cancelOperation(nil)
    assert(closed)
    controller.state = Snapshot()
    controller.rebuild()
    assert(controller.document.subviews.compactMap { $0 as? ChatButton }.isEmpty)
    assert(decodedFilePath("0,,zz,xx") == nil)
    assert(decodedFilePath("0,,2f746d702f612e706e67,") == "/tmp/a.png")
    assert(cachedThumbnail("0,,2f746d702f612e706e67,", cacheRoot: root.path) == nil)
    let photoURL = root.appendingPathComponent("orientation.jpg")
    let context = CGContext(data: nil, width: 1200, height: 800, bitsPerComponent: 8, bytesPerRow: 0,
        space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!
    context.setFillColor(NSColor.systemTeal.cgColor)
    context.fill(CGRect(x: 0, y: 0, width: 1200, height: 800))
    let destination = CGImageDestinationCreateWithURL(photoURL as CFURL, "public.jpeg" as CFString, 1, nil)!
    CGImageDestinationAddImage(destination, context.makeImage()!, [kCGImagePropertyOrientation: 6] as CFDictionary)
    assert(CGImageDestinationFinalize(destination))
    func fileInfo(_ path: String) -> String { "0,," + path.utf8.map { String(format: "%02x", $0) }.joined() + "," }
    let thumb = cachedThumbnail(fileInfo(photoURL.path), cacheRoot: root.path)!
    assert(abs(thumb.size.width / thumb.size.height - 2.0 / 3.0) < 0.01) // EXIF rotation respected.
    assert(max(thumb.size.width, thumb.size.height) <= 640)
    assert(cachedThumbnail(fileInfo(photoURL.path), cacheRoot: root.appendingPathComponent("elsewhere").path) == nil)
    let emptyURL = root.appendingPathComponent("broken.jpg")
    try Data("not an image".utf8).write(to: emptyURL)
    assert(cachedThumbnail(fileInfo(emptyURL.path), cacheRoot: root.path) == nil)
    // Cache -> real native button -> original URL, without launching an app or
    // touching message read flags. The source is larger than the 640px thumbnail.
    sql("CREATE TABLE messages(chatId TEXT, id TEXT, senderId TEXT, fileInfo TEXT, text TEXT, isOutgoing INT DEFAULT 0, isRead INT DEFAULT 0, isDeleted INT DEFAULT 0, timeSent INT);")
    sql("INSERT INTO messages(chatId,id,fileInfo,text,timeSent) VALUES('one','photo','\(fileInfo(photoURL.path))','Full image',100);")
    let fullMessages = try cache.preview(chatID: "one")
    assert(fullMessages.count == 1 && fullMessages[0].imageURL == photoURL)
    let hiddenStatus = "Hidden · Ctrl+V in nchat to view"
    let markedInfo = fileInfo(photoURL.path) + ",31\n" // Actual C++ serialization ends with a newline.
    assert(isViewOnce(markedInfo) && !isViewOnce(fileInfo(photoURL.path)))
    assert(!isViewOnce(fileInfo(photoURL.path) + ",30"))
    assert(cachedThumbnail(markedInfo, cacheRoot: root.path) == nil)
    let remoteInfo = "0," + Data("fixture-image-id".utf8).map { String(format: "%02x", $0) }.joined() + "," +
        Data(root.appendingPathComponent("uncached.png").path.utf8).map { String(format: "%02x", $0) }.joined() + "," +
        Data("image/png".utf8).map { String(format: "%02x", $0) }.joined()
    sql("INSERT INTO chats2(id) VALUES('view-once');")
    for (index, fixture) in [(markedInfo, "Flagged photo"), (remoteInfo + ",31", "Uncached flagged photo"),
                              (fileInfo(photoURL.path), "[View once] [Photo]"),
                              (fileInfo(photoURL.path), "[View-once photo]"),
                              (remoteInfo, "Normal uncached photo")].enumerated() {
        sql("INSERT INTO messages(chatId,id,fileInfo,text,timeSent) VALUES('view-once','\(index)','\(fixture.0)','\(fixture.1)',\(index + 200));")
    }
    var protectedMessages = try cache.preview(chatID: "view-once")
    assert(protectedMessages.count == 5)
    for message in protectedMessages.prefix(4) {
        assert(message.isViewOnce && message.text == "View-once photo" && message.attachmentStatus == hiddenStatus)
        assert(message.image == nil && message.imageURL == nil && !message.needsDownload)
    }
    assert(!protectedMessages[4].isViewOnce && protectedMessages[4].needsDownload)
    sql("INSERT INTO messages(chatId,id,fileInfo,text,timeSent) VALUES('view-once','voice','','[View-once voice note]',300);")
    let protectedVoice = try cache.preview(chatID: "view-once").last!
    assert(protectedVoice.isViewOnce && protectedVoice.text == "View-once attachment" &&
        protectedVoice.image == nil && !protectedVoice.needsDownload && protectedVoice.attachmentStatus == hiddenStatus)
    // Rendering also rejects an accidentally retained old thumbnail; there is
    // no image button or alternate reveal action in the widget.
    protectedMessages.removeLast()
    protectedMessages[0].image = thumb
    protectedMessages[0].imageURL = photoURL
    let hiddenController = UnreadPopoverController()
    let protectedChat = UnreadChat(id: "view-once", name: "Protected fixture", service: "Telegram", count: 4,
        latest: 203, cachePath: path)
    hiddenController.state = Snapshot(chats: [protectedChat])
    hiddenController.expanded = [protectedChat.key]
    hiddenController.previews[protectedChat.key] = protectedMessages
    hiddenController.rebuild()
    assert(hiddenController.document.subviews.compactMap { $0 as? ImageButton }.isEmpty)
    assert(hiddenController.document.subviews.compactMap { $0 as? NSTextField }.contains { $0.stringValue == hiddenStatus })
    print("PASS: view-once flags and legacy labels hide cached/uncached thumbnails and automatic requests; widget exposes only Ctrl+V guidance")
    let imageChat = UnreadChat(id: "one", name: "Image test", service: "Telegram", count: 1, latest: 100, cachePath: path)
    controller.state = Snapshot(chats: [imageChat])
    controller.expanded = [imageChat.key]
    controller.previews[imageChat.key] = fullMessages
    controller.rebuild()
    let imageButton = controller.document.subviews.compactMap { $0 as? ImageButton }.first!
    assert(imageButton.isEnabled && imageButton.action == #selector(UnreadPopoverController.openImage(_:)))
    let hit = controller.document.hitTest(NSPoint(x: imageButton.frame.midX, y: imageButton.frame.midY))
    assert(hit === imageButton)
    let originalBytes = try Data(contentsOf: photoURL)
    let databaseBytes = try Data(contentsOf: URL(fileURLWithPath: path))
    var opened: [URL] = []
    var imageErrors = 0
    controller.onOpenImage = { opened.append($0) }
    controller.onImageOpenError = { _ in imageErrors += 1 }
    imageButton.performClick(nil)
    assert(opened == [photoURL.resolvingSymlinksInPath()])
    let fullSource = CGImageSourceCreateWithURL(opened[0] as CFURL, nil)!
    let fullProperties = CGImageSourceCopyPropertiesAtIndex(fullSource, 0, nil)! as NSDictionary
    assert(fullProperties[kCGImagePropertyPixelWidth] as? Int == 1200)
    assert(fullProperties[kCGImagePropertyPixelHeight] as? Int == 800)
    try expect(Data(contentsOf: photoURL) == originalBytes)
    try expect(Data(contentsOf: URL(fileURLWithPath: path)) == databaseBytes)
    assert(NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.apple.Preview") != nil)
    imageButton.imageURL = emptyURL
    imageButton.performClick(nil)
    imageButton.imageURL = root.appendingPathComponent("missing.jpg")
    imageButton.performClick(nil)
    assert(opened.count == 1 && imageErrors == 2)
    let restricted = root.appendingPathComponent("restricted")
    try FileManager.default.createDirectory(at: restricted, withIntermediateDirectories: true)
    let link = restricted.appendingPathComponent("outside.jpg")
    try FileManager.default.createSymbolicLink(at: link, withDestinationURL: photoURL)
    assert(cachedImageURL(link, cacheRoot: restricted.path) == nil)
    assert(cachedImageURL(URL(string: "https://example.com/image.jpg")!, cacheRoot: root.path) == nil)
    print("PASS: native image click opens original 1200×800 file, not thumbnail; cache unchanged; missing/corrupt/outside files rejected; Preview available")
    for service in ["WhatsApp", "Telegram", "both"] {
        controller.state = demoSnapshot(service)
        controller.rebuild()
        assert(controller.document.subviews.compactMap { $0 as? ChatButton }.count == (service == "both" ? 4 : 2))
        assert(controller.state.total == (service == "WhatsApp" ? 4 : service == "Telegram" ? 5 : 9))
        for button in controller.document.subviews.compactMap({ $0 as? ChatButton }) {
            let labels = button.subviews.compactMap { $0 as? NSTextField }
            assert(labels[0].frame.maxY <= labels[1].frame.minY)
            assert(labels.allSatisfy { $0.frame.maxX <= button.bounds.width })
        }
    }
    controller.state = fixture
    controller.expanded = [chat.key]
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    let reply = controller.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!
    var sends = 0
    controller.onSend = { selected, reference, text in
        assert(selected.key == chat.key && reference == "demo3" && text.contains("Draft 🐢"))
        sends += 1
        controller.sending.insert(selected.key)
        controller.updateComposer()
    }
    reply.performClick(nil)
    assert(controller.replyChat?.key == chat.key && sends == 0 && !controller.sendButton.isEnabled)
    controller.replyField.string = "Draft 🐢"
    controller.replyField.insertNewline(nil)
    controller.textDidChange(Notification(name: NSText.didChangeNotification))
    assert(sends == 0 && controller.sendButton.isEnabled) // Enter cannot send.
    let draft = controller.replyField.string
    controller.state = Snapshot() // Read on another device during composition.
    controller.rebuild()
    assert(controller.replyField.string == draft && controller.replyChat?.key == chat.key)
    controller.sendButton.performClick(nil)
    controller.sendButton.performClick(nil)
    assert(sends == 1 && !controller.sendButton.isEnabled)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: draft, outcome: .failed("Test failure"))
    assert(controller.replyField.string == draft && controller.sendButton.isEnabled)
    controller.submitReply(.send)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: draft, outcome: .unknown)
    assert(!controller.sendButton.isEnabled && controller.replyField.string == draft)
    controller.unconfirmedTexts.removeAll()
    controller.updateComposer()
    controller.submitReply(.send)
    controller.replyField.string = "A different draft"
    controller.textDidChange(Notification(name: NSText.didChangeNotification))
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: draft, outcome: .accepted)
    assert(controller.replyField.string == "A different draft") // A late ack cannot erase newer typing.
    controller.closeComposer()
    assert(controller.drafts[chat.key] == "A different draft")
    let resume = controller.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title.hasPrefix("Resume draft to") }!
    assert(resume.title == "Resume draft to \(chat.name) · \(chat.service)" && resume.isBordered && resume.bezelStyle == .rounded)
    assert(resume.frame.maxX <= 454 - 16)
    var quitPrompts: [Int] = [], quits = 0, allowQuit = false
    controller.confirmQuitWithDrafts = { quitPrompts.append($0); return allowQuit }
    controller.onQuit = { quits += 1 }
    controller.quitApp()
    assert(quitPrompts == [1] && quits == 0) // Cancel keeps the widget and its draft.
    allowQuit = true
    controller.quitApp()
    assert(quitPrompts == [1, 1] && quits == 1)
    resume.performClick(nil)
    assert(controller.replyTitle.stringValue == "Message \(chat.name) · \(chat.service)")
    assert(controller.closeReplyButton.toolTip == "Close and keep draft")
    assert(controller.replyField.string == "A different draft")
    controller.onSend = { _, _, _ in }
    controller.submitReply(.send)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "A different draft", outcome: .accepted)
    assert(controller.replyField.string.isEmpty && controller.drafts[chat.key] == "")
    quitPrompts.removeAll(); quits = 0
    controller.quitApp()
    assert(quitPrompts.isEmpty && quits == 1) // No unsent drafts: quit without asking.
    controller.onQuit = nil
    print("PASS: Message… composer naming, × tooltip, bordered Resume draft rows; Quit asks only when an unsent draft exists and Cancel keeps it")
    let keyboardWindow = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 454, height: 300),
                                  styleMask: [.borderless], backing: .buffered, defer: false)
    keyboardWindow.isReleasedWhenClosed = false
    keyboardWindow.contentView = controller.view
    assert(keyboardWindow.makeFirstResponder(controller.replyField))
    var keyboardSends = 0
    var readTargets: [String] = []
    controller.onSend = { selected, reference, text in
        assert(selected.key == chat.key && reference == "demo3" && text == "Keyboard draft 🐢")
        keyboardSends += 1
    }
    controller.onMarkRead = { readTargets.append($0.chat.key) }
    func key(_ flags: NSEvent.ModifierFlags, repeated: Bool = false, characters: String = "\r", code: UInt16 = 36) -> Bool {
        let event = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: flags,
            timestamp: 0, windowNumber: keyboardWindow.windowNumber, context: nil,
            characters: characters, charactersIgnoringModifiers: characters, isARepeat: repeated, keyCode: code)!
        return keyboardWindow.performKeyEquivalent(with: event)
    }
    func keyboardDraft() {
        controller.replyField.string = "Keyboard draft 🐢"
        controller.textDidChange(Notification(name: NSText.didChangeNotification))
    }
    controller.replyField.string = "Select the whole draft 🐢\nincluding this second line"
    controller.textDidChange(Notification(name: NSText.didChangeNotification))
    assert(key([.command], characters: "a", code: 0))
    assert(controller.replyField.selectedRange() == NSRange(location: 0, length: controller.replyField.string.utf16.count))
    assert(keyboardSends == 0 && readTargets.isEmpty)
    print("PASS: focused reply ⌘A selects the entire multiline Unicode draft without sending or marking read")
    assert(controller.replyField.allowsUndo)
    controller.setReplyText("Undo base")
    controller.replyField.setSelectedRange(NSRange(location: controller.replyField.string.utf16.count, length: 0))
    controller.replyField.insertText(" typed 🐢", replacementRange: NSRange(location: NSNotFound, length: 0))
    controller.replyField.breakUndoCoalescing()
    assert(controller.replyField.string == "Undo base typed 🐢")
    assert(key([.command], characters: "z", code: 6))
    assert(controller.replyField.string == "Undo base")
    assert(key([.command, .shift], characters: "z", code: 6))
    assert(controller.replyField.string == "Undo base typed 🐢")
    controller.setReplyText("Another chat's draft") // Switching drafts must not replay older typing.
    assert(key([.command], characters: "z", code: 6) && controller.replyField.string == "Another chat's draft")
    assert(keyboardSends == 0 && readTargets.isEmpty)
    final class RecordingReplyView: ReplyTextView {
        var calls: [String] = []
        override func cut(_ sender: Any?) { calls.append("cut") }
        override func paste(_ sender: Any?) { calls.append("paste") }
    }
    let recordingWindow = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 200, height: 100),
                                   styleMask: [.borderless], backing: .buffered, defer: false)
    recordingWindow.isReleasedWhenClosed = false
    let recording = RecordingReplyView(frame: NSRect(x: 0, y: 0, width: 200, height: 100))
    recordingWindow.contentView = recording
    assert(recordingWindow.makeFirstResponder(recording))
    for (character, code) in [("x", UInt16(7)), ("v", UInt16(9))] {
        let event = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [.command], timestamp: 0,
            windowNumber: recordingWindow.windowNumber, context: nil, characters: character,
            charactersIgnoringModifiers: character, isARepeat: false, keyCode: code)!
        assert(recordingWindow.performKeyEquivalent(with: event))
    }
    assert(recording.calls == ["cut", "paste"]) // Never touches the real pasteboard in tests.
    recordingWindow.close()
    installCopyMenu()
    let editItems = NSApplication.shared.mainMenu!.item(withTitle: "Edit")!.submenu!.items.filter { !$0.isSeparatorItem }
    let expectedEdit: [(String, String, NSEvent.ModifierFlags, Selector)] = [
        ("Undo", "z", [.command], Selector(("undo:"))), ("Redo", "z", [.command, .shift], Selector(("redo:"))),
        ("Cut", "x", [.command], #selector(NSText.cut(_:))), ("Copy", "c", [.command], #selector(NSText.copy(_:))),
        ("Paste", "v", [.command], #selector(NSText.paste(_:))), ("Select All", "a", [.command], #selector(NSText.selectAll(_:)))]
    assert(editItems.count == expectedEdit.count)
    for (item, expected) in zip(editItems, expectedEdit) {
        assert(item.title == expected.0 && item.keyEquivalent == expected.1 &&
               item.keyEquivalentModifierMask == expected.2 && item.action == expected.3 && item.target == nil)
    }
    print("PASS: reply box allows undo; ⌘Z/⇧⌘Z undo and redo typing, draft switches reset history; ⌘X/⌘V reach cut/paste; Edit menu has Undo, Redo, Cut, Copy, Paste and Select All via the responder chain")
    keyboardDraft()
    _ = key([.command, .shift])
    _ = key([.command, .option, .shift])
    assert(keyboardSends == 0)
    assert(key([.command]))
    assert(key([.command])) // Busy: no duplicate send.
    assert(keyboardSends == 1 && readTargets.isEmpty)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(readTargets.isEmpty) // Plain send must not mark as read.
    keyboardDraft()
    assert(key([.command, .control]) && keyboardSends == 2) // Resumed draft: chat no longer listed.
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(readTargets.isEmpty && controller.sendStatuses[chat.key] ==
        "Submitted to Telegram. Not marked as read: this chat is no longer in the unread list.")
    controller.state = fixture // Listed again: ⌃⌘Return may mark its current snapshot.
    keyboardDraft()
    assert(key([.command, .control], repeated: true) && keyboardSends == 2)
    assert(key([.command, .control]) && keyboardSends == 3 && readTargets.isEmpty)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .failed("Synthetic failure"))
    assert(readTargets.isEmpty && controller.replyField.string == "Keyboard draft 🐢")
    assert(controller.sendStatuses[chat.key] == "Synthetic failure Nothing was marked as read.")
    assert(key([.command, .control]) && keyboardSends == 4)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .unknown)
    assert(readTargets.isEmpty)
    assert(key([.command, .control]) && keyboardSends == 4) // Ambiguous sends cannot be repeated.
    controller.unconfirmedTexts.removeAll()
    controller.updateComposer()
    assert(key([.command, .control]) && keyboardSends == 5)
    controller.closeComposer() // Completion still targets the original chat.
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(readTargets == [chat.key] && controller.sendStatuses[chat.key] == "Submitted to Telegram. Marking as read…")
    controller.completeMarkRead(controller.markingRead[chat.key]!, outcome: .failed(WidgetReplyBridge.markReadNotRunning))
    let halfDone = controller.sendStatuses[chat.key]!
    assert(halfDone == "Submitted to Telegram. " + WidgetReplyBridge.markReadNotRunning)
    assert(!halfDone.lowercased().contains("resend") && !halfDone.contains("Draft"))
    controller.replyChat = chat
    controller.rebuild()
    assert(keyboardWindow.makeFirstResponder(controller.replyField))
    keyboardDraft()
    assert(key([.command, .control]) && keyboardSends == 6)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    controller.completeMarkRead(controller.markingRead[chat.key]!, outcome: .accepted)
    assert(readTargets == [chat.key, chat.key] &&
           controller.sendStatuses[chat.key] == "Submitted to Telegram. \(markReadAcceptedText).")
    var crowded = fixture
    crowded.chats[1].messageIDs = (0..<250).map { "crowded-\($0)" }
    var crowdedIDs: [String] = []
    controller.onMarkRead = { readTargets.append($0.chat.key); crowdedIDs = $0.chat.messageIDs }
    controller.state = crowded
    keyboardDraft()
    assert(key([.command, .control]) && keyboardSends == 7)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(readTargets.count == 3 && crowdedIDs == crowded.chats[1].messageIDs) // Over 100 still marks, in batches.
    let partial = "100 read requests accepted. 50 not attempted. " + WidgetReplyBridge.markReadPossiblePartial
    controller.completeMarkRead(controller.markingRead[chat.key]!, outcome: .failed(partial))
    assert(controller.sendStatuses[chat.key] == "Submitted to Telegram. " + partial)
    assert(controller.replyStatus.toolTip == controller.replyStatus.stringValue)
    controller.onMarkRead = { readTargets.append($0.chat.key) }
    // ⌥⌘Return: send, then locally dismiss the send-time snapshot, never mark read.
    var dismissTargets: [[String]] = []
    controller.onClear = { dismissTargets.append($0.chat.messageIDs) }
    controller.state = fixture
    keyboardDraft()
    assert(key([.command, .option], repeated: true) && keyboardSends == 7)
    assert(key([.command, .option]) && keyboardSends == 8)
    var arrived = fixture
    arrived.chats[1].messageIDs.append("arrived-after-shortcut")
    controller.state = arrived
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .failed("Synthetic failure"))
    assert(dismissTargets.isEmpty && controller.sendStatuses[chat.key] == "Synthetic failure Nothing was dismissed.")
    assert(key([.command, .option]) && keyboardSends == 9)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .unknown)
    assert(dismissTargets.isEmpty)
    controller.unconfirmedTexts.removeAll()
    keyboardDraft()
    controller.state = fixture
    assert(key([.command, .option]) && keyboardSends == 10)
    controller.state = arrived
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(dismissTargets == [fixture.chats[1].messageIDs] && readTargets.count == 3) // Send-time IDs; no receipts.
    assert(controller.sendStatuses[chat.key] == "Submitted to Telegram. Dismissing…")
    controller.completeDismiss(controller.dismissing[chat.key]!, entries: ["study\ndemo-study-1"])
    assert(controller.sendStatuses[chat.key] == "Submitted to Telegram. Dismissed from the widget.")
    controller.state = Snapshot()
    keyboardDraft()
    assert(key([.command, .option]) && keyboardSends == 11)
    controller.completeReply(chat, sendID: controller.latestSend[chat.key]!, text: "Keyboard draft 🐢", outcome: .accepted)
    assert(dismissTargets.count == 1 && controller.sendStatuses[chat.key] ==
        "Submitted to Telegram. Nothing dismissed: this chat is no longer in the unread list.")
    controller.sendStatuses.removeAll()
    controller.updateComposer()
    assert(controller.replyStatus.stringValue == "⌘↩ Send · ⌥⌘↩ Send and dismiss · ⌃⌘↩ Send and mark read")
    assert(controller.sendButton.toolTip == "Send (⌘↩). Send and dismiss: ⌥⌘↩. Send and mark read: ⌃⌘↩.")
    assert(controller.replyField.accessibilityLabel()!.contains("Option Command Return sends and dismisses"))
    print("PASS: ⌥⌘Return sends, then dismisses exactly the send-time snapshot locally after an accepted send (never on failure, ambiguity or repeat; send-only note when unlisted); hint, tooltip and VoiceOver label list all three shortcuts")
    controller.onClear = nil
    controller.state = fixture
    controller.closeComposer()
    controller.readStatuses.removeAll()
    keyboardWindow.contentView = nil
    keyboardWindow.close()
    print("PASS: native-window ⌘Enter sends only; ⌃⌘Enter marks original chat only after accepted send; failures, ambiguity, repeats and busy state never mark/read or resend")
    print("PASS: ⌃⌘Enter sends only (with a note) for unlisted/resumed chats, marks over-100 chats through batching; send and read (including partial) outcomes are reported separately without suggesting a resend")
    for service in ["WhatsApp", "Telegram"] {
        let pipeline = MenuBar(root: root.appendingPathComponent("history").path, diagnosticPath: root.appendingPathComponent("test-state").path)
        let ui = pipeline.content
        _ = ui.view
        let recipient = UnreadChat(id: chat.id, name: chat.name, service: service, count: chat.count,
            latest: chat.latest, cachePath: chat.cachePath, revision: chat.revision, messageIDs: ["opened-old"])
        let visible = UnreadChat(id: chat.id, name: chat.name, service: service, count: 2,
            latest: chat.latest + 1, cachePath: chat.cachePath, messageIDs: ["opened-old", "arrived-while-typing"])
        let later = UnreadChat(id: chat.id, name: chat.name, service: service, count: 3,
            latest: chat.latest + 2, cachePath: chat.cachePath, messageIDs: visible.messageIDs + ["arrived-after-shortcut"])
        ui.replyChat = recipient
        ui.replyReference = "pipeline-reference"
        for (markRead, outcome, expectedReads) in [(false, ReplyOutcome.accepted, 0),
            (true, .accepted, 1), (true, .failed("Synthetic send failure"), 0), (true, .unknown, 0)] {
            let entered = DispatchSemaphore(value: 0), release = DispatchSemaphore(value: 0)
            let lock = NSLock()
            var dispatches = 0, reads = 0
            pipeline.replyTransport = { selected, reference, text in
                assert(selected.key == recipient.key && reference == "pipeline-reference" && text == "Synthetic pipeline reply")
                lock.lock(); dispatches += 1; lock.unlock()
                entered.signal()
                assert(release.wait(timeout: .now() + 3) == .success)
                return outcome
            }
            ui.onMarkRead = { action in
                let selected = action.chat
                assert(selected.key == recipient.key && selected.messageIDs == visible.messageIDs,
                       "Read target must be the visible send-time snapshot, not the old composer or later arrivals")
                reads += 1
            }
            ui.state = Snapshot(chats: [visible])
            ui.replyField.string = "Synthetic pipeline reply"
            ui.unconfirmedTexts.removeAll()
            ui.textDidChange(Notification(name: NSText.didChangeNotification))
            ui.submitReply(markRead ? .sendAndMarkRead : .send)
            ui.submitReply(markRead ? .sendAndMarkRead : .send) // Only the composer guards duplicates.
            assert(entered.wait(timeout: .now() + 3) == .success, "Composer busy claim must not discard its own send")
            assert(ui.sending.contains(recipient.key) && reads == 0)
            ui.state = Snapshot(chats: [later]) // Send acknowledgement must not mark this new arrival read.
            release.signal()
            let deadline = Date().addingTimeInterval(3)
            while ui.sending.contains(recipient.key) && Date() < deadline {
                RunLoop.current.run(until: Date().addingTimeInterval(0.01))
            }
            lock.lock(); let count = dispatches; lock.unlock()
            assert(count == 1 && !ui.sending.contains(recipient.key) && reads == expectedReads)
            if case .accepted = outcome { assert(ui.replyField.string.isEmpty) }
            else { assert(ui.replyField.string == "Synthetic pipeline reply") }
        }
    }
    print("PASS: real composer→MenuBar→async transport→completion pipeline dispatches exactly once on WhatsApp/Telegram; read follows accepted send only; errors and unknown sends preserve drafts")
    print("PASS: send-and-read includes messages arriving during composition, but excludes messages arriving after the shortcut, on both services")
    testWidgetPolls(root)
    testMarkReadConfirmation()
    testConfirmationLifetime(root)
    testDelayedWidgetActions()
    let bridgeRoot = root.appendingPathComponent("read-bridge")
    let bridgeCache = bridgeRoot.appendingPathComponent("history/Telegram_test/db.sqlite").path
    func readFailure() -> String? {
        if case .failed(let text) = WidgetReplyBridge.markRead(cachePath: bridgeCache, chatID: "c", messageIDs: ["m"]) { return text }
        return nil
    }
    assert(readFailure() == WidgetReplyBridge.markReadNotRunning) // No bridge directory.
    try FileManager.default.createDirectory(at: bridgeRoot.appendingPathComponent("widget-replies"), withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try WidgetReplyBridge.writeRequest("2147483647 " + String(repeating: "a", count: 32),
                                       path: bridgeRoot.appendingPathComponent("widget-replies/server").path)
    assert(readFailure() == WidgetReplyBridge.markReadNotRunning) // Dead nchat.
    if case .failed(let text) = WidgetReplyBridge.submit(cachePath: bridgeCache, chatID: "c", referenceID: "m", text: "hi") {
        assert(text == "nchat is not running. Draft kept.") // Message wording unchanged for sends.
    } else { assertionFailure("A dead bridge must not accept a message") }
    do {
        let pipeline = MenuBar(root: bridgeRoot.appendingPathComponent("history").path, diagnosticPath: bridgeRoot.appendingPathComponent("state").path)
        let target = UnreadChat(id: "c", name: "Synthetic", service: "WhatsApp", count: 2, latest: 1, cachePath: bridgeCache, messageIDs: ["m1", "m2"])
        let lock = NSLock()
        var sent: [[String]] = []
        pipeline.markReadTransport = { chat in
            precondition(!Thread.isMainThread)
            lock.lock(); sent.append(chat.messageIDs); lock.unlock()
            return .accepted
        }
        pipeline.content.state = Snapshot(chats: [target])
        pipeline.readSnapshot = { Snapshot(chats: [target]) }
        pipeline.content.requestMarkRead(target)
        pipeline.content.requestMarkRead(target) // Busy: ignored.
        let deadline = Date().addingTimeInterval(3)
        while pipeline.content.markingRead[target.key] != nil && Date() < deadline { RunLoop.current.run(until: Date().addingTimeInterval(0.01)) }
        assert(sent == [["m1", "m2"]] && pipeline.content.readStatus(target) == markReadAcceptedText)
        var crowded = target; crowded.messageIDs = (0..<250).map { "x\($0)" }
        pipeline.content.state = Snapshot(chats: [crowded])
        pipeline.readSnapshot = { Snapshot(chats: [crowded]) }
        pipeline.content.requestMarkRead(crowded)
        let later = Date().addingTimeInterval(3)
        while pipeline.content.markingRead[target.key] != nil && Date() < later { RunLoop.current.run(until: Date().addingTimeInterval(0.01)) }
        assert(sent.map(\.count) == [2, 100, 100, 50] && Array(sent.dropFirst().joined()) == crowded.messageIDs)
        sent.removeAll()
        var refreshes = 0
        pipeline.readSnapshot = {
            refreshes += 1
            var refreshed = crowded
            if refreshes == 2 { refreshed.messageIDs.remove(at: 101) }
            if refreshes == 3 { return Snapshot() }
            refreshed.messageIDs.append("late")
            return Snapshot(chats: [refreshed])
        }
        pipeline.content.requestMarkRead(crowded)
        let end = Date().addingTimeInterval(3)
        while pipeline.content.markingRead[target.key] != nil && Date() < end { RunLoop.current.run(until: Date().addingTimeInterval(0.01)) }
        assert(refreshes == 3 && sent.map(\.count) == [100, 100])
        assert(Array(sent.joined()) == Array(crowded.messageIDs.filter { $0 != "x101" }.prefix(200)))
        assert(pipeline.content.readStatus(target) == "200 read requests accepted. 50 not attempted. Skipped messages are no longer listed.")
        pipeline.content.state = Snapshot(chats: [target])
        assert(pipeline.content.readStatus(target) == nil) // No stale partial-batch message on unrelated IDs.
        print("PASS: every read batch rechecks filtered IDs, skips vanished messages and stops when unlisted")
    }
    do {
        // The bridge's own batching, with a stub in place of nchat.
        let ids = (0..<250).map { "id\($0)" }
        var batches: [[String]] = []
        func run(_ results: [ReplyOutcome]) -> ReplyOutcome {
            batches.removeAll()
            return WidgetReplyBridge.markRead(cachePath: bridgeCache, chatID: "c", messageIDs: ids, submitBatch: { batch in
                batches.append(batch)
                return results[batches.count - 1]
            })
        }
        guard case .accepted = run([.accepted, .accepted, .accepted]) else { preconditionFailure("250 IDs must be accepted") }
        assert(batches.map(\.count) == [100, 100, 50] && Array(batches.joined()) == ids) // In order, every ID once.
        func failure(_ outcomes: [ReplyOutcome], attempts: Int) -> String {
            guard case .failed(let detail) = run(outcomes), batches.count == attempts else {
                preconditionFailure("Expected the first unsuccessful batch to stop dispatch")
            }
            return detail
        }
        let partial = WidgetReplyBridge.markReadPossiblePartial
        assert(partial.contains("may have been marked") && !partial.lowercased().contains("resend"))
        assert(failure([.failed(partial)], attempts: 1) == "150 not attempted. " + partial)
        assert(failure([.accepted, .failed(partial)], attempts: 2) == "100 read requests accepted. 50 not attempted. " + partial)
        assert(failure([.accepted, .accepted, .failed(partial)], attempts: 3) == "200 read requests accepted. " + partial)
        assert(failure([.failed("Read request rejected.")], attempts: 1) == "150 not attempted. Read request rejected.")
        assert(failure([.unknown], attempts: 1) == "150 not attempted. Result unknown for 100. Check the chat in nchat before retrying.")
        assert(failure([.accepted, .unknown], attempts: 2) == "100 read requests accepted. 50 not attempted. Result unknown for 100. Check the chat in nchat before retrying.")
        assert(failure([.accepted, .accepted, .unknown], attempts: 3) == "200 read requests accepted. Result unknown for 50. Check the chat in nchat before retrying.")
    }
    print("PASS: 250 IDs in 100/100/50 batches distinguish accepted, possibly partial, rejected, unknown and unattempted requests")
    print("PASS: mark-read bridge failures say \"\(WidgetReplyBridge.markReadNotRunning)\", not the composer's draft wording")
    if case .failed = WidgetReplyBridge.submit(cachePath: path, chatID: "test", referenceID: "id", text: " ") {} else {
        assertionFailure("Empty reply must not queue anything")
    }
    assert(isImageReference("30,61,5b50686f746f5d,"))
    assert(!isImageReference("30,61,66696c652e706466,"))
    assert(decodedFilePath("30,61,5b50686f746f5d,") == nil)
    let queue = root.appendingPathComponent("peek-downloads")
    try FileManager.default.createDirectory(at: queue, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    try WidgetReplyBridge.writeRequest(String(getpid()), path: queue.appendingPathComponent("server").path)
    let imageCache = root.appendingPathComponent("history/Telegram_test/db.sqlite").path
    assert(WidgetReplyBridge.queueImage(cachePath: imageCache, chatID: "exact-chat", messageID: "exact-message"))
    let requests = try FileManager.default.contentsOfDirectory(atPath: queue.path).filter { $0.hasSuffix(".request") }
    assert(requests.count == 1)
    let payload = try String(contentsOf: queue.appendingPathComponent(requests[0]), encoding: .utf8)
    let expected = ["Telegram_test", "exact-chat", "exact-message"].map { $0.utf8.map { String(format: "%02x", $0) }.joined() }.joined(separator: "\n") + "\n"
    assert(payload == expected)
    print("PASS: image references distinguished from documents; cache-only download queue uses exact profile/chat/message")
    controller.closeComposer()
    controller.state = fixture
    for height: CGFloat in [240, 420, 760] {
        controller.maxHeight = height
        controller.expanded = [chat.key]
        controller.previews[chat.key] = (0..<200).map { _ in demoMessages()[0] }
        controller.rebuild()
        for fraction: CGFloat in [0, 0.5, 1] {
            controller.scroll.contentView.scroll(to: NSPoint(x: 0, y: fraction * (controller.document.frame.height - controller.scroll.contentView.bounds.height)))
            controller.view.layoutSubtreeIfNeeded()
            assert(controller.view.bounds.contains(controller.backButton.frame))
            assert(controller.backButton.frame.maxY < controller.scroll.frame.minY)
            assert(controller.view.hitTest(controller.backButton.convert(NSPoint(x: controller.backButton.bounds.midX, y: controller.backButton.bounds.midY), to: controller.view.superview)) === controller.backButton)
        }
    }
    let navigation = MenuBar(root: root.path, diagnosticPath: root.appendingPathComponent("test-state").path)
    navigation.content.state = fixture
    navigation.content.expanded = [chat.key]
    navigation.content.previews[chat.key] = demoMessages()
    navigation.content.rebuild()
    navigation.content.beginReply(navigation.content.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!)
    navigation.content.replyField.string = "Keep this draft"
    navigation.content.onCollapse = { navigation.collapseChats() }
    navigation.content.backButton.performClick(nil)
    assert(navigation.content.expanded.isEmpty && navigation.content.replyChat == nil)
    assert(navigation.content.drafts[chat.key] == "Keep this draft")
    assert(navigation.content.scroll.contentView.bounds.origin == .zero)
    navigation.content.expanded = [chat.key]
    navigation.content.previews[chat.key] = demoMessages()
    navigation.content.rebuild()
    navigation.content.beginReply(navigation.content.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!)
    navigation.content.replyField.string = "Draft survives dismissal"
    navigation.popoverDidClose(Notification(name: NSPopover.didCloseNotification, object: navigation.popover))
    navigation.content.rebuild() // The next open rebuilds the same controller.
    assert(navigation.content.expanded.isEmpty && navigation.content.previews.isEmpty)
    assert(navigation.content.replyChat == nil && navigation.content.backButton.isHidden)
    assert(navigation.content.drafts[chat.key] == "Draft survives dismissal")
    assert(navigation.content.scroll.contentView.bounds.origin == .zero)
    print("PASS: popover dismissal resets expansion, previews, composer and scroll while retaining unsent drafts")
    print("PASS: left back button hit-testing at three menu heights and scroll positions; real collapse action restores main list and preserves reply draft")
    print("PASS: unread-only selection, membership events, archives, outgoing/read/deleted exclusions, read progress, live changes, query errors, SQL binding, read-only enforcement; millisecond timestamps, native row clicks, expand/collapse, Escape, long text, bounded scrolling, landscape/portrait aspect ratios and empty state")
    print("PASS: reply recipient, explicit Send only, Enter/newlines, duplicate-click guard, draft retention through refresh/read/close, failure and uncertain-send handling, late acknowledgements and cleared sent drafts")
}

// Local visual fixtures. Never inserted into nchat's database or sent to a chat.
func demoSnapshot(_ service: String = "both") -> Snapshot {
    let now = Int64(Date().timeIntervalSince1970 * 1000)
    let chats = [
        UnreadChat(id: "family", name: "Family", service: "WhatsApp", count: 3, latest: now - 120_000, cachePath: "demo-wa"),
        UnreadChat(id: "study", name: "Study group", service: "Telegram", count: 3, latest: now - 240_000, cachePath: "demo-tg"),
        UnreadChat(id: "sam", name: "Sam", service: "Telegram", count: 2, latest: now - 360_000, cachePath: "demo-tg"),
        UnreadChat(id: "alex", name: "Alex", service: "WhatsApp", count: 1, latest: now - 480_000, cachePath: "demo-wa")
    ]
    return Snapshot(chats: chats.filter { service == "both" || $0.service == service }.map { chat in
        var demo = chat
        demo.messageIDs = (1...chat.count).map { "demo-\(chat.id)-\($0)" }
        return demo
    })
}

func demoMessages() -> [PreviewMessage] {
    let now = Int64(Date().timeIntervalSince1970 * 1000)
    return [PreviewMessage(sender: "Jamie", text: "Anyone free for coffee tomorrow?", time: now - 360_000, attachment: false, id: "demo1"),
        PreviewMessage(sender: "Priya", text: "I can do 3!", time: now - 300_000, attachment: false, id: "demo2"),
        PreviewMessage(sender: "Jamie", text: "Great, see you there.", time: now - 240_000, attachment: false, id: "demo3")]
}

func renderUITests(_ directory: String) throws {
    _ = NSApplication.shared
    let root = URL(fileURLWithPath: directory)
    try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    let controller = UnreadPopoverController()
    controller.maxHeight = 760
    let appearance = NSAppearance(named: .darkAqua)!
    controller.view.appearance = appearance
    // Rasterize the actual AppKit content view, not a separately drawn mockup.
    func save(_ name: String) throws {
        controller.rebuild()
        controller.view.wantsLayer = true
        controller.view.effectiveAppearance.performAsCurrentDrawingAppearance {
            controller.view.layer?.backgroundColor = NSColor.windowBackgroundColor.cgColor
        }
        let size = controller.view.bounds.size
        let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: Int(size.width * 2), pixelsHigh: Int(size.height * 2),
            bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
        bitmap.size = size
        controller.view.cacheDisplay(in: controller.view.bounds, to: bitmap)
        try bitmap.representation(using: .png, properties: [:])!.write(to: root.appendingPathComponent(name + ".png"))
    }
    for (service, filename) in [("WhatsApp", "1-whatsapp"), ("Telegram", "2-telegram"), ("both", "3-both")] {
        controller.state = demoSnapshot(service)
        try save(filename)
    }
    let chat = controller.state.chats[1]
    controller.expanded.insert(chat.key)
    controller.previews[chat.key] = demoMessages()
    try save("4-expanded-text")
    // Known-aspect fixture tests pixel geometry without reusing private chat photos.
    let image = NSImage(size: NSSize(width: 600, height: 400), flipped: false) { rect in
        NSColor.systemTeal.setFill(); rect.fill()
        NSColor.white.setFill(); NSBezierPath(ovalIn: NSRect(x: 225, y: 125, width: 150, height: 150)).fill()
        return true
    }
    controller.previews[chat.key]![2] = PreviewMessage(sender: "Jamie", text: "Image preview test", time: Int64(Date().timeIntervalSince1970 * 1000), attachment: true, image: image)
    try save("5-expanded-image")
    controller.view.appearance = NSAppearance(named: .aqua)
    try save("6-light-image")
    controller.view.appearance = appearance
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    let reply = controller.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!
    reply.performClick(nil)
    controller.replyField.string = "Sounds good, see you there!"
    controller.textDidChange(Notification(name: NSText.didChangeNotification))
    try save("7-reply-composer")
    controller.closeComposer()
    controller.drafts.removeAll()
    controller.expanded.removeAll()
    controller.state = Snapshot()
    try save("8-empty")
    controller.state.error = "Test error"
    try save("9-error")
    controller.state = Snapshot(syncOffline: true)
    try save("9a-offline-empty")
    controller.state = Snapshot(chats: [chat], syncOffline: true)
    try save("9b-offline-cached")
    controller.state = Snapshot(chats: [chat])
    controller.expanded = [chat.key]
    controller.previews[chat.key] = [PreviewMessage(sender: "Jamie", text: "You can sign up for student discounts with your university email. Check the offers throughout the year before buying a new laptop. Some shops run special promotions at the start of term, so it may be worth waiting until you have compared the available prices.", time: Int64(Date().timeIntervalSince1970 * 1000), attachment: true, image: image)]
    try save("10-wrapped-caption-image")
    controller.previews[chat.key] = [PreviewMessage(sender: "Jamie", text: "[Poll] Friday coffee?\n• Yes\n• No", time: Int64(Date().timeIntervalSince1970 * 1000), attachment: false, id: "synthetic-poll")]
    try save("11-poll-collapsed")
    let key = controller.pollKey(chat, "synthetic-poll")
    var info = WidgetPollInfo(options: ["Yes (3 votes, 75%)", "No (1 vote, 25%)"], selected: [], maxChoices: 1,
        selectionKnown: true, canVote: true, canRetract: true, summary: "4 total voters", note: "")
    controller.polls[key] = WidgetPollState(info: info, selected: [0], touched: true)
    try save("12-poll-vote-results")
    controller.view.appearance = NSAppearance(named: .aqua)
    try save("13-poll-light")
    controller.view.appearance = appearance
    info.canVote = false; info.canRetract = false; info.summary += "\n[Closed]"
    controller.polls[key] = WidgetPollState(info: info)
    try save("14-poll-closed-results")
    info.canVote = true; info.canRetract = true; info.summary = ""; info.options = ["Yes", "No"]
    controller.polls[key] = WidgetPollState(info: info)
    try save("15-poll-results-unavailable")
    controller.polls.removeAll()
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    controller.beginMarkRead(controller.document.subviews.compactMap { $0 as? ChatActionButton }.first { $0.title.hasPrefix("Mark ") }!)
    try save("16-mark-read-confirm-telegram")
    controller.confirmingRead = nil
    controller.readStatuses[chat.key] = (WidgetAction(chat: chat, sendID: nil), markReadAcceptedText)
    try save("17-mark-read-accepted")
    controller.readStatuses.removeAll()
    controller.state = Snapshot(chats: [chat], syncOffline: true)
    try save("18-offline-expanded")
    controller.expanded.removeAll()
    controller.state = demoSnapshot()
    controller.didDismiss(UnreadChat(id: "priya", name: "Priya", service: "WhatsApp", count: 1, latest: 1, cachePath: "demo-wa"), entries: ["priya\n1"])
    try save("19-dismiss-undo")
    controller.dismissals.removeAll()
    var pinned = demoSnapshot()
    pinned.chats[2].isFavourite = true
    controller.state = pinned
    try save("20-favourites-pinned")
    print("Rendered actual native views: \(directory)")
}

func testPopoverLayout() {
    _ = NSApplication.shared
    NSApplication.shared.setActivationPolicy(.accessory)
    let copyItem = NSApplication.shared.mainMenu?.item(withTitle: "Edit")?.submenu?.item(withTitle: "Copy")
    precondition(copyItem?.keyEquivalent == "c" && copyItem?.action == #selector(NSText.copy(_:)))
    let selectAllItem = NSApplication.shared.mainMenu?.item(withTitle: "Edit")?.submenu?.item(withTitle: "Select All")
    precondition(selectAllItem?.keyEquivalent == "a" && selectAllItem?.action == #selector(NSText.selectAll(_:)))
    for (title, key, action) in [("Cut", "x", #selector(NSText.cut(_:))), ("Paste", "v", #selector(NSText.paste(_:))),
                                 ("Undo", "z", Selector(("undo:"))), ("Redo", "z", Selector(("redo:")))] {
        let item = NSApplication.shared.mainMenu?.item(withTitle: "Edit")?.submenu?.item(withTitle: title)
        precondition(item?.keyEquivalent == key && item?.action == action, "Missing Edit menu item: \(title)")
    }
    let host = NSWindow(contentRect: NSRect(x: -2000, y: -2000, width: 500, height: 100), styleMask: [.borderless], backing: .buffered, defer: false)
    let anchor = NSView(frame: NSRect(x: 0, y: 0, width: 30, height: 20))
    host.contentView!.addSubview(anchor)
    let controller = UnreadPopoverController()
    let popover = NSPopover()
    popover.animates = false
    popover.contentViewController = controller
    let sizer = PopoverSizer()
    var frames: [NSSize] = []
    var windowHeights: [CGFloat] = []
    sizer.onFrame = {
        frames.append($0)
        windowHeights.append(controller.view.window!.frame.height)
    }
    controller.onResize = { sizer.resize(popover, to: $0) }
    controller.state = demoSnapshot("Telegram")
    controller.rebuild()
    host.alphaValue = 0
    host.orderBack(nil)
    popover.show(relativeTo: anchor.bounds, of: anchor, preferredEdge: .minY)
    controller.view.window?.alphaValue = 0
    func settle(_ label: String) {
        RunLoop.current.run(until: Date().addingTimeInterval(1.2))
        precondition(popover.isShown, "Test must use an actual hosted popover")
        precondition(popover.contentSize == controller.targetContentSize, "Popover window did not resize: \(label)")
        precondition(popover.contentSize.width == 454, "Menu width changed with content: \(label)")
        precondition(controller.view.visibleRect.contains(controller.view.bounds), "Popover clips content: \(label)")
        if !controller.expanded.isEmpty {
            precondition(controller.backButton.visibleRect.contains(controller.backButton.bounds), "Back arrow clipped: \(label)")
            let point = NSPoint(x: controller.backButton.frame.midX, y: controller.backButton.frame.midY)
            precondition(controller.view.hitTest(controller.view.convert(point, to: controller.view.superview)) === controller.backButton)
        }
    }
    settle("collapsed")
    precondition(controller.scroll.frame.minX == 0 && controller.document.frame.width == 454, "Collapsed menu retains an empty gutter")
    let initialHeight = popover.contentSize.height
    let initialWindowHeight = controller.view.window!.frame.height
    let chat = controller.state.chats[0]
    controller.expanded = [chat.key]
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    precondition(popover.contentSize.height == initialHeight, "Height snapped before animation")
    Thread.sleep(forTimeInterval: 0.35) // Simulate a busy main loop before its first animation tick.
    settle("expanded")
    controller.view.window?.makeKey()
    let copyField = controller.document.subviews.compactMap { $0 as? NSTextField }.first { $0.stringValue == demoMessages()[0].text }!
    copyField.selectText(nil)
    precondition(controller.view.window?.firstResponder is NSTextView, "Selecting a preview must focus its field editor")
    precondition(frames.contains { $0.height > initialHeight && $0.height < controller.targetContentSize.height }, "Expected intermediate animation frames")
    precondition(frames.allSatisfy { $0.width == 454 })
    let intermediate = windowHeights.filter { $0 > initialWindowHeight && $0 < controller.view.window!.frame.height }
    precondition(intermediate.count >= 10, "Actual window did not animate through enough visible sizes")
    let heightRange = controller.targetContentSize.height - initialHeight
    let actualFrames = [initialWindowHeight] + windowHeights
    precondition(zip(actualFrames, actualFrames.dropFirst()).allSatisfy { abs($1 - $0) <= heightRange * 0.15 + 2 }, "Actual window snapped between frames")
    // Repeated cache refreshes and thumbnail arrivals must not restart motion.
    controller.previews[chat.key] = (0..<30).map { _ in demoMessages()[0] }
    controller.rebuild()
    for delay in [0.03, 0.06, 0.09] {
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) {
            let before = popover.contentSize
            controller.rebuild()
            precondition(popover.contentSize == before, "Refresh jumped instead of retargeting")
        }
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
        let before = popover.contentSize
        controller.previews[chat.key] = demoMessages()
        controller.rebuild()
        precondition(popover.contentSize == before, "Direction change jumped")
    }
    settle("rapid refresh and reversal")
    controller.onCollapse = {
        if controller.replyChat != nil { controller.closeComposer() }
        controller.expanded.removeAll()
        controller.rebuild()
    }
    for height: CGFloat in [240, 420, 760] {
        controller.maxHeight = height
        controller.previews[chat.key] = (0..<200).map { _ in demoMessages()[0] }
        controller.rebuild()
        controller.revealChat(chat)
        settle("long preview at \(height)")
        controller.scroll.contentView.scroll(to: NSPoint(x: 0, y: controller.document.frame.height - controller.scroll.contentView.bounds.height))
        settle("scrolled to bottom at \(height)")
        precondition(controller.document.visibleRect.contains(controller.receiptNote.frame), "Caption clipped at end of list")
    }
    controller.previews[chat.key] = demoMessages()
    controller.rebuild()
    settle("short preview after long preview")
    controller.previews[chat.key] = [PreviewMessage(sender: "Jamie", text: "[Poll] Coffee?\n• Yes\n• No", time: 1, attachment: false, id: "layout-poll")]
    controller.polls[controller.pollKey(chat, "layout-poll")] = WidgetPollState(info: WidgetPollInfo(
        options: [String(repeating: "Wrapped option ", count: 12), "No (1 vote)"], selected: [], maxChoices: 1,
        selectionKnown: true, canVote: true, canRetract: true, summary: "4 voters", note: ""))
    controller.rebuild()
    settle("inline poll options and results")
    precondition(controller.document.subviews.compactMap { $0 as? PollButton }.allSatisfy { $0.frame.maxX <= 454 })
    controller.previews[chat.key] = demoMessages()
    controller.polls.removeAll()
    controller.rebuild()
    settle("poll back to message preview")
    let reply = controller.document.subviews.compactMap { $0 as? ChatButton }.first { $0.title == "Message…" }!
    reply.performClick(nil)
    controller.replyField.string = "Draft preserved"
    settle("reply composer")
    controller.backButton.performClick(nil)
    settle("back to main list")
    precondition(controller.scroll.frame.minX == 0 && controller.document.frame.width == 454)
    precondition(controller.expanded.isEmpty && controller.replyChat == nil)
    precondition(controller.drafts[chat.key] == "Draft preserved")
    popover.close()
    host.orderOut(nil)
    print("PASS: display-synchronised actual-window animation, bounded frame jumps, refresh retargeting/reversal, delayed first frame, fixed width, no collapsed gutter, scrolling, reply and Back")
}

func installCopyMenu() {
    let mainMenu = NSMenu()
    let editItem = NSMenuItem(title: "Edit", action: nil, keyEquivalent: "")
    let editMenu = NSMenu(title: "Edit")
    editMenu.addItem(withTitle: "Undo", action: Selector(("undo:")), keyEquivalent: "z")
    editMenu.addItem(withTitle: "Redo", action: Selector(("redo:")), keyEquivalent: "z").keyEquivalentModifierMask = [.command, .shift]
    editMenu.addItem(.separator())
    editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
    editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
    editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
    editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
    mainMenu.addItem(editItem)
    mainMenu.setSubmenu(editMenu, for: editItem)
    NSApplication.shared.mainMenu = mainMenu
}

@main
struct UnreadApp {
static func main() throws {
let args = CommandLine.arguments
let home = FileManager.default.homeDirectoryForCurrentUser.path
let root: String = {
    if let index = args.firstIndex(of: "--history-root"), index + 1 < args.count { return args[index + 1] }
    return home + "/.config/nchat/history"
}()
if args.contains("--test-popover-layout") {
    installCopyMenu()
    testPopoverLayout()
} else if args.contains("--self-test") {
    do { try selfTest() } catch { fputs("\(error)\n", stderr); exit(1) }
} else if let index = args.firstIndex(of: "--render-ui-tests"), index + 1 < args.count {
    try renderUITests(args[index + 1])
} else if args.contains("--snapshot") {
    let data = try JSONEncoder().encode(Reader(root: root).snapshot())
    print(String(decoding: data, as: UTF8.self))
} else {
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    installCopyMenu()
    let delegate = MenuBar(root: root, diagnosticPath: home + "/.config/nchat/menubar-state.json")
    app.delegate = delegate
    app.run()
}
}
}
