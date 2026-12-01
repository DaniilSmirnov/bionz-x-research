import Foundation
import Photos
import Security

/// What the phone already has, per camera: the ack watermark it saw and the
/// files (keyed by DCF folder + name) it saved and acknowledged.
struct SavedFile: Codable, Hashable {
    var seq: Int
    var name: String
    var size: Int64
    var crc32: String
    var savedAt: Date
    var inPhotos: Bool
    var localPath: String?     // relative to Documents, when a copy is kept in Files
    var assetId: String?       // the original in Photos
    var gradedAssetId: String? // the auto-applied copy in Photos
    var gradedLook: String?
}

struct CameraRecord: Codable {
    var ack: Int = 0
    var files: [String: SavedFile] = [:]
}

final class SyncStore {
    private(set) var cameras: [String: CameraRecord] = [:]
    private let url: URL

    static let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
    static let photosDir = docs.appendingPathComponent("A6400", isDirectory: true)
    static let partsDir: URL = {
        let u = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("parts", isDirectory: true)
        try? FileManager.default.createDirectory(at: u, withIntermediateDirectories: true)
        return u
    }()
    static let previewsDir: URL = {
        let u = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("previews", isDirectory: true)
        try? FileManager.default.createDirectory(at: u, withIntermediateDirectories: true)
        return u
    }()

    init() {
        let dir = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        url = dir.appendingPathComponent("sync-state.json")
        if let d = try? Data(contentsOf: url),
           let c = try? JSONDecoder().decode([String: CameraRecord].self, from: d) {
            cameras = c
        }
        try? FileManager.default.createDirectory(at: Self.photosDir, withIntermediateDirectories: true)
    }

    func record(_ cam: String) -> CameraRecord { cameras[cam] ?? CameraRecord() }

    func has(_ cam: String, key: String) -> Bool { cameras[cam]?.files[key] != nil }

    func markSaved(_ cam: String, key: String, file: SavedFile, ack: Int?) {
        var r = record(cam)
        r.files[key] = file
        if let ack { r.ack = max(r.ack, ack) }
        cameras[cam] = r
        persist()
    }

    func remove(_ cam: String, key: String) {
        cameras[cam]?.files[key] = nil
        persist()
    }

    func forget(_ cam: String) {
        cameras[cam] = nil
        persist()
    }

    private func persist() {
        if let d = try? JSONEncoder().encode(cameras) {
            try? d.write(to: url, options: .atomic)
        }
    }

    /// Local file name that never overwrites another folder's photo of the same name.
    func localName(_ cam: String, key: String, entry: ManifestEntry) -> String {
        let taken = Set(record(cam).files.filter { $0.key != key }.map { $0.value.name })
        if !taken.contains(entry.name) { return entry.name }
        let ext = (entry.name as NSString).pathExtension
        let stem = (entry.name as NSString).deletingPathExtension
        let tag = entry.folder.map { String($0.prefix(3)) } ?? "seq \(entry.seqId)"
        return "\(stem) (\(tag)).\(ext)"
    }
}

enum PhotoSaver {
    static let albumName = "A6400 Sync"

    /// Read-write access: needed for the album and to reopen synced photos in the editor.
    static func authorize() async -> Bool {
        let cur = PHPhotoLibrary.authorizationStatus(for: .readWrite)
        if cur == .authorized || cur == .limited { return true }
        let s = await PHPhotoLibrary.requestAuthorization(for: .readWrite)
        if s == .authorized || s == .limited { return true }
        let add = await PHPhotoLibrary.requestAuthorization(for: .addOnly)
        return add == .authorized
    }

    static var canUseAlbum: Bool {
        PHPhotoLibrary.authorizationStatus(for: .readWrite) == .authorized
    }

    private static func album() async -> PHAssetCollection? {
        guard canUseAlbum else { return nil }
        let opts = PHFetchOptions()
        opts.predicate = NSPredicate(format: "title = %@", albumName)
        if let a = PHAssetCollection.fetchAssetCollections(with: .album, subtype: .any, options: opts).firstObject {
            return a
        }
        var placeholder: String?
        try? await PHPhotoLibrary.shared().performChanges {
            placeholder = PHAssetCollectionChangeRequest
                .creationRequestForAssetCollection(withTitle: albumName).placeholderForCreatedAssetCollection.localIdentifier
        }
        guard let placeholder else { return nil }
        return PHAssetCollection.fetchAssetCollections(withLocalIdentifiers: [placeholder], options: nil).firstObject
    }

    /// Imports a JPG, or an ARW as a RAW photo resource (Photos copies the file).
    /// Returns the new asset's local identifier.
    @discardableResult
    static func save(_ file: URL, toAlbum: Bool = true) async throws -> String? {
        let target = toAlbum ? await album() : nil
        var id: String?
        try await PHPhotoLibrary.shared().performChanges {
            let req = PHAssetCreationRequest.forAsset()
            let opts = PHAssetResourceCreationOptions()
            opts.originalFilename = file.lastPathComponent
            opts.shouldMoveFile = false
            if file.pathExtension.lowercased() == "arw" {
                opts.uniformTypeIdentifier = "com.sony.arw-raw-image"
            }
            req.addResource(with: .photo, fileURL: file, options: opts)
            if let ph = req.placeholderForCreatedAsset {
                id = ph.localIdentifier
                if let target, let change = PHAssetCollectionChangeRequest(for: target) {
                    change.addAssets([ph] as NSArray)
                }
            }
        }
        return id
    }

    /// Original bytes of a photo in the library, with its type identifier.
    static func originalData(assetId: String) async -> (Data, String?)? {
        guard let asset = PHAsset.fetchAssets(withLocalIdentifiers: [assetId], options: nil).firstObject else { return nil }
        let resources = PHAssetResource.assetResources(for: asset)
        guard let res = resources.first(where: { $0.type == .photo }) ?? resources.first else { return nil }
        let opts = PHAssetResourceRequestOptions()
        opts.isNetworkAccessAllowed = true
        return await withCheckedContinuation { cont in
            var data = Data()
            PHAssetResourceManager.default().requestData(for: res, options: opts, dataReceivedHandler: { data.append($0) }) { err in
                cont.resume(returning: err == nil ? (data, res.uniformTypeIdentifier) : nil)
            }
        }
    }
}

/// Wi-Fi passphrase kept in the Keychain, not in UserDefaults.
enum Keychain {
    private static let service = "com.bionz.a6400sync.wifi"

    static func get(_ account: String) -> String? {
        let q: [String: Any] = [kSecClass as String: kSecClassGenericPassword,
                                kSecAttrService as String: service,
                                kSecAttrAccount as String: account,
                                kSecReturnData as String: true]
        var out: AnyObject?
        guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess, let d = out as? Data else { return nil }
        return String(data: d, encoding: .utf8)
    }

    static func set(_ account: String, _ value: String) {
        let q: [String: Any] = [kSecClass as String: kSecClassGenericPassword,
                                kSecAttrService as String: service,
                                kSecAttrAccount as String: account]
        SecItemDelete(q as CFDictionary)
        guard !value.isEmpty else { return }
        var add = q
        add[kSecValueData as String] = Data(value.utf8)
        add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlock
        SecItemAdd(add as CFDictionary, nil)
    }
}
