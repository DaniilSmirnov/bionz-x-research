import SwiftUI

struct HomeView: View {
    @Binding var tab: Int
    @Environment(SyncEngine.self) private var engine
    @Environment(LookLibrary.self) private var library
    @State private var showLog = false
    @State private var open: GalleryItem?

    private var thisCamera: [GalleryItem] {
        guard let cam = engine.currentCamera else { return engine.items }
        return engine.items.filter { $0.camera == cam }
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                GlassEffectContainer(spacing: 16) {
                    VStack(spacing: 16) {
                        NavigationLink { CameraView() } label: { CameraCard() }
                            .buttonStyle(.plain)
                        if let t = engine.trouble { TroubleCard(trouble: t) }
                        if engine.phase == .syncing || engine.passTotal > 0 { LiveSyncCard() }
                        autoApplyCard
                        photos
                    }
                    .padding(.horizontal)
                    .padding(.bottom, 24)
                }
            }
            .background(Backdrop())
            .navigationTitle("A6400 Sync")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Button { showLog = true } label: { Image(systemName: "list.bullet.rectangle") }
                }
            }
            .safeAreaInset(edge: .bottom) { startButton }
            .sheet(isPresented: $showLog) { LogView() }
            .navigationDestination(item: $open) { PhotoDetailView(itemId: $0.id) }
        }
    }

    private var startButton: some View {
        Button {
            engine.running ? engine.stop() : engine.start()
        } label: {
            Label(engine.running ? "Остановить синхронизацию" : "Начать синхронизацию",
                  systemImage: engine.running ? "stop.fill" : "arrow.down.circle.fill")
                .font(.headline)
                .frame(maxWidth: .infinity)
                .padding(.vertical, 8)
        }
        .buttonStyle(.glassProminent)
        .tint(engine.running ? .red : .orange)
        .padding(.horizontal)
        .padding(.bottom, 8)
    }

    private var autoApplyCard: some View {
        Button { tab = 1 } label: {
            HStack(spacing: 12) {
                Image(systemName: "wand.and.stars").font(.title2)
                    .frame(width: 44, height: 44)
                    .glassEffect(.regular.tint(.orange.opacity(0.3)), in: .circle)
                VStack(alignment: .leading, spacing: 2) {
                    Text("Автоприменение плёнки").font(.subheadline.weight(.semibold))
                    Text(library.autoApply.map { "\($0.name): копия рядом с оригиналом" } ?? "Выключено: фото приходят как есть")
                        .font(.caption).foregroundStyle(.secondary)
                }
                Spacer()
                Image(systemName: "chevron.right").foregroundStyle(.tertiary)
            }
            .glassCard()
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder private var photos: some View {
        let list = Array(thisCamera.prefix(30))
        SectionTitle(title: "Снимки с камеры (\(thisCamera.count))",
                     subtitle: engine.cameras.count > 1 ? "Только эта камера. Снимки с других камер в Галерее." : nil)
        if list.isEmpty {
            ContentUnavailableView("Пока нет снимков", systemImage: "camera",
                                   description: Text("Подключитесь к Wi-Fi камеры, включите WiFiSync и нажмите «Начать синхронизацию»."))
                .glassCard()
        } else {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 104), spacing: 6)], spacing: 6) {
                ForEach(list) { item in
                    Button { open = item } label: { PhotoTile(item: item) }.buttonStyle(.plain)
                }
            }
        }
    }
}

struct CameraCard: View {
    @Environment(SyncEngine.self) private var engine

    var body: some View {
        HStack(spacing: 14) {
            ZStack {
                Image(systemName: "camera.fill").font(.system(size: 30))
                Circle().fill(dot).frame(width: 12, height: 12).offset(x: 24, y: -18)
            }
            .frame(width: 64, height: 64)
            .glassEffect(.regular.tint(dot.opacity(0.25)), in: .rect(cornerRadius: 18))
            VStack(alignment: .leading, spacing: 3) {
                Text("Sony a6400").font(.headline)
                Text(state).font(.subheadline).foregroundStyle(.secondary)
                if let st = engine.status, (st.queueReady ?? 0) > 0 {
                    Text("На камере: \(st.queueReady ?? 0) · \(Fmt.bytes(st.bytesPending ?? 0))")
                        .font(.caption).foregroundStyle(.secondary)
                }
            }
            Spacer()
            Image(systemName: "chevron.right").foregroundStyle(.tertiary)
        }
        .glassCard(28)
    }

    private var state: String {
        switch engine.phase {
        case .idle: return "Не подключена · синхронизация выключена"
        case .searching: return "Ищу камеру…"
        case .syncing: return "Подключена · получаю \(max(0, engine.passTotal - engine.passDone)) фото"
        case .waiting: return "Подключена · всё получено"
        case .error: return "Нет связи, повторяю"
        }
    }

    private var dot: Color {
        switch engine.phase {
        case .idle: return .gray
        case .searching: return .yellow
        case .syncing: return .blue
        case .waiting: return .green
        case .error: return .red
        }
    }
}

struct LiveSyncCard: View {
    @Environment(SyncEngine.self) private var engine

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Синхронизация").font(.headline)
                Spacer()
                Text("\(engine.passDone) из \(engine.passTotal)").font(.subheadline.monospacedDigit())
            }
            ProgressView(value: Double(engine.passDone), total: Double(max(engine.passTotal, 1)))
                .tint(.orange)
            if let cur = engine.current {
                Text("Получаю \(cur)").font(.caption).foregroundStyle(.secondary)
            }
            HStack {
                if engine.remainingBytes > 0 {
                    Text("Осталось \(Fmt.bytes(engine.remainingBytes))" + (engine.eta.map { " · \(Fmt.eta($0))" } ?? ""))
                }
                Spacer()
                if engine.rate > 0 { Text(String(format: "%.1f МБ/с", engine.rate / 1_048_576)) }
            }
            .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
        }
        .glassCard()
    }
}

struct TroubleCard: View {
    var trouble: Trouble
    @Environment(SyncEngine.self) private var engine

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.yellow).font(.title3)
            VStack(alignment: .leading, spacing: 4) {
                Text(trouble.title).font(.subheadline.weight(.semibold))
                Text(trouble.hint).font(.caption).foregroundStyle(.secondary)
                Button("Повторить сейчас") { engine.retryNow() }
                    .buttonStyle(.glass).controlSize(.small).padding(.top, 4)
            }
        }
        .glassCard(tint: .yellow)
    }
}

struct PhotoTile: View {
    let item: GalleryItem

    var body: some View {
        ThumbImage(url: item.thumb)
            .aspectRatio(1, contentMode: .fill)
            .overlay(alignment: .bottomLeading) {
                HStack(spacing: 3) {
                    Text(item.name.replacingOccurrences(of: ".JPG", with: "").replacingOccurrences(of: ".ARW", with: ""))
                        .lineLimit(1)
                    if item.isRaw { Text("RAW").font(.system(size: 8, weight: .heavy)) }
                    Spacer(minLength: 0)
                    badge
                }
                .font(.caption2.weight(.medium))
                .foregroundStyle(.white)
                .padding(.horizontal, 6).padding(.vertical, 3)
                .background(LinearGradient(colors: [.clear, .black.opacity(0.55)], startPoint: .top, endPoint: .bottom))
            }
            .overlay(alignment: .top) {
                if case let .downloading(p) = item.state {
                    ProgressView(value: p).tint(.white).padding(6)
                }
            }
            .overlay(alignment: .topTrailing) {
                if item.gradedAssetId != nil {
                    Image(systemName: "wand.and.stars").font(.caption2).padding(5)
                        .glassEffect(.regular, in: .circle).padding(4)
                }
            }
            .clipShape(RoundedRectangle(cornerRadius: 12))
            .opacity(item.state == .queued ? 0.75 : 1)
    }

    @ViewBuilder private var badge: some View {
        switch item.state {
        case .queued: Image(systemName: "icloud.and.arrow.down")
        case .downloading: Image(systemName: "arrow.down")
        case .saved(let inPhotos): Image(systemName: inPhotos ? "checkmark.circle.fill" : "folder.fill")
        case .failed: Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.yellow)
        }
    }
}

struct CameraView: View {
    @Environment(SyncEngine.self) private var engine

    var body: some View {
        ScrollView {
            GlassEffectContainer(spacing: 16) {
                VStack(spacing: 16) {
                    CameraCard()
                    HStack(spacing: 12) {
                        fact("Ждёт на камере", engine.status.map { "\($0.queueReady ?? $0.queueLen ?? 0)" } ?? "—", "tray.full")
                        fact("Последний снимок", Fmt.since(engine.lastPhotoAt), "clock")
                        fact("Скорость", engine.rate > 0 ? String(format: "%.1f МБ/с", engine.rate / 1_048_576) : "—", "speedometer")
                    }
                    Button {
                        engine.running ? engine.stop() : engine.start()
                    } label: {
                        Label(engine.running ? "Остановить" : "Начать синхронизацию",
                              systemImage: engine.running ? "stop.fill" : "play.fill")
                            .frame(maxWidth: .infinity).padding(.vertical, 6)
                    }
                    .buttonStyle(.glassProminent)
                    .tint(engine.running ? .red : .orange)

                    VStack(alignment: .leading, spacing: 10) {
                        Text("Технические детали").font(.headline)
                        kv("Сеть Wi-Fi", engine.ssid)
                        kv("Адрес", engine.host ?? "—")
                        if let st = engine.status {
                            kv("ID камеры", st.cameraId)
                            kv("Прошивка мода", st.fw ?? "—")
                            kv("Канал", st.apChanspec.map { "\($0)" + (st.apWidth.map { " · \($0) МГц" } ?? "") } ?? "—")
                            kv("Питание Wi-Fi", st.powerText)
                            kv("Очередь", "\(st.queueLen ?? 0) записей · свободно \(st.ringFree ?? 0)")
                            kv("Подтверждено до", "#\(st.ack)")
                            kv("Отдано файлов", "\(st.filesServed ?? 0) · ошибок \(st.errors ?? 0)")
                            if let kib = st.xferKib, kib > 0, let send = st.xferSendMs, send > 0 {
                                kv("Скорость камеры", String(format: "%.1f МБ/с (отправка)", Double(kib) / 1024 / (Double(send) / 1000)))
                            }
                            kv("Работает", st.uptimeMs.map { Fmt.eta(Double($0) / 1000).replacingOccurrences(of: "≈ ", with: "") } ?? "—")
                            if st.weakPassphrase == 1 {
                                Label("У камеры стандартный пароль Wi-Fi: любой рядом может забрать фото. Задайте psk в wifisync.cfg.",
                                      systemImage: "exclamationmark.shield").font(.caption).foregroundStyle(.orange)
                            }
                        } else {
                            Text("Камера ещё не отвечала. Подключитесь к \(engine.ssid) в Настройках iOS.")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                    }
                    .glassCard()
                }
                .padding()
            }
        }
        .background(Backdrop())
        .navigationTitle("Камера")
        .navigationBarTitleDisplayMode(.inline)
    }

    private func fact(_ title: String, _ value: String, _ icon: String) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            Image(systemName: icon).foregroundStyle(.orange)
            Text(value).font(.headline).lineLimit(1).minimumScaleFactor(0.6)
            Text(title).font(.caption2).foregroundStyle(.secondary).lineLimit(2)
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .glassEffect(.regular, in: .rect(cornerRadius: 18))
    }

    private func kv(_ k: String, _ v: String) -> some View {
        HStack {
            Text(k).foregroundStyle(.secondary)
            Spacer()
            Text(v).multilineTextAlignment(.trailing)
        }
        .font(.subheadline)
    }
}
