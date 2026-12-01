import CoreImage
import PhotosUI
import SwiftUI

/// Where the editor gets its photo from.
enum EditorSource: Identifiable {
    case item(GalleryItem)
    case picked(Data, String?)

    var id: String {
        switch self {
        case .item(let i): return i.id
        case .picked(let d, _): return "picked-\(d.count)-\(d.prefix(64).hashValue)"
        }
    }

    var baseName: String {
        switch self {
        case .item(let i): return (i.name as NSString).deletingPathExtension
        case .picked: return "photo"
        }
    }

    /// Full-resolution image: the original in Photos, else the copy in Files.
    func load() async -> CIImage? {
        switch self {
        case .picked(let d, let hint):
            return await Task.detached { LookEngine.load(d, typeHint: hint) }.value
        case .item(let i):
            if let id = i.assetId, let (d, uti) = await PhotoSaver.originalData(assetId: id) {
                if let img = await Task.detached(operation: { LookEngine.load(d, typeHint: uti) }).value { return img }
            }
            if let f = i.localFile, FileManager.default.fileExists(atPath: f.path) {
                return await Task.detached { LookEngine.load(url: f) }.value
            }
            return nil
        }
    }
}

struct GalleryView: View {
    @Environment(SyncEngine.self) private var engine
    @State private var camera: String? = "__this"
    @State private var open: GalleryItem?
    @State private var pick: PhotosPickerItem?
    @State private var editor: EditorSource?

    private var filtered: [GalleryItem] {
        switch camera {
        case nil: return engine.items
        case "__this"?: return engine.items.filter { $0.camera == (engine.currentCamera ?? $0.camera) }
        case let c?: return engine.items.filter { $0.camera == c }
        }
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 12) {
                    chips
                    if filtered.isEmpty {
                        ContentUnavailableView("Пока нет снимков", systemImage: "photo.on.rectangle",
                                               description: Text("Снимки появятся здесь, как только придут с камеры."))
                            .glassCard()
                    } else {
                        LazyVGrid(columns: [GridItem(.adaptive(minimum: 110), spacing: 6)], spacing: 6) {
                            ForEach(filtered) { item in
                                Button { open = item } label: { PhotoTile(item: item) }.buttonStyle(.plain)
                            }
                        }
                    }
                }
                .padding(.horizontal)
            }
            .background(Backdrop())
            .navigationTitle("Галерея")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    PhotosPicker(selection: $pick, matching: .images, preferredItemEncoding: .current) {
                        Label("Открыть из Фото", systemImage: "photo.badge.plus")
                    }
                }
            }
            .navigationDestination(item: $open) { PhotoDetailView(itemId: $0.id) }
            .onChange(of: pick) { _, p in
                guard let p else { return }
                Task {
                    if let d = try? await p.loadTransferable(type: Data.self) {
                        editor = .picked(d, p.supportedContentTypes.first?.identifier)
                    }
                    pick = nil
                }
            }
            .fullScreenCover(item: $editor) { EditorView(source: $0) }
        }
    }

    private var chips: some View {
        let cams = engine.cameras
        return ScrollView(.horizontal, showsIndicators: false) {
            GlassEffectContainer(spacing: 8) {
                HStack(spacing: 8) {
                    chip("Эта камера", "__this")
                    if cams.count > 1 {
                        ForEach(cams, id: \.id) { c in chip("Камера \(c.id) (\(c.count))", c.id) }
                    }
                    chip("Все камеры (\(engine.items.count))", nil)
                }
                .padding(.vertical, 4)
            }
        }
    }

    private func chip(_ title: String, _ value: String?) -> some View {
        Button(title) { camera = value }
            .font(.subheadline.weight(camera == value ? .semibold : .regular))
            .buttonStyle(.glass)
            .tint(camera == value ? .orange : nil)
    }
}

struct PhotoDetailView: View {
    let itemId: String
    @Environment(SyncEngine.self) private var engine
    @Environment(LookLibrary.self) private var library
    @State private var full: UIImage?
    @State private var editor: EditorSource?
    @State private var exporting = false
    @State private var message: String?

    private var item: GalleryItem? { engine.items.first { $0.id == itemId } }

    var body: some View {
        ScrollView {
            if let item {
                VStack(spacing: 16) {
                    ZStack {
                        if let full {
                            Image(uiImage: full).resizable().scaledToFit()
                        } else {
                            ThumbImage(url: item.thumb).aspectRatio(3 / 2, contentMode: .fit)
                        }
                        if case let .downloading(p) = item.state {
                            ProgressView(value: p).padding().glassEffect(.regular, in: .capsule).padding(40)
                        }
                    }
                    .clipShape(RoundedRectangle(cornerRadius: 20))

                    VStack(alignment: .leading, spacing: 6) {
                        Text(item.name).font(.headline)
                        Text("\(Fmt.bytes(item.size)) · \(item.isRaw ? "14-бит RAW" : "JPEG") · камера \(item.camera)")
                            .font(.subheadline).foregroundStyle(.secondary)
                        Text(statusText(item)).font(.caption).foregroundStyle(.secondary)
                    }
                    .glassCard()

                    GlassEffectContainer(spacing: 10) {
                        VStack(spacing: 10) {
                            if item.onPhone {
                                Button { editor = .item(item) } label: {
                                    Label("Редактировать в Look Lab", systemImage: "slider.horizontal.3")
                                        .frame(maxWidth: .infinity).padding(.vertical, 6)
                                }
                                .buttonStyle(.glassProminent).tint(.orange)
                                if let look = library.autoApply {
                                    Button { Task { await quickExport(item, look) } } label: {
                                        Label("Экспорт с «\(look.name)»", systemImage: "wand.and.stars")
                                            .frame(maxWidth: .infinity).padding(.vertical, 6)
                                    }
                                    .buttonStyle(.glass).disabled(exporting)
                                }
                            } else {
                                Button { engine.prioritize(item) } label: {
                                    Label(engine.priority.contains(item.seq) ? "Будет следующим" : "Забрать сейчас",
                                          systemImage: "bolt.fill")
                                        .frame(maxWidth: .infinity).padding(.vertical, 6)
                                }
                                .buttonStyle(.glassProminent).tint(.orange)
                                .disabled(!engine.running || engine.priority.contains(item.seq))
                                Text(engine.running ? "Снимок ещё на камере. Его можно открыть, как только он придёт."
                                                    : "Снимок ещё на камере. Начните синхронизацию, чтобы его получить.")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                            if let message { Text(message).font(.caption).foregroundStyle(.secondary) }
                        }
                    }
                }
                .padding()
                .task(id: item.state) { await loadFull(item) }
            } else {
                ContentUnavailableView("Снимок не найден", systemImage: "photo")
            }
        }
        .background(Backdrop())
        .navigationTitle(item?.name ?? "")
        .navigationBarTitleDisplayMode(.inline)
        .fullScreenCover(item: $editor) { EditorView(source: $0) }
    }

    private func statusText(_ i: GalleryItem) -> String {
        switch i.state {
        case .queued: return "На камере, ждёт очереди"
        case .downloading(let p): return "Приходит… \(Int(p * 100))%"
        case .saved(let inPhotos):
            var s = inPhotos ? "В «Фото»" : "В «Файлы → A6400 Sync»"
            if i.gradedAssetId != nil { s += " · есть копия с плёнкой" }
            return s
        case .failed(let m): return "Ошибка: \(m)"
        }
    }

    private func loadFull(_ item: GalleryItem) async {
        guard item.onPhone, full == nil else { return }
        guard let img = await EditorSource.item(item).load() else { return }
        let ui = await Task.detached { LookEngine.uiImage(LookEngine.scaled(img, maxSide: 2000)) }.value
        full = ui
    }

    private func quickExport(_ item: GalleryItem, _ look: SavedLook) async {
        exporting = true
        defer { exporting = false }
        message = "Обрабатываю…"
        guard let img = await EditorSource.item(item).load() else { message = "Не удалось открыть оригинал"; return }
        let name = "\((item.name as NSString).deletingPathExtension)_\(look.name).jpg"
        let url = FileManager.default.temporaryDirectory.appendingPathComponent(name)
        let ok = await Task.detached { () -> Bool in
            guard let d = LookEngine.jpeg(LookEngine.render(look.settings, img)) else { return false }
            return (try? d.write(to: url)) != nil
        }.value
        guard ok else { message = "Не удалось обработать"; return }
        defer { try? FileManager.default.removeItem(at: url) }
        do {
            try await PhotoSaver.save(url, toAlbum: engine.useAlbum)
            library.addRecent(RecentEdit(name: item.name, lookName: look.name, date: Date(),
                                         thumb: item.thumb?.lastPathComponent ?? ""))
            message = "Сохранено в «Фото»: \(name)"
        } catch {
            message = "Не сохранилось: \(error.localizedDescription)"
        }
    }
}
