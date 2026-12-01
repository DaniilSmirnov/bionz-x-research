import Foundation

/// GET /status (only the fields the app uses; the server sends many more).
struct CameraStatus: Decodable, Equatable {
    var cameraId: String
    var fw: String?
    var queueHead: Int
    var ack: Int
    var queueLen: Int?
    var queueReady: Int?
    var bytesPending: Int64?
    var apUp: Int?
    var weakPassphrase: Int?
    var ringFree: Int?
    var powerState: Int?
    var apChanspec: Int?
    var apWidth: Int?
    var uptimeMs: Int64?
    var filesServed: Int?
    var errors: Int?
    var xferKib: Int64?
    var xferSendMs: Int64?
    var xferReadMs: Int64?
    var captures: Int?
    var ackMode: String?

    enum CodingKeys: String, CodingKey {
        case cameraId = "camera_id", fw
        case queueHead = "queue_head", ack
        case queueLen = "queue_len", queueReady = "queue_ready"
        case bytesPending = "bytes_pending", apUp = "ap_up"
        case weakPassphrase = "weak_passphrase", ringFree = "ring_free"
        case powerState = "power_state", apChanspec = "ap_chanspec", apWidth = "ap_width"
        case uptimeMs = "uptime_ms", filesServed = "files_served", errors
        case xferKib = "xfer_kib", xferSendMs = "xfer_send_ms", xferReadMs = "xfer_read_ms"
        case captures, ackMode = "ack_mode"
    }

    var powerText: String {
        switch powerState {
        case 2: return "активна"
        case 1: return "ожидание"
        case 0: return "выключена"
        default: return "—"
        }
    }
}

/// One entry of GET /manifest?since=N.
struct ManifestEntry: Decodable, Hashable, Identifiable {
    var seqId: Int
    var name: String
    var ext: String?
    var size: Int64
    var mtime: Int64?
    var crc32: String?
    var folder: String?

    var id: Int { seqId }

    enum CodingKeys: String, CodingKey {
        case seqId = "seq_id", name, ext, size, mtime, crc32, folder
    }

    /// Identity on the card: DCF folder + name (bare name when the server does not name the folder).
    var fileKey: String {
        if let folder, !folder.isEmpty { return "\(folder)/\(name)" }
        return name
    }

    var isRaw: Bool { name.lowercased().hasSuffix(".arw") }
}

struct ManifestPage: Decodable {
    var since: Int
    var head: Int
    var files: [ManifestEntry]
}

struct EventsAnswer: Decodable {
    var head: Int?
    var woke: Bool?
}

struct AckAnswer: Decodable {
    var acked: Bool?
    var ack: Int?
    var head: Int?
    var duplicate: Bool?
}
