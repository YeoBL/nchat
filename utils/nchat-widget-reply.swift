// Explicit reply/read/poll actions only. This helper never writes message-cache flags.
import Foundation
import Darwin

enum ReplyOutcome {
    case accepted
    case failed(String)
    case unknown
}

struct WidgetPollInfo: Codable, Equatable {
    var options: [String]
    var selected: [Int]
    var maxChoices: Int
    var selectionKnown: Bool
    var canVote: Bool
    var canRetract: Bool
    var summary: String
    var note: String
    var valid: Bool {
        options.count <= 100 && Set(selected).count == selected.count &&
        selected.allSatisfy { options.indices.contains($0) } &&
        maxChoices >= -1 && maxChoices <= 100
    }
}

enum PollLoadOutcome {
    case loaded(WidgetPollInfo)
    case failed(String)
}

enum WidgetReplyBridge {
    // Mark-read failures must not reuse the composer's "Draft kept" wording.
    static let markReadNotRunning = "Start nchat to mark messages as read."

    static func backendRunning(configRoot: String) -> Bool {
        guard let marker = secureRead(configRoot + "/widget-replies/server") else { return false }
        let fields = marker.split(separator: " ")
        guard fields.count >= 2, let pid = Int32(fields[0]), pid > 1,
              fields[1].count == 32, fields[1].allSatisfy({ "0123456789abcdef".contains($0) }),
              kill(pid, 0) == 0 else { return false }
        // A marker can survive a crash/reboot and its PID can be reused.
        var path = [CChar](repeating: 0, count: 4 * Int(MAXPATHLEN))
        guard proc_pidpath(pid, &path, UInt32(path.count)) > 0 else { return false }
        return URL(fileURLWithPath: String(cString: path)).lastPathComponent == "nchat"
    }

    static func queueImage(cachePath: String, chatID: String, messageID: String) -> Bool {
        let profile = URL(fileURLWithPath: cachePath).deletingLastPathComponent()
        let directory = profile.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("peek-downloads").path
        var st = stat()
        guard lstat(directory, &st) == 0, st.st_mode & S_IFMT == S_IFDIR, st.st_uid == getuid(), st.st_mode & 0o077 == 0,
              let marker = secureRead(directory + "/server"), let pid = Int32(marker), pid > 1, kill(pid, 0) == 0 else { return false }
        let payload = [profile.lastPathComponent, chatID, messageID].map { $0.utf8.map { String(format: "%02x", $0) }.joined() }.joined(separator: "\n") + "\n"
        guard payload.utf8.count <= 8192, !chatID.isEmpty, !messageID.isEmpty else { return false }
        let id = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        do { try writeRequest(payload, path: directory + "/" + id + ".request"); return true }
        catch { return false }
    }

    static func secureRead(_ path: String, maxBytes: Int = 512) -> String? {
        let fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG, st.st_uid == getuid(),
              st.st_mode & 0o077 == 0, st.st_size > 0, st.st_size <= maxBytes else { return nil }
        var bytes = [UInt8](repeating: 0, count: Int(st.st_size))
        guard read(fd, &bytes, bytes.count) == bytes.count else { return nil }
        return String(bytes: bytes, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static func writeRequest(_ text: String, path: String) throws {
        let temporary = path + ".tmp"
        let fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0o600)
        guard fd >= 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        var complete = false
        defer { close(fd); if !complete { unlink(temporary) } }
        let bytes = Array(text.utf8)
        let written = bytes.withUnsafeBytes { raw -> Bool in
            var offset = 0
            while offset < raw.count {
                let count = write(fd, raw.baseAddress!.advanced(by: offset), raw.count - offset)
                if count <= 0 { return false }
                offset += count
            }
            return true
        }
        guard written, fsync(fd) == 0, rename(temporary, path) == 0 else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }
        complete = true
    }

    // nchat accepts at most this many IDs per read request.
    static let markReadBatchSize = 100
    // The server reports "failed" if *any* per-message request failed.
    // It does not identify which other receipts went through.
    static let markReadPossiblePartial = "Some messages may have been marked read. Check the chat in nchat before retrying."

    // Ask again before each dispatch. nil means offline, an empty set means
    // that none of the original IDs are listed any more.
    static func markRead(cachePath: String, chatID: String, messageIDs: [String],
                         eligibleIDs: (() -> Set<String>?)? = nil,
                         submitBatch: (([String]) -> ReplyOutcome)? = nil) -> ReplyOutcome {
        guard !messageIDs.isEmpty else { return .failed("No messages to mark as read.") }
        guard Set(messageIDs).count == messageIDs.count,
              messageIDs.allSatisfy({ !$0.isEmpty && !$0.contains("\n") }) else { return .failed("Invalid message identifier.") }
        let send = submitBatch ?? { batch in
            submit(cachePath: cachePath, chatID: chatID, referenceID: batch.joined(separator: "\n"), text: "mark-read", markRead: true)
        }
        var accepted = 0
        func stopped(_ detail: String, attempted: Int = 0) -> ReplyOutcome {
            let unattempted = messageIDs.count - accepted - attempted
            let prefix = accepted == 0 ? "" : "\(accepted) read request\(accepted == 1 ? "" : "s") accepted. "
            let skipped = unattempted == 0 ? "" : "\(unattempted) not attempted. "
            return .failed(prefix + skipped + detail)
        }

        var remaining = messageIDs
        while !remaining.isEmpty {
            if let eligibleIDs = eligibleIDs {
                guard let listed = eligibleIDs() else { return stopped(markReadNotRunning) }
                remaining.removeAll { !listed.contains($0) }
                if remaining.isEmpty { break }
            }
            let batch = Array(remaining.prefix(markReadBatchSize))
            switch send(batch) {
            case .accepted:
                accepted += batch.count
                remaining.removeFirst(batch.count)
            case .failed(let detail):
                return stopped(detail, attempted: batch.count)
            case .unknown:
                return stopped("Result unknown for \(batch.count). Check the chat in nchat before retrying.", attempted: batch.count)
            }
        }
        guard accepted == messageIDs.count else {
            return stopped("Skipped messages are no longer listed.")
        }
        return .accepted
    }

    static func loadPoll(cachePath: String, chatID: String, messageID: String) -> PollLoadOutcome {
        var info: WidgetPollInfo?
        let outcome = submit(cachePath: cachePath, chatID: chatID, referenceID: messageID, text: "poll-info", pollAction: "poll") { raw in
            info = try? JSONDecoder().decode(WidgetPollInfo.self, from: Data(raw.utf8))
        }
        switch outcome {
        case .accepted:
            guard let info = info, info.valid else { return .failed("Couldn't read this poll's results. Refresh to retry.") }
            return .loaded(info)
        case .failed(let error): return .failed(error)
        case .unknown: return .failed("Results timed out. Refresh to retry.")
        }
    }

    static func votePoll(cachePath: String, chatID: String, messageID: String, choices: [Int]) -> ReplyOutcome {
        guard choices.count <= 100, Set(choices).count == choices.count,
              choices.allSatisfy({ (0..<100).contains($0) }) else { return .failed("Invalid poll choices.") }
        let text = choices.isEmpty ? "withdraw" : choices.sorted().map(String.init).joined(separator: ",")
        return submit(cachePath: cachePath, chatID: chatID, referenceID: messageID, text: text, pollAction: "vote")
    }

    static func submit(cachePath: String, chatID: String, referenceID: String, text: String, markRead: Bool = false,
                       pollAction: String? = nil, pollData: ((String) -> Void)? = nil) -> ReplyOutcome {
        guard pollAction == nil || (["poll", "vote"].contains(pollAction!) && !markRead) else { return .failed("Invalid poll action.") }
        guard !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty,
              text.utf16.count <= 4000, !text.contains("\0"), !chatID.isEmpty, !referenceID.isEmpty else {
            return .failed("Write a message of 1–4,000 characters.")
        }
        let profile = URL(fileURLWithPath: cachePath).deletingLastPathComponent()
        guard profile.lastPathComponent.hasPrefix("Telegram_") || profile.lastPathComponent.hasPrefix("WhatsAppMd_") else {
            return .failed("This account does not support widget replies.")
        }
        let directory = profile.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("widget-replies").path
        var st = stat()
        guard lstat(directory, &st) == 0, st.st_mode & S_IFMT == S_IFDIR,
              st.st_uid == getuid(), st.st_mode & 0o077 == 0,
              let marker = secureRead(directory + "/server") else {
            return .failed(pollAction != nil ? "Start or restart nchat to enable widget polls." :
                (markRead ? markReadNotRunning : "Start or restart nchat to send messages. Draft kept."))
        }
        let server = marker.split(separator: " ")
        guard server.count >= 2, let pid = Int32(server[0]), pid > 1, kill(pid, 0) == 0,
              server[1].count == 32, server[1].allSatisfy({ "0123456789abcdef".contains($0) }) else {
            return .failed(pollAction != nil ? "Start nchat to load or vote on this poll." :
                (markRead ? markReadNotRunning : "nchat is not running. Draft kept."))
        }
        if markRead && (server.count < 3 || server[2] != "read-v1") {
            return .failed("Restart nchat to enable Mark as read.")
        }
        if pollAction != nil && !server.contains("poll-v1") {
            return .failed("Restart nchat to enable widget polls.")
        }
        let id = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        let path = directory + "/" + id
        let fields = [profile.lastPathComponent, chatID, referenceID, text]
        let payload = String(server[1]) + "\n" + fields.map { value in
            value.utf8.map { String(format: "%02x", $0) }.joined()
        }.joined(separator: "\n") + "\n"
        guard secureRead(directory + "/server") == marker else { return .failed("nchat restarted. Try again.") }
        let suffix = pollAction.map { "." + $0 } ?? (markRead ? ".read" : ".request")
        guard payload.utf8.count <= 40000 else { return .failed("Too many message details. Reopen the widget and retry.") }
        do { try writeRequest(payload, path: path + suffix) }
        catch { return .failed(markRead ? "Couldn't submit the read request. Please retry." : "Could not submit the message. Draft kept.") }
        // Never resend automatically after timeout or a lost acknowledgement.
        defer {
            unlink(path + suffix)
            if pollAction == "poll" { unlink(path + ".result.poll-data") }
        }
        let deadline = Date().addingTimeInterval(30)
        while Date() < deadline {
            switch secureRead(path + ".result") {
            case "accepted":
                if pollAction == "poll" {
                    guard let raw = secureRead(path + ".result.poll-data", maxBytes: 128000) else {
                        return .failed("Couldn't read poll results. Refresh to retry.")
                    }
                    pollData?(raw)
                }
                return .accepted
            case "failed": return .failed(pollAction != nil ? "Couldn't complete the poll action. Refresh results and try again." :
                (markRead ? markReadPossiblePartial : "nchat reported a send failure. Draft kept."))
            case "rejected": return .failed(pollAction != nil ? "This poll is unavailable. Reopen the preview and retry." :
                (markRead ? "Read request rejected. Reopen the widget and retry." : "Message rejected before sending. Reopen the chat preview and try again."))
            default: break
            }
            if secureRead(directory + "/server") != marker || kill(pid, 0) != 0 { return .unknown }
            Thread.sleep(forTimeInterval: 0.2)
        }
        return .unknown
    }
}
