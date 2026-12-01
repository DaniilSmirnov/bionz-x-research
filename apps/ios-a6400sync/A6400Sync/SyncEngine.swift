import Foundation
import ImageIO
import Observation
import UIKit
import UniformTypeIdentifiers

struct GalleryItem: Identifiable, Hashable {
    enum State: Hashable {
        case queued
        case downloading(Double)
        case saved(inPhotos: Bool)
        case failed(String)
    }
    var id: String               // camera + store key
    var camera: String
    var seq: Int
    var name: String
    var size: Int64
    var state: State
    var thumb: URL?
    var assetId: String?
    var gradedAssetId: String?
    var localFile: URL?
    var date: Date?

    var isRaw: Bool { name.lowercased().hasSuffix(".arw") }
    var onPhone: Bool { if case .saved = state { return true } else { return false } }
}

/// Plain-words explanation of why photos are not coming through.
enum Trouble: Equatable {
    case storageFull, saveRefused, damaged, cameraRefused, other(String)

    var title: String {
        switch self {
        case .storageFull: return "Память телефона заполнена"
        case .saveRefused: return "Фото не сохраняются на телефоне"
        case .damaged: return "Снимок пришёл повреждённым"
        case .cameraRefused: return "Камера отказала в выдаче снимка"
        case .other: return "Снимки не приходят"
        }
    }

    var hint: String {
        switch self {
        case .storageFull: return "Освободите место: снимки придут сами."
        case .saveRefused: return "Проверьте доступ к «Фото» в Настройках iOS и повторите."
        case .damaged: return "Приложение само запросит его у камеры ещё раз."
        case .cameraRefused: return "Если повторяется, выключите и включите WiFiSync на камере."
        case .other(let m): return m
        }
    }

    static func from(_ error: Error) -> Trouble {
        let ns = error as NSError
        if ns.domain == NSCocoaErrorDomain && ns.code == NSFileWriteOutOfSpaceError { return .storageFull }
        if ns.domain == NSPOSIXErrorDomain && ns.code == Int(ENOSPC) { return .storageFull }
        if ns.domain == "PHPhotosErrorDomain" { return .saveRefused }
        switch error as? CameraError {
        case .crcMismatch?, .sizeMismatch?, .shortBody?: return .damaged
        case .http(_, let code, _)? where code >= 400: return .cameraRefused
        default: return .other(error.localizedDescription)
        }
    }
}

@MainActor
@Observable
final class SyncEngine {
    enum Phase: Equatable {
        case idle, searching, syncing, waiting, error(String)
    }

    // Settings
    var ssid: String { didSet { UserDefaults.standard.set(ssid, forKey: "ssid") } }
    var passphrase: String { didSet { Keychain.set("psk", passphrase) } }
    var manualHost: String { didSet { UserDefaults.standard.set(manualHost, forKey: "manualHost") } }
    var port: Int { didSet { UserDefaults.standard.set(port, forKey: "port") } }
    var saveToPhotos: Bool { didSet { UserDefaults.standard.set(saveToPhotos, forKey: "saveToPhotos") } }
    var useAlbum: Bool { didSet { UserDefaults.standard.set(useAlbum, forKey: "useAlbum") } }
    var keepCopyInFiles: Bool { didSet { UserDefaults.standard.set(keepCopyInFiles, forKey: "keepCopy") } }
    /// /preview/<seq> has not been run against a real A6400 .ARW yet: off by default.
    var rawPreviews: Bool { didSet { UserDefaults.standard.set(rawPreviews, forKey: "rawPreviews") } }
    var keepScreenOn: Bool { didSet { UserDefaults.standard.set(keepScreenOn, forKey: "keepScreenOn"); applyIdle() } }

    // Live state
    private(set) var phase: Phase = .idle
    private(set) var host: String?
    private(set) var status: CameraStatus?
    private(set) var items: [GalleryItem] = []
    private(set) var log: [String] = []
    private(set) var trouble: Trouble?
    private(set) var sessionCount = 0
    private(set) var sessionBytes: Int64 = 0
    private(set) var current: String?              // file being received
    private(set) var passTotal = 0                  // files in this pass
    private(set) var passDone = 0
    private(set) var remainingBytes: Int64 = 0
    private(set) var rate: Double = 0               // bytes/s, smoothed
    private(set) var lastPhotoAt: Date?
    private(set) var priority: Set<Int> = []
    var running: Bool { task != nil }
    var currentCamera: String? { status?.cameraId ?? UserDefaults.standard.string(forKey: "lastCamera") }

    var eta: TimeInterval? {
        guard rate > 1000, remainingBytes > 0 else { return nil }
        return Double(remainingBytes) / rate
    }

    /// Set by the app: the look graded onto every photo that arrives.
    var autoApply: () -> SavedLook? = { nil }
    var onGraded: (RecentEdit) -> Void = { _ in }

    private let store = SyncStore()
    private var task: Task<Void, Never>?
    private var waitTask: Task<EventsAnswer, Error>?
    private var client: CameraClient?
    private var bgTask: UIBackgroundTaskIdentifier = .invalid

    init() {
        let d = UserDefaults.standard
        ssid = d.string(forKey: "ssid") ?? "A6400-5G-SYNC"
        passphrase = Keychain.get("psk") ?? ""
        manualHost = d.string(forKey: "manualHost") ?? ""
        port = d.object(forKey: "port") as? Int ?? 8765
        saveToPhotos = d.object(forKey: "saveToPhotos") as? Bool ?? true
        useAlbum = d.object(forKey: "useAlbum") as? Bool ?? true
        keepCopyInFiles = d.object(forKey: "keepCopy") as? Bool ?? false
        rawPreviews = d.object(forKey: "rawPreviews") as? Bool ?? false
        keepScreenOn = d.object(forKey: "keepScreenOn") as? Bool ?? true
        loadHistory()
    }

    // MARK: control

    func start() {
        guard task == nil else { return }
        applyIdle()
        task = Task { [weak self] in await self?.run() }
    }

    func stop() {
        task?.cancel()
        waitTask?.cancel()
        task = nil
        client = nil
        phase = .idle
        current = nil
        UIApplication.shared.isIdleTimerDisabled = false
        endBackground()
    }

    private func applyIdle() {
        UIApplication.shared.isIdleTimerDisabled = running && keepScreenOn
    }

    /// "Забрать сейчас": this photo goes next, ahead of the queue.
    func prioritize(_ item: GalleryItem) {
        priority.insert(item.seq)
        waitTask?.cancel()     // stop a long-poll so the request goes out now
        note("Следующим: \(item.name)")
    }

    func retryNow() {
        trouble = nil
        waitTask?.cancel()
        if !running { start() }
    }

    /// The phone has just sent the camera another Wi-Fi network: forget the old
    /// address and search again (the camera's AP, then the phone's own networks).
    func cameraChangedNetwork() {
        client = nil
        host = nil
        trouble = nil
        waitTask?.cancel()
        note("Камера переходит в другую сеть, ищу её…")
        if !running { start() }
    }

    func enteredBackground() {
        guard running, bgTask == .invalid else { return }
        bgTask = UIApplication.shared.beginBackgroundTask(withName: "camera-sync") { [weak self] in
            Task { @MainActor in self?.endBackground() }
        }
    }

    func enteredForeground() { endBackground() }

    private func endBackground() {
        if bgTask != .invalid {
            UIApplication.shared.endBackgroundTask(bgTask)
            bgTask = .invalid
        }
    }

    private func note(_ s: String) {
        let t = Date().formatted(date: .omitted, time: .standard)
        log.append("\(t) \(s)")
        if log.count > 300 { log.removeFirst(log.count - 300) }
    }

    // MARK: main loop

    private func run() async {
        if saveToPhotos, !(await PhotoSaver.authorize()) {
            note("Нет доступа к Фото: файлы останутся в «Файлы → A6400 Sync»")
        }
        var failures = 0
        while !Task.isCancelled {
            do {
                let c = try await connect()
                let st = try await c.status()
                status = st
                remainingBytes = st.bytesPending ?? 0
                UserDefaults.standard.set(st.cameraId, forKey: "lastCamera")
                failures = 0

                await retryPendingImports(cam: st.cameraId)
                var entries = try await c.manifestAll(since: 0).sorted { $0.seqId < $1.seqId }
                showQueue(entries, cam: st.cameraId)
                if entries.isEmpty {
                    phase = .waiting
                    passTotal = 0; passDone = 0; current = nil
                    trouble = nil
                    let since = st.queueHead
                    let w = Task { try await c.waitEvent(since: since) }
                    waitTask = w
                    _ = try? await w.value
                    waitTask = nil
                    try Task.checkCancellation()
                    continue
                }
                phase = .syncing
                passTotal = entries.count
                passDone = 0
                remainingBytes = entries.reduce(0) { $0 + $1.size }
                try await fetchPreviews(entries, cam: st.cameraId, client: c)
                var progressed = false
                while !entries.isEmpty {
                    try Task.checkCancellation()
                    let i = entries.firstIndex { priority.contains($0.seqId) } ?? 0
                    let e = entries.remove(at: i)
                    priority.remove(e.seqId)
                    if await process(e, cam: st.cameraId, client: c) { progressed = true }
                    passDone += 1
                    remainingBytes = max(0, remainingBytes - e.size)
                }
                current = nil
                status = try? await c.status()
                if !progressed { try await Task.sleep(for: .seconds(3)) }   // nothing moved: don't spin
            } catch is CancellationError {
                break
            } catch {
                if Task.isCancelled { break }
                failures += 1
                phase = .error(error.localizedDescription)
                note("Ошибка: \(error.localizedDescription)")
                if failures >= 3 { client = nil }   // search again
                try? await Task.sleep(for: .seconds(min(2 * failures, 10)))
            }
        }
    }

    private func connect() async throws -> CameraClient {
        if let client { return client }
        phase = .searching
        let manual = manualHost.trimmingCharacters(in: .whitespaces)
        if !manual.isEmpty {
            let parts = manual.split(separator: ":")
            let c = CameraClient(host: String(parts[0]), port: parts.count > 1 ? Int(parts[1]) ?? port : port)
            _ = try await c.status()
            return adopt(c)
        }
        // The camera AP answers at 192.168.122.1; give association + DHCP a few seconds.
        let ap = CameraClient(host: "192.168.122.1", port: port)
        for _ in 0..<4 {
            if (try? await ap.status(timeout: 2)) != nil { return adopt(ap) }
            try await Task.sleep(for: .seconds(1))
        }
        note("Ищу камеру в локальной сети…")
        if let (h, _) = await Discovery.find(port: port) {
            return adopt(CameraClient(host: h, port: port))
        }
        throw CameraError.badResponse("Камера не найдена. Подключитесь к Wi-Fi \(ssid) и включите WiFiSync")
    }

    private func adopt(_ c: CameraClient) -> CameraClient {
        client = c
        host = "\(c.host):\(c.port)"
        note("Камера: \(c.host):\(c.port)")
        return c
    }

    // MARK: files

    private func key(_ e: ManifestEntry) -> String { "\(e.fileKey)#\(e.size)" }
    private func itemId(_ cam: String, _ k: String) -> String { "\(cam)|\(k)" }

    private func fetchPreviews(_ entries: [ManifestEntry], cam: String, client c: CameraClient) async throws {
        guard rawPreviews else { return }
        for e in entries where e.isRaw && !store.has(cam, key: key(e)) {
            let url = thumbURL(cam: cam, key: key(e))
            if FileManager.default.fileExists(atPath: url.path) { continue }
            if let jpeg = try await c.preview(seq: e.seqId) {
                try? (Self.thumbnail(data: jpeg) ?? jpeg).write(to: url)
                update(itemId(cam, key(e))) { $0.thumb = url }
            }
        }
    }

    @discardableResult
    private func process(_ e: ManifestEntry, cam: String, client c: CameraClient) async -> Bool {
        let k = key(e)
        let id = itemId(cam, k)
        let fm = FileManager.default
        do {
            if let saved = store.record(cam).files[k] {
                // Saved earlier but the ack never landed: just acknowledge it.
                let a = try await c.ack(seq: e.seqId, size: saved.size, crc32: saved.crc32)
                store.markSaved(cam, key: k, file: saved, ack: a.ack)
                update(id) { $0.state = .saved(inPhotos: saved.inPhotos) }
                return true
            }
            current = e.name
            update(id) { $0.state = .downloading(0) }
            let part = SyncStore.partsDir.appendingPathComponent("\(cam)-\(e.seqId)-\(e.name).part")
            let started = Date()
            let res = try await c.download(seq: e.seqId, to: part) { [weak self] got, total in
                let frac = total > 0 ? Double(got) / Double(total) : 0
                Task { @MainActor in self?.update(id) { $0.state = .downloading(frac) } }
            }
            let name = store.localName(cam, key: k, entry: e)
            let final = SyncStore.photosDir.appendingPathComponent(name)
            try? fm.removeItem(at: final)
            try fm.moveItem(at: part, to: final)

            let thumb = thumbURL(cam: cam, key: k)
            if !fm.fileExists(atPath: thumb.path), let t = Self.thumbnail(url: final) { try? t.write(to: thumb) }

            // The bytes are on disk and verified: record, then acknowledge.
            var rec = SavedFile(seq: e.seqId, name: name, size: res.size, crc32: res.crc32,
                                savedAt: Date(), inPhotos: false, localPath: "A6400/\(name)")
            store.markSaved(cam, key: k, file: rec, ack: nil)
            let a: AckAnswer
            do {
                a = try await c.ack(seq: e.seqId, size: res.size, crc32: res.crc32)
            } catch CameraError.fileChanged {
                // Still being written on the card: drop our copy, the next pass sends it whole.
                try? fm.removeItem(at: final)
                store.remove(cam, key: k)
                throw CameraError.fileChanged
            }
            store.markSaved(cam, key: k, file: rec, ack: a.ack)

            let secs = Date().timeIntervalSince(started)
            let moved = Double(res.size - res.resumedFrom)
            if secs > 0.05 {
                let r = moved / secs
                rate = rate == 0 ? r : rate * 0.6 + r * 0.4
            }
            rec = await importToPhotos(rec, cam: cam, key: k)
            sessionCount += 1
            sessionBytes += res.size
            lastPhotoAt = Date()
            trouble = nil
            note("✓ \(name) \(ByteCountFormatter.string(fromByteCount: res.size, countStyle: .file))"
                 + (res.resumedFrom > 0 ? " (докачка с \(res.resumedFrom))" : "")
                 + String(format: ", %.1f МБ/с", moved / max(secs, 0.001) / 1_048_576))
            let r2 = rec
            update(id) {
                $0.state = .saved(inPhotos: r2.inPhotos)
                $0.assetId = r2.assetId
                $0.gradedAssetId = r2.gradedAssetId
                $0.localFile = r2.localPath.map { SyncStore.docs.appendingPathComponent($0) }
                $0.date = r2.savedAt
                if fm.fileExists(atPath: thumb.path) { $0.thumb = thumb }
            }
            return true
        } catch {
            if error is CancellationError { return false }
            note("✗ \(e.name): \(error.localizedDescription)")
            trouble = .from(error)
            update(id) { $0.state = .failed(error.localizedDescription) }
            return false
        }
    }

    /// Original into Photos, then (if set) a graded copy with the auto-apply look.
    private func importToPhotos(_ rec: SavedFile, cam: String, key k: String) async -> SavedFile {
        var rec = rec
        guard let rel = rec.localPath else { return rec }
        let file = SyncStore.docs.appendingPathComponent(rel)
        if saveToPhotos && !rec.inPhotos {
            do {
                rec.assetId = try await PhotoSaver.save(file, toAlbum: useAlbum)
                rec.inPhotos = true
            } catch {
                trouble = .saveRefused
                note("Фото: не удалось импортировать \(rec.name) (\(error.localizedDescription)); файл в «Файлы»")
            }
        }
        if let look = autoApply(), rec.gradedAssetId == nil {
            if let graded = await grade(file: file, look: look, cam: cam, key: k) {
                rec.gradedAssetId = graded
                rec.gradedLook = look.name
            }
        }
        if rec.inPhotos && !keepCopyInFiles {
            try? FileManager.default.removeItem(at: file)
            rec.localPath = nil
        }
        store.markSaved(cam, key: k, file: rec, ack: nil)
        return rec
    }

    private func grade(file: URL, look: SavedLook, cam: String, key k: String) async -> String? {
        let stem = file.deletingPathExtension().lastPathComponent
        let out = FileManager.default.temporaryDirectory.appendingPathComponent("\(stem)_\(look.name).jpg")
        let ok: Bool = await Task.detached(priority: .utility) {
            guard let img = LookEngine.load(url: file),
                  let jpeg = LookEngine.jpeg(LookEngine.render(look.settings, img)) else { return false }
            return (try? jpeg.write(to: out)) != nil
        }.value
        guard ok else { note("Автоприменение: не удалось обработать \(file.lastPathComponent)"); return nil }
        defer { try? FileManager.default.removeItem(at: out) }
        do {
            let id = try await PhotoSaver.save(out, toAlbum: useAlbum)
            note("◐ \(stem): \(look.name)")
            onGraded(RecentEdit(name: file.lastPathComponent, lookName: look.name, date: Date(),
                                thumb: thumbURL(cam: cam, key: k).lastPathComponent))
            return id
        } catch {
            note("Автоприменение: не сохранилось (\(error.localizedDescription))")
            return nil
        }
    }

    private func retryPendingImports(cam: String) async {
        guard saveToPhotos else { return }
        for (k, rec) in store.record(cam).files where !rec.inPhotos && rec.localPath != nil {
            let r = await importToPhotos(rec, cam: cam, key: k)
            if r.inPhotos { update(itemId(cam, k)) { $0.state = .saved(inPhotos: true); $0.assetId = r.assetId } }
        }
    }

    // MARK: gallery & history

    func thumbURL(cam: String, key: String) -> URL {
        let safe = "\(cam)-\(key)".map { $0.isLetter || $0.isNumber || $0 == "." || $0 == "-" ? $0 : "_" }
        return SyncStore.previewsDir.appendingPathComponent(String(safe) + ".jpg")
    }

    /// Cameras with photo counts, most recent first.
    var cameras: [(id: String, count: Int, last: Date?)] {
        store.cameras.map { (id: $0.key, count: $0.value.files.count, last: $0.value.files.values.map(\.savedAt).max()) }
            .sorted { ($0.last ?? .distantPast) > ($1.last ?? .distantPast) }
    }

    private func loadHistory() {
        var all: [GalleryItem] = []
        let fm = FileManager.default
        for (cam, rec) in store.cameras {
            for (k, r) in rec.files {
                let t = thumbURL(cam: cam, key: k)
                all.append(GalleryItem(id: itemId(cam, k), camera: cam, seq: r.seq, name: r.name, size: r.size,
                                       state: .saved(inPhotos: r.inPhotos),
                                       thumb: fm.fileExists(atPath: t.path) ? t : nil,
                                       assetId: r.assetId, gradedAssetId: r.gradedAssetId,
                                       localFile: r.localPath.map { SyncStore.docs.appendingPathComponent($0) },
                                       date: r.savedAt))
            }
        }
        items = all.sorted { ($0.date ?? .distantPast) > ($1.date ?? .distantPast) }
        lastPhotoAt = items.first?.date
    }

    private func showQueue(_ entries: [ManifestEntry], cam: String) {
        var known = Set(items.map(\.id))
        var new: [GalleryItem] = []
        for e in entries.reversed() where !known.contains(itemId(cam, key(e))) {
            let t = thumbURL(cam: cam, key: key(e))
            new.append(GalleryItem(id: itemId(cam, key(e)), camera: cam, seq: e.seqId, name: e.name, size: e.size,
                                   state: .queued, thumb: FileManager.default.fileExists(atPath: t.path) ? t : nil))
            known.insert(itemId(cam, key(e)))
        }
        // Drop queued tiles the camera no longer lists (acked elsewhere).
        let live = Set(entries.map { itemId(cam, key($0)) })
        items.removeAll { $0.camera == cam && $0.state == .queued && !live.contains($0.id) }
        items.insert(contentsOf: new, at: 0)
    }

    private func update(_ id: String, _ f: (inout GalleryItem) -> Void) {
        guard let i = items.firstIndex(where: { $0.id == id }) else { return }
        f(&items[i])
    }

    func forget(camera: String) {
        store.forget(camera)
        items.removeAll { $0.camera == camera }
    }

    func clearAllHistory() {
        for c in store.cameras.keys { store.forget(c) }
        items = []
    }

    // MARK: thumbnails

    nonisolated static func thumbnail(url: URL) -> Data? {
        guard let src = CGImageSourceCreateWithURL(url as CFURL, nil) else { return nil }
        return thumbnail(src)
    }

    nonisolated static func thumbnail(data: Data) -> Data? {
        guard let src = CGImageSourceCreateWithData(data as CFData, nil) else { return nil }
        return thumbnail(src)
    }

    nonisolated private static func thumbnail(_ src: CGImageSource) -> Data? {
        let opts: [CFString: Any] = [kCGImageSourceCreateThumbnailFromImageAlways: true,
                                     kCGImageSourceCreateThumbnailWithTransform: true,
                                     kCGImageSourceThumbnailMaxPixelSize: 480]
        guard let img = CGImageSourceCreateThumbnailAtIndex(src, 0, opts as CFDictionary) else { return nil }
        return UIImage(cgImage: img).jpegData(compressionQuality: 0.8)
    }
}
