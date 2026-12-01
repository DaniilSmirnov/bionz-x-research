import SwiftUI

@main
struct A6400SyncApp: App {
    @State private var engine = SyncEngine()
    @State private var library = LookLibrary()
    @Environment(\.scenePhase) private var scenePhase

    var body: some Scene {
        WindowGroup {
            RootView()
                .environment(engine)
                .environment(library)
                .onAppear {
                    engine.autoApply = { [library] in library.autoApply }
                    engine.onGraded = { [library] in library.addRecent($0) }
                }
        }
        .onChange(of: scenePhase) { _, p in
            if p == .background { engine.enteredBackground() }
            if p == .active { engine.enteredForeground() }
        }
    }
}

struct RootView: View {
    @State private var tab = 0

    var body: some View {
        TabView(selection: $tab) {
            Tab("Главная", systemImage: "camera.aperture", value: 0) { HomeView(tab: $tab) }
            Tab("Плёнки", systemImage: "camera.filters", value: 1) { LooksView() }
            Tab("Галерея", systemImage: "photo.on.rectangle.angled", value: 2) { GalleryView() }
            Tab("Настройки", systemImage: "gearshape", value: 3) { SettingsView() }
        }
        .tabBarMinimizeBehavior(.onScrollDown)
    }
}

// MARK: - Liquid Glass building blocks

/// Soft colour field behind the glass so the material has something to refract.
struct Backdrop: View {
    var body: some View {
        ZStack {
            Color(.systemBackground)
            LinearGradient(colors: [Color.orange.opacity(0.18), Color.pink.opacity(0.10), Color.indigo.opacity(0.16)],
                           startPoint: .topLeading, endPoint: .bottomTrailing)
            Circle().fill(Color.teal.opacity(0.14)).frame(width: 340).blur(radius: 90).offset(x: 140, y: -260)
            Circle().fill(Color.orange.opacity(0.16)).frame(width: 300).blur(radius: 90).offset(x: -150, y: 260)
        }
        .ignoresSafeArea()
    }
}

extension View {
    func glassCard(_ radius: CGFloat = 24, tint: Color? = nil) -> some View {
        padding(16)
            .frame(maxWidth: .infinity, alignment: .leading)
            .glassEffect(tint.map { .regular.tint($0.opacity(0.25)) } ?? .regular, in: .rect(cornerRadius: radius))
    }
}

struct SectionTitle: View {
    var title: String
    var subtitle: String? = nil
    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            Text(title).font(.title3.weight(.semibold))
            if let subtitle { Text(subtitle).font(.footnote).foregroundStyle(.secondary) }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

struct Pill: View {
    var text: String
    var system: String? = nil
    var tint: Color = .accentColor
    var body: some View {
        HStack(spacing: 4) {
            if let system { Image(systemName: system) }
            Text(text)
        }
        .font(.caption2.weight(.bold))
        .padding(.horizontal, 8).padding(.vertical, 4)
        .glassEffect(.regular.tint(tint.opacity(0.35)), in: .capsule)
    }
}

enum Fmt {
    static func bytes(_ b: Int64) -> String { ByteCountFormatter.string(fromByteCount: b, countStyle: .file) }
    static func eta(_ t: TimeInterval) -> String {
        if t < 60 { return "меньше минуты" }
        let m = Int(t / 60)
        if m < 60 { return "≈ \(m) мин" }
        return "≈ \(m / 60) ч \(m % 60) мин"
    }
    static func since(_ d: Date?) -> String {
        guard let d else { return "пока нет" }
        let s = Date().timeIntervalSince(d)
        if s < 60 { return "только что" }
        if s < 3600 { return "\(Int(s / 60)) мин назад" }
        if s < 86400 { return "\(Int(s / 3600)) ч назад" }
        return d.formatted(date: .abbreviated, time: .shortened)
    }
}

/// Thumbnail loaded off the main thread from the previews cache.
struct ThumbImage: View {
    var url: URL?
    @State private var image: UIImage?

    var body: some View {
        ZStack {
            Rectangle().fill(.quaternary)
            if let image {
                Image(uiImage: image).resizable().scaledToFill()
            } else {
                Image(systemName: "photo").foregroundStyle(.secondary)
            }
        }
        .task(id: url) {
            guard let url else { image = nil; return }
            image = await Task.detached { UIImage(contentsOfFile: url.path) }.value
        }
    }
}

struct LogView: View {
    @Environment(SyncEngine.self) private var engine
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            List(Array(engine.log.reversed().enumerated()), id: \.offset) { Text($0.element).font(.caption.monospaced()) }
                .navigationTitle("Журнал передачи")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { Button("Готово") { dismiss() } }
                .overlay { if engine.log.isEmpty { ContentUnavailableView("Пока пусто", systemImage: "list.bullet") } }
        }
    }
}
