import CoreImage
import SwiftUI

struct EditorView: View {
    let source: EditorSource
    var initial: LookSettings? = nil

    @Environment(\.dismiss) private var dismiss
    @Environment(LookLibrary.self) private var library
    @Environment(SyncEngine.self) private var engine

    @State private var full: CIImage?
    @State private var preview: CIImage?
    @State private var original: UIImage?
    @State private var rendered: UIImage?
    @State private var settings = LookSettings.neutral
    @State private var undo: [LookSettings] = []
    @State private var redo: [LookSettings] = []
    @State private var committed = LookSettings.neutral
    @State private var tool: Tool = .presets
    @State private var showHistogram = false
    @State private var split = false
    @State private var splitX: CGFloat = 0.5
    @State private var holdOriginal = false
    @State private var histogram: [[Double]] = []
    @State private var thumbs: [String: UIImage] = [:]
    @State private var busy = false
    @State private var message: String?
    @State private var renderTask: Task<Void, Never>?
    @State private var savePreset = false

    enum Tool: String, CaseIterable, Identifiable {
        case presets = "Пресеты", film = "Плёнка", light = "Свет", color = "Цвет", detail = "Детали"
        var id: String { rawValue }
        var icon: String {
            switch self {
            case .presets: return "square.grid.2x2"
            case .film: return "film"
            case .light: return "sun.max"
            case .color: return "paintpalette"
            case .detail: return "triangle"
            }
        }
    }

    var body: some View {
        GeometryReader { root in
            ZStack {
                imageArea
                VStack(spacing: 0) {
                    topBar
                    Spacer(minLength: 0)
                    bottomPanel
                }
                if busy { ProgressView().controlSize(.large).padding(24).glassEffect(.regular, in: .circle) }
            }
            .frame(width: root.size.width, height: root.size.height)
        }
        .background(Color.black.ignoresSafeArea())
        .preferredColorScheme(.dark)
        .task { await load() }
        .onChange(of: settings) { _, _ in render() }
        .sheet(isPresented: $savePreset) {
            SavePresetSheet(settings: settings) { name, auto in
                let look = SavedLook(name: name, settings: settings)
                library.save(look)
                if auto { library.autoApply = look }
                message = auto ? "«\(name)» сохранён и будет применяться к новым снимкам" : "Пресет «\(name)» сохранён"
            }
            .presentationDetents([.medium])
        }
    }

    // MARK: image

    private var imageArea: some View {
        GeometryReader { geo in
            ZStack {
                if let shown = (holdOriginal ? original : rendered ?? original) {
                    Image(uiImage: shown).resizable().scaledToFit()
                        .overlay {
                            if split, !holdOriginal, let original {
                                GeometryReader { g in
                                    Image(uiImage: original).resizable().scaledToFit()
                                        .mask(alignment: .leading) {
                                            Rectangle().frame(width: g.size.width * splitX)
                                        }
                                    Rectangle().fill(.white).frame(width: 2)
                                        .position(x: g.size.width * splitX, y: g.size.height / 2)
                                        .frame(height: g.size.height)
                                    Image(systemName: "arrow.left.and.right")
                                        .font(.caption.bold()).padding(8)
                                        .glassEffect(.regular, in: .circle)
                                        .position(x: g.size.width * splitX, y: g.size.height / 2)
                                }
                            }
                        }
                        .overlay(alignment: .topLeading) {
                            Text(holdOriginal ? "ОРИГИНАЛ" : (split ? "ДО | ПОСЛЕ" : "ПРЕВЬЮ" + (isRaw ? " • RAW" : "")))
                                .font(.caption2.weight(.heavy)).padding(.horizontal, 8).padding(.vertical, 4)
                                .glassEffect(.regular, in: .capsule).padding(10)
                        }
                } else if full == nil {
                    ProgressView("Открываю…").tint(.white)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height)
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { v in
                        if split { splitX = min(max(v.location.x / geo.size.width, 0), 1) } else { holdOriginal = true }
                    }
                    .onEnded { _ in holdOriginal = false }
            )
            .overlay(alignment: .topTrailing) {
                if showHistogram && !histogram.isEmpty {
                    HistogramView(bins: histogram).frame(width: 150, height: 72).padding(10)
                        .glassEffect(.regular, in: .rect(cornerRadius: 14)).padding(.top, 70).padding(.trailing, 12)
                }
            }
        }
        .padding(.top, 60)
        .padding(.bottom, 250)
    }

    private var isRaw: Bool {
        if case .item(let i) = source { return i.isRaw }
        return false
    }

    // MARK: bars

    private var topBar: some View {
        GlassEffectContainer(spacing: 8) {
            HStack(spacing: 8) {
                Button { dismiss() } label: { Image(systemName: "xmark").frame(width: 22, height: 22) }
                    .buttonStyle(.glass).buttonBorderShape(.circle)
                Spacer(minLength: 4)
                HStack(spacing: 2) {
                    iconButton("arrow.uturn.backward", on: false, enabled: !undo.isEmpty) { doUndo() }
                    iconButton("arrow.uturn.forward", on: false, enabled: !redo.isEmpty) { doRedo() }
                    iconButton("chart.bar.xaxis", on: showHistogram, enabled: true) { showHistogram.toggle() }
                    iconButton("rectangle.split.2x1", on: split, enabled: true) { split.toggle() }
                }
                .padding(.horizontal, 6).padding(.vertical, 4)
                .glassEffect(.regular, in: .capsule)
                Spacer(minLength: 4)
                Button { Task { await export() } } label: { Text("Экспорт").fixedSize() }
                    .buttonStyle(.glassProminent).tint(.orange)
                    .disabled(full == nil || busy)
            }
            .padding(.horizontal, 12)
        }
    }

    private func iconButton(_ name: String, on: Bool, enabled: Bool, _ action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: name)
                .frame(width: 36, height: 32)
                .foregroundStyle(on ? Color.orange : (enabled ? Color.primary : Color.secondary.opacity(0.5)))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
    }

    private var bottomPanel: some View {
        VStack(spacing: 10) {
            if let message {
                Text(message).font(.caption).padding(.horizontal, 12).padding(.vertical, 6)
                    .glassEffect(.regular, in: .capsule)
                    .onTapGesture { self.message = nil }
            }
            VStack(spacing: 12) {
                Group {
                    switch tool {
                    case .presets: presetsTool
                    case .film: filmTool
                    case .light: lightTool
                    case .color: colorTool
                    case .detail: detailTool
                    }
                }
                .frame(height: 170, alignment: .top)
                GlassEffectContainer(spacing: 4) {
                    HStack(spacing: 4) {
                        ForEach(Tool.allCases) { t in
                            Button { withAnimation(.snappy) { tool = t } } label: {
                                VStack(spacing: 2) {
                                    Image(systemName: t.icon).font(.body)
                                    Text(t.rawValue).font(.caption2).lineLimit(1).minimumScaleFactor(0.8)
                                }
                                .foregroundStyle(tool == t ? Color.orange : Color.primary)
                                .frame(maxWidth: .infinity, minHeight: 46)
                                .contentShape(Rectangle())
                                .glassEffect(tool == t ? .regular.tint(.orange.opacity(0.25)).interactive() : .identity,
                                             in: .rect(cornerRadius: 16))
                            }
                            .buttonStyle(.plain)
                        }
                    }
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .glassEffect(.regular, in: .rect(cornerRadius: 30))
            .padding(.horizontal, 10)
        }
        .padding(.bottom, 6)
    }

    // MARK: tools

    private var presetsTool: some View {
        VStack(alignment: .leading, spacing: 10) {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 10) {
                    lookChip("Оригинал", key: "none", s: .neutral)
                    ForEach(library.saved) { l in lookChip(l.name, key: "saved:\(l.id)", s: l.settings) }
                    ForEach(LookCard.builtIn) { c in lookChip(c.name, key: c.id, s: c.settings) }
                }
            }
            HStack {
                Button { savePreset = true } label: { Label("Сохранить пресет", systemImage: "square.and.arrow.down") }
                    .buttonStyle(.glass)
                Spacer()
                Button { apply(.neutral) } label: { Label("Сброс", systemImage: "arrow.counterclockwise") }
                    .buttonStyle(.glass)
            }
            .font(.subheadline)
        }
    }

    private func lookChip(_ title: String, key: String, s: LookSettings) -> some View {
        Button { apply(s) } label: {
            VStack(spacing: 4) {
                ZStack {
                    Rectangle().fill(.quaternary)
                    if let t = thumbs[key] { Image(uiImage: t).resizable().scaledToFill() }
                }
                .frame(width: 70, height: 70)
                .clipShape(RoundedRectangle(cornerRadius: 12))
                .overlay(RoundedRectangle(cornerRadius: 12).stroke(settings == s ? Color.orange : .clear, lineWidth: 3))
                Text(title).font(.caption2).lineLimit(1).frame(width: 76)
            }
        }
        .buttonStyle(.plain)
        .task(id: "\(key)-\(preview != nil)") { await makeThumb(key: key, s: s) }
    }

    private var filmTool: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 10) {
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 6) {
                        baseChip("Нет", .none)
                        ForEach(FilmLook.all) { baseChip($0.name, .filmSim($0.id)) }
                        ForEach(FilmStock.all.filter { $0.id != "neutral" }) { baseChip($0.name, .stock($0.id)) }
                    }
                }
                if case .stock = settings.base {
                    ScrollView(.horizontal, showsIndicators: false) {
                        HStack(spacing: 6) {
                            Text("БУМАГА").font(.caption2.weight(.heavy)).foregroundStyle(.secondary)
                            ForEach(PrintPaper.all) { p in
                                Button(p.name) { var s = settings; s.paperId = p.id; apply(s) }
                                    .font(.caption).buttonStyle(.glass)
                                    .tint(settings.paperId == p.id ? .orange : nil)
                            }
                        }
                    }
                }
                slider("Сила плёнки", \.strength, 0...100)
                if case .stock = settings.base { slider("DIR-каплеры", \.dirCouplers, 0...100) }
                slider("Ореол", \.halation, 0...100)
                slider("Зерно", \.grain, 0...100)
                slider("Выцветание", \.fade, 0...100)
            }
        }
    }

    private func baseChip(_ title: String, _ b: LookSettings.Base) -> some View {
        Button(title) {
            var s = settings
            s.base = b
            if case .stock(let id) = b, case .stock = settings.base {} else if case .stock(let id) = b {
                let d = LookSettings.stockDefaults(id)
                s.dirCouplers = d.dirCouplers
                if s.halation == 0 { s.halation = d.halation }
            }
            apply(s)
        }
        .font(.caption).buttonStyle(.glass)
        .tint(settings.base == b ? .orange : nil)
    }

    private var lightTool: some View {
        ScrollView {
            VStack(spacing: 6) {
                slider("Экспозиция", \.exposure, -100...100)
                slider("Контраст", \.contrast, -100...100)
                slider("Света", \.highlights, -100...100)
                slider("Тени", \.shadows, -100...100)
                slider("Белые", \.whites, -100...100)
                slider("Чёрные", \.blacks, -100...100)
            }
        }
    }

    private var colorTool: some View {
        VStack(spacing: 6) {
            slider("Температура", \.warmth, -100...100)
            slider("Оттенок", \.tint, -100...100)
            slider("Сочность", \.vibrance, -100...100)
            slider("Насыщенность", \.saturation, -100...100)
        }
    }

    private var detailTool: some View {
        VStack(spacing: 6) {
            slider("Структура", \.structure, -100...100)
            slider("Чёткость", \.clarity, -100...100)
            slider("Резкость", \.sharpen, 0...100)
            slider("Виньетка", \.vignette, 0...100)
        }
    }

    private func slider(_ title: String, _ kp: WritableKeyPath<LookSettings, Double>, _ range: ClosedRange<Double>) -> some View {
        HStack(spacing: 10) {
            Text(title).font(.caption).frame(width: 96, alignment: .leading)
            Slider(value: Binding(get: { settings[keyPath: kp] }, set: { settings[keyPath: kp] = $0.rounded() }),
                   in: range) { editing in if !editing { commit() } }
                .tint(.orange)
            Text("\(Int(settings[keyPath: kp]))").font(.caption.monospacedDigit()).frame(width: 34, alignment: .trailing)
                .onTapGesture(count: 2) {
                    var s = settings
                    s[keyPath: kp] = kp == \.strength ? 100 : 0
                    apply(s)
                }
        }
    }

    // MARK: state

    private func apply(_ s: LookSettings) {
        settings = s
        commit()
    }

    private func commit() {
        guard settings != committed else { return }
        undo.append(committed)
        if undo.count > 50 { undo.removeFirst() }
        redo.removeAll()
        committed = settings
    }

    private func doUndo() {
        guard let prev = undo.popLast() else { return }
        redo.append(committed)
        committed = prev
        settings = prev
    }

    private func doRedo() {
        guard let next = redo.popLast() else { return }
        undo.append(committed)
        committed = next
        settings = next
    }

    // MARK: work

    private func load() async {
        guard full == nil else { return }
        busy = true
        defer { busy = false }
        guard let img = await source.load() else { message = "Не удалось открыть снимок"; return }
        full = img
        let p = await Task.detached { LookEngine.scaled(img, maxSide: 1800) }.value
        preview = p
        original = await Task.detached { LookEngine.uiImage(p) }.value
        if let initial { settings = initial; committed = initial } else if let auto = library.autoApply {
            settings = auto.settings; committed = auto.settings
        }
        render()
    }

    private func render() {
        guard let preview else { return }
        let s = settings
        let wantHist = true
        renderTask?.cancel()
        renderTask = Task.detached(priority: .userInitiated) {
            let out = LookEngine.render(s, preview)
            let ui = LookEngine.uiImage(out)
            if Task.isCancelled { return }
            let h = wantHist ? LookEngine.histogram(out) : []
            await MainActor.run {
                rendered = ui
                histogram = h
            }
        }
    }

    private func makeThumb(key: String, s: LookSettings) async {
        guard let preview, thumbs[key] == nil else { return }
        let img = await Task.detached(priority: .utility) {
            LookEngine.uiImage(LookEngine.render(s, LookEngine.scaled(preview, maxSide: 180)))
        }.value
        thumbs[key] = img
    }

    private func export() async {
        guard let full else { return }
        busy = true
        defer { busy = false }
        let s = settings
        let look = lookName(s)
        let name = "\(source.baseName)_\(look.replacingOccurrences(of: " ", with: "-")).jpg"
        let url = FileManager.default.temporaryDirectory.appendingPathComponent(name)
        let started = Date()
        let ok = await Task.detached { () -> Bool in
            guard let d = LookEngine.jpeg(LookEngine.render(s, full)) else { return false }
            return (try? d.write(to: url)) != nil
        }.value
        guard ok else { message = "Экспорт не удался"; return }
        defer { try? FileManager.default.removeItem(at: url) }
        do {
            guard await PhotoSaver.authorize() else { message = "Нет доступа к «Фото»"; return }
            try await PhotoSaver.save(url, toAlbum: engine.useAlbum)
            let thumbName = "edit-\(UUID().uuidString).jpg"
            if let r = rendered, let d = r.jpegData(compressionQuality: 0.7) {
                try? d.write(to: SyncStore.previewsDir.appendingPathComponent(thumbName))
            }
            library.addRecent(RecentEdit(name: name, lookName: look, date: Date(), thumb: thumbName))
            message = "Сохранено в «Фото»: \(name) (\(Int(Date().timeIntervalSince(started) * 1000)) мс)"
        } catch {
            message = "Экспорт не удался: \(error.localizedDescription)"
        }
    }

    private func lookName(_ s: LookSettings) -> String {
        if let saved = library.saved.first(where: { $0.settings == s }) { return saved.name }
        return s.base == .none ? "edit" : s.baseName
    }
}

struct HistogramView: View {
    var bins: [[Double]]
    var body: some View {
        Canvas { ctx, size in
            let colors: [Color] = [.red, .green, .blue, .white]
            for (ch, b) in bins.enumerated() where !b.isEmpty {
                var p = Path()
                p.move(to: CGPoint(x: 0, y: size.height))
                for (i, v) in b.enumerated() {
                    p.addLine(to: CGPoint(x: size.width * CGFloat(i) / CGFloat(b.count - 1), y: size.height * (1 - v)))
                }
                p.addLine(to: CGPoint(x: size.width, y: size.height))
                p.closeSubpath()
                ctx.fill(p, with: .color(colors[ch].opacity(ch == 3 ? 0.35 : 0.45)))
            }
        }
        .blendMode(.screen)
    }
}

struct SavePresetSheet: View {
    var settings: LookSettings
    var onSave: (String, Bool) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var name = ""
    @State private var auto = false

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("Например, Тёплая улица 400", text: $name)
                } header: { Text("Название") } footer: {
                    Text("Основа: \(settings.baseName)")
                }
                Section {
                    Toggle("Применять ко всем новым снимкам с камеры", isOn: $auto)
                } footer: {
                    Text("Оригинал остаётся как есть, рядом в «Фото» появится копия с этим пресетом.")
                }
            }
            .navigationTitle("Сохранить пресет")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Отмена") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Сохранить") {
                        onSave(name.trimmingCharacters(in: .whitespaces).isEmpty ? "Мой пресет" : name, auto)
                        dismiss()
                    }
                }
            }
        }
    }
}
