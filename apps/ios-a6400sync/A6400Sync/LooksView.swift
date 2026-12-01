import CoreImage
import SwiftUI

struct LooksView: View {
    @Environment(LookLibrary.self) private var library
    @Environment(SyncEngine.self) private var engine
    @State private var sample: CIImage?
    @State private var chosen: LookCard?
    @State private var editor: EditorSource?
    @State private var editorLook: LookSettings?

    private var cards: [LookCard] {
        library.saved.map { LookCard(id: "saved:\($0.id)", name: $0.name, note: "Свой пресет · \($0.settings.baseName)",
                                     group: "Мои", settings: $0.settings) } + LookCard.builtIn
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    Text("\(FilmLook.all.count) Film Sims · \(FilmStock.all.count - 1) плёнок SpektraFilm · \(PrintPaper.all.count) фотобумаги. Нажмите на карточку, чтобы применять её к новым снимкам.")
                        .font(.footnote).foregroundStyle(.secondary)
                    autoCaption
                    ForEach(["Мои", "Film Sims", "SpektraFilm"], id: \.self) { g in
                        let list = cards.filter { $0.group == g }
                        if !list.isEmpty {
                            SectionTitle(title: g)
                            LazyVGrid(columns: [GridItem(.adaptive(minimum: 160), spacing: 12)], spacing: 12) {
                                ForEach(list) { c in
                                    Button { chosen = c } label: { LookCardView(card: c, sample: sample, isAuto: isAuto(c)) }
                                        .buttonStyle(.plain)
                                }
                            }
                        }
                    }
                    recent
                }
                .padding(.horizontal)
                .padding(.bottom, 24)
            }
            .background(Backdrop())
            .navigationTitle("Плёнки")
            .task(id: engine.items.first(where: { $0.thumb != nil })?.id) { await loadSample() }
            .confirmationDialog(chosen?.name ?? "", isPresented: Binding(get: { chosen != nil }, set: { if !$0 { chosen = nil } }),
                                titleVisibility: .visible, presenting: chosen) { c in
                if isAuto(c) {
                    Button("Выключить автоприменение", role: .destructive) { library.autoApply = nil }
                } else {
                    Button("Применять к новым снимкам") { library.autoApply = saved(for: c) }
                }
                if let item = engine.items.first(where: { $0.onPhone }) {
                    Button("Открыть последний снимок в редакторе") {
                        editorLook = c.settings
                        editor = .item(item)
                    }
                }
                if c.group == "Мои", let s = library.saved.first(where: { "saved:\($0.id)" == c.id }) {
                    Button("Удалить пресет", role: .destructive) { library.delete(s) }
                }
            } message: { c in Text(c.note) }
            .fullScreenCover(item: $editor) { EditorView(source: $0, initial: editorLook) }
        }
    }

    private var autoCaption: some View {
        HStack(spacing: 10) {
            Image(systemName: library.autoApply == nil ? "wand.and.stars.inverse" : "wand.and.stars")
                .foregroundStyle(.orange)
            if let a = library.autoApply {
                Text("Автоприменение: **\(a.name)**. Рядом с каждым новым снимком в «Фото» появится копия с этой плёнкой.")
            } else {
                Text("Автоприменение выключено: снимки приходят такими, какими их сняла камера.")
            }
        }
        .font(.footnote)
        .glassCard(20, tint: library.autoApply == nil ? nil : .orange)
    }

    @ViewBuilder private var recent: some View {
        SectionTitle(title: "Недавние правки", subtitle: "Снимки, которые вы экспортировали с плёнкой")
        if library.recent.isEmpty {
            Text("Пока ничего. Откройте снимок, выберите плёнку и нажмите «Экспорт».")
                .font(.footnote).foregroundStyle(.secondary).glassCard()
        } else {
            VStack(spacing: 8) {
                ForEach(library.recent.prefix(15)) { r in
                    HStack(spacing: 12) {
                        ThumbImage(url: r.thumb.isEmpty ? nil : SyncStore.previewsDir.appendingPathComponent(r.thumb))
                            .frame(width: 48, height: 48).clipShape(RoundedRectangle(cornerRadius: 10))
                        VStack(alignment: .leading) {
                            Text(r.name).font(.subheadline).lineLimit(1)
                            Text("\(r.lookName) · \(Fmt.since(r.date))").font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer()
                    }
                    .padding(10)
                    .glassEffect(.regular, in: .rect(cornerRadius: 18))
                }
            }
        }
    }

    private func isAuto(_ c: LookCard) -> Bool {
        guard let a = library.autoApply else { return false }
        return "saved:\(a.id)" == c.id || (a.settings == c.settings && a.name == c.name)
    }

    private func saved(for c: LookCard) -> SavedLook {
        library.saved.first { "saved:\($0.id)" == c.id } ?? SavedLook(name: c.name, settings: c.settings)
    }

    private func loadSample() async {
        if let t = engine.items.first(where: { $0.thumb != nil })?.thumb,
           let img = await Task.detached(operation: { LookEngine.load(url: t) }).value {
            sample = img
        } else {
            sample = SampleChart.image
        }
    }
}

struct LookCardView: View {
    var card: LookCard
    var sample: CIImage?
    var isAuto: Bool
    @State private var thumb: UIImage?

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            ZStack {
                Rectangle().fill(.quaternary)
                if let thumb { Image(uiImage: thumb).resizable().scaledToFill() }
            }
            .frame(height: 110)
            .clipped()
            .overlay(alignment: .topTrailing) {
                if isAuto { Pill(text: "АВТО", system: "wand.and.stars", tint: .orange).padding(8) }
            }
            VStack(alignment: .leading, spacing: 2) {
                Text(card.name).font(.subheadline.weight(.semibold)).lineLimit(1)
                Text(card.note).font(.caption2).foregroundStyle(.secondary).lineLimit(2, reservesSpace: true)
            }
            .padding(10)
        }
        .clipShape(RoundedRectangle(cornerRadius: 22))
        .glassEffect(isAuto ? .regular.tint(.orange.opacity(0.3)) : .regular, in: .rect(cornerRadius: 22))
        .task(id: "\(card.id)-\(sample?.extent.width ?? 0)") {
            guard let sample else { return }
            let s = card.settings
            thumb = await Task.detached(priority: .utility) {
                LookEngine.uiImage(LookEngine.render(s, LookEngine.scaled(sample, maxSide: 360)))
            }.value
        }
    }
}

/// Synthetic test scene for look cards before any photo has synced: a sky
/// gradient, foliage, skin and warm tones over a grey ramp.
enum SampleChart {
    static let image: CIImage = {
        let w = 360, h = 240
        var px = [UInt8](repeating: 255, count: w * h * 4)
        for y in 0..<h {
            for x in 0..<w {
                let fx = Double(x) / Double(w), fy = Double(y) / Double(h)
                var r: Double, g: Double, b: Double
                if fy < 0.45 {                       // sky
                    r = 0.35 + 0.4 * fy; g = 0.55 + 0.3 * fy; b = 0.85 - 0.1 * fy
                } else if fy < 0.8 {                 // patches: foliage, skin, red, yellow
                    switch Int(fx * 4) {
                    case 0: (r, g, b) = (0.25, 0.42, 0.18)
                    case 1: (r, g, b) = (0.86, 0.62, 0.50)
                    case 2: (r, g, b) = (0.72, 0.12, 0.12)
                    default: (r, g, b) = (0.92, 0.76, 0.22)
                    }
                    let shade = 0.65 + 0.35 * (1 - (fy - 0.45) / 0.35)
                    r *= shade; g *= shade; b *= shade
                } else {                             // grey ramp
                    r = fx; g = fx; b = fx
                }
                let i = (y * w + x) * 4
                px[i] = UInt8(r * 255); px[i + 1] = UInt8(g * 255); px[i + 2] = UInt8(b * 255)
            }
        }
        let data = Data(px)
        return CIImage(bitmapData: data, bytesPerRow: w * 4, size: CGSize(width: w, height: h),
                       format: .RGBA8, colorSpace: CGColorSpace(name: CGColorSpace.sRGB))
    }()
}
