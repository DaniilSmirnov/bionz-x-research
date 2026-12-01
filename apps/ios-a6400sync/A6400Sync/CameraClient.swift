import Foundation
import zlib

enum CameraError: LocalizedError {
    case http(String, Int, String)
    case shortBody(expected: Int64, got: Int64)
    case sizeMismatch(local: Int64, server: Int64)
    case crcMismatch(local: String, server: String)
    case rangeNotSatisfiable
    case fileChanged
    case badResponse(String)

    var errorDescription: String? {
        switch self {
        case let .http(path, code, body): return "\(path): HTTP \(code) \(body)"
        case let .shortBody(e, g): return "Обрыв: получено \(g) из \(e) байт"
        case let .sizeMismatch(l, s): return "Размер не совпал: \(l) ≠ \(s)"
        case let .crcMismatch(l, s): return "CRC32 не совпал: \(l) ≠ \(s)"
        case .rangeNotSatisfiable: return "Range не принят, качаю заново"
        case .fileChanged: return "Файл на карте изменился, качаю заново"
        case let .badResponse(m): return m
        }
    }
}

/// FIFO async mutex. The camera's server is single-threaded (one worker, and
/// /events holds it for up to 20 s), so every request goes through one lane.
actor SerialLane {
    private var busy = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    func run<T>(_ body: () async throws -> T) async rethrows -> T {
        if busy {
            await withCheckedContinuation { waiters.append($0) }
        } else {
            busy = true
        }
        defer {
            if waiters.isEmpty { busy = false } else { waiters.removeFirst().resume() }
        }
        return try await body()
    }
}

struct DownloadResult {
    var size: Int64
    var crc32: String
    var resumedFrom: Int64
}

/// HTTP client for the WiFiSync server on TCP :8765.
final class CameraClient: @unchecked Sendable {
    let host: String
    let port: Int
    private let lane = SerialLane()
    private let session: URLSession

    init(host: String, port: Int = 8765) {
        self.host = host
        self.port = port
        let cfg = URLSessionConfiguration.ephemeral
        cfg.httpMaximumConnectionsPerHost = 1
        cfg.timeoutIntervalForRequest = 30
        cfg.timeoutIntervalForResource = 60 * 60
        cfg.waitsForConnectivity = false
        cfg.allowsCellularAccess = false   // the camera is only ever on Wi-Fi / hotspot
        cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
        cfg.urlCache = nil
        session = URLSession(configuration: cfg)
    }

    func url(_ path: String) -> URL { URL(string: "http://\(host):\(port)\(path)")! }

    private func request(_ path: String, method: String = "GET", timeout: TimeInterval = 15) -> URLRequest {
        var r = URLRequest(url: url(path), cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: timeout)
        r.httpMethod = method
        r.setValue("close", forHTTPHeaderField: "Connection")   // the server always closes
        return r
    }

    private func data(_ req: URLRequest) async throws -> (Data, HTTPURLResponse) {
        try await lane.run {
            let (d, resp) = try await session.data(for: req)
            guard let http = resp as? HTTPURLResponse else { throw CameraError.badResponse("не HTTP") }
            return (d, http)
        }
    }

    private func json<T: Decodable>(_ path: String, timeout: TimeInterval = 15) async throws -> T {
        let (d, r) = try await data(request(path, timeout: timeout))
        guard r.statusCode == 200 else {
            throw CameraError.http(path, r.statusCode, String(decoding: d.prefix(120), as: UTF8.self))
        }
        return try JSONDecoder().decode(T.self, from: d)
    }

    func status(timeout: TimeInterval = 8) async throws -> CameraStatus {
        try await json("/status", timeout: timeout)
    }

    func manifest(since: Int) async throws -> ManifestPage {
        try await json("/manifest?since=\(since)")
    }

    /// Follows the server's bounded pages until the manifest is exhausted.
    func manifestAll(since: Int) async throws -> [ManifestEntry] {
        var out: [ManifestEntry] = []
        var cur = since
        for _ in 0..<64 {
            let page = try await manifest(since: cur)
            guard let last = page.files.last else { break }
            out.append(contentsOf: page.files)
            if last.seqId <= cur { break }
            cur = last.seqId
        }
        return out
    }

    /// Long poll: the server holds it up to 20 s.
    func waitEvent(since: Int) async throws -> EventsAnswer {
        try await json("/events?since=\(since)", timeout: 28)
    }

    /// Embedded JPEG of a queued .ARW; nil when the camera has none (404/422).
    func preview(seq: Int) async throws -> Data? {
        let (d, r) = try await data(request("/preview/\(seq)", timeout: 20))
        switch r.statusCode {
        case 200 where d.count >= 4 && d[0] == 0xFF && d[1] == 0xD8: return d
        case 200, 404, 422: return nil
        default: throw CameraError.http("/preview/\(seq)", r.statusCode, String(decoding: d.prefix(80), as: UTF8.self))
        }
    }

    func ack(seq: Int, size: Int64, crc32: String) async throws -> AckAnswer {
        var req = request("/ack/\(seq)", method: "POST")
        req.setValue("application/json", forHTTPHeaderField: "Content-Type")
        req.httpBody = try JSONSerialization.data(withJSONObject: ["size": size, "crc32": crc32])
        let (d, r) = try await data(req)
        if r.statusCode == 409 { throw CameraError.fileChanged }
        guard r.statusCode == 200 else {
            throw CameraError.http("/ack/\(seq)", r.statusCode, String(decoding: d.prefix(120), as: UTF8.self))
        }
        return try JSONDecoder().decode(AckAnswer.self, from: d)
    }

    /// CRC-32 the server holds for `seq` (lowercase hex), or "" if unknown.
    func manifestCRC(seq: Int) async throws -> String {
        let page = try await manifest(since: seq - 1)
        return page.files.first(where: { $0.seqId == seq })?.crc32?.lowercased() ?? ""
    }

    /// Downloads /file/<seq> into `part`, resuming from its current size with Range.
    /// Verifies length, X-File-Size and CRC-32 (re-reading the manifest when the
    /// server answered `X-CRC32: pending`). On a CRC mismatch the .part is deleted;
    /// on any other failure it is kept so the next call resumes.
    func download(seq: Int, to part: URL, progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> DownloadResult {
        let fm = FileManager.default
        var offset: Int64 = 0
        if let a = try? fm.attributesOfItem(atPath: part.path), let s = a[.size] as? NSNumber {
            offset = s.int64Value
        }
        var req = request("/file/\(seq)", timeout: 30)
        if offset > 0 { req.setValue("bytes=\(offset)-", forHTTPHeaderField: "Range") }

        let streamed = try await lane.run { () -> StreamResult in
            try await Streamer(session: session).run(req, part: part, offset: offset, progress: progress)
        }
        if streamed.status == 416 {
            try? fm.removeItem(at: part)
            throw CameraError.rangeNotSatisfiable
        }
        if streamed.status == 404 {
            throw CameraError.http("/file/\(seq)", 404, "нет в очереди")
        }
        let total = streamed.totalOnDisk
        if streamed.serverSize > 0 && total != streamed.serverSize {
            throw CameraError.sizeMismatch(local: total, server: streamed.serverSize)
        }
        let local = try crc32Hex(of: part)
        var server = streamed.serverCRC
        if server == "pending" { server = try await manifestCRC(seq: seq) }
        if !server.isEmpty && server != local {
            try? fm.removeItem(at: part)
            throw CameraError.crcMismatch(local: local, server: server)
        }
        return DownloadResult(size: total, crc32: local, resumedFrom: streamed.resumedFrom)
    }
}

struct StreamResult {
    var status: Int
    var serverSize: Int64
    var serverCRC: String
    var totalOnDisk: Int64
    var resumedFrom: Int64
}

/// Streams one response body straight to a file (URLSession delegate, so a
/// 25 MB .ARW never sits in memory).
private final class Streamer: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    private let session: URLSession
    private var handle: FileHandle?
    private var cont: CheckedContinuation<StreamResult, Error>?
    private var result = StreamResult(status: 0, serverSize: 0, serverCRC: "", totalOnDisk: 0, resumedFrom: 0)
    private var expected: Int64 = -1
    private var written: Int64 = 0
    private var part: URL!
    private var offset: Int64 = 0
    private var progress: (@Sendable (Int64, Int64) -> Void)?
    private var lastReport = Date.distantPast
    private var failure: Error?

    init(session: URLSession) { self.session = session }

    func run(_ req: URLRequest, part: URL, offset: Int64, progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> StreamResult {
        self.part = part
        self.offset = offset
        self.progress = progress
        let task = session.dataTask(with: req)
        task.delegate = self
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { c in
                self.cont = c
                task.resume()
            }
        } onCancel: { task.cancel() }
    }

    func urlSession(_ s: URLSession, dataTask: URLSessionDataTask, didReceive response: URLResponse,
                    completionHandler: @escaping (URLSession.ResponseDisposition) -> Void) {
        guard let http = response as? HTTPURLResponse else { completionHandler(.cancel); return }
        result.status = http.statusCode
        guard http.statusCode == 200 || http.statusCode == 206 else { completionHandler(.allow); return }
        result.serverSize = Int64(http.value(forHTTPHeaderField: "X-File-Size") ?? "") ?? 0
        result.serverCRC = (http.value(forHTTPHeaderField: "X-CRC32") ?? "").lowercased()
        expected = http.expectedContentLength
        let fm = FileManager.default
        do {
            if http.statusCode == 200 || offset == 0 {
                offset = 0                     // server ignored Range: start over
                fm.createFile(atPath: part.path, contents: nil)
                handle = try FileHandle(forWritingTo: part)
                try handle?.truncate(atOffset: 0)
            } else {
                handle = try FileHandle(forWritingTo: part)
                try handle?.seekToEnd()
            }
            result.resumedFrom = offset
            completionHandler(.allow)
        } catch {
            failure = error
            completionHandler(.cancel)
        }
    }

    func urlSession(_ s: URLSession, dataTask: URLSessionDataTask, didReceive data: Data) {
        guard let handle, failure == nil else { return }
        do {
            try handle.write(contentsOf: data)
            written += Int64(data.count)
            let now = Date()
            if now.timeIntervalSince(lastReport) > 0.15 {
                lastReport = now
                progress?(offset + written, result.serverSize)
            }
        } catch {
            failure = error
            dataTask.cancel()
        }
    }

    func urlSession(_ s: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        defer { cont = nil }
        if let handle {
            try? handle.synchronize()
            try? handle.close()
        }
        if let e = failure ?? error { cont?.resume(throwing: e); return }
        if result.status == 200 || result.status == 206 {
            if expected >= 0 && written != expected {
                cont?.resume(throwing: CameraError.shortBody(expected: expected, got: written)); return
            }
            result.totalOnDisk = offset + written
            progress?(result.totalOnDisk, result.serverSize)
        }
        cont?.resume(returning: result)
    }
}

func crc32Hex(of url: URL) throws -> String {
    let h = try FileHandle(forReadingFrom: url)
    defer { try? h.close() }
    var crc: uLong = 0
    while let chunk = try h.read(upToCount: 1 << 20), !chunk.isEmpty {
        crc = chunk.withUnsafeBytes { buf in
            zlib.crc32(crc, buf.bindMemory(to: Bytef.self).baseAddress, uInt(buf.count))
        }
    }
    return String(format: "%08x", UInt32(truncatingIfNeeded: crc))
}
