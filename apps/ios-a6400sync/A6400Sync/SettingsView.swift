import SwiftUI

struct SettingsView: View {
    @Environment(SyncEngine.self) private var engine
    @Environment(\.openURL) private var openURL
    @State private var showPassword = false
    @State private var forgetCamera: String?
    @State private var confirmClear = false
    @State private var showLog = false

    var body: some View {
        @Bindable var e = engine
        NavigationStack {
            Form {
                Section {
                    TextField("Имя Wi-Fi камеры", text: $e.ssid)
                        .textInputAutocapitalization(.never).autocorrectionDisabled()
                    HStack {
                        Group {
                            if showPassword { TextField("Пароль Wi-Fi", text: $e.passphrase) }
                            else { SecureField("Пароль Wi-Fi", text: $e.passphrase) }
                        }
                        .textInputAutocapitalization(.never).autocorrectionDisabled()
                        Button { showPassword.toggle() } label: { Image(systemName: showPassword ? "eye.slash" : "eye") }
                            .buttonStyle(.borderless)
                    }
                    Button("Открыть настройки Wi-Fi") {
                        if let u = URL(string: "App-prefs:WIFI") { openURL(u) }
                    }
                } header: { Text("Подключение к камере") } footer: {
                    Text("Камера создаёт свою сеть Wi-Fi. Подключитесь к ней в Настройках iOS: с бесплатным Apple ID приложение не может подключаться к Wi-Fi само. Пароль здесь — для справки.")
                }

                BLEWiFiSection()

                Section {
                    TextField("Адрес (пусто = 192.168.122.1, затем поиск)", text: $e.manualHost)
                        .keyboardType(.numbersAndPunctuation)
                        .textInputAutocapitalization(.never).autocorrectionDisabled()
                    Stepper("Порт: \(engine.port)", value: $e.port, in: 1...65535)
                    Button("Вернуть по умолчанию") { e.manualHost = ""; e.port = 8765 }
                } header: { Text("Дополнительно") } footer: {
                    Text("Меняйте, только если камера работает по другому адресу (например, в режиме mode=sta через точку доступа iPhone).")
                }

                Section {
                    Toggle("Мгновенное превью RAW", isOn: $e.rawPreviews)
                    Toggle("Не гасить экран во время синхронизации", isOn: $e.keepScreenOn)
                } header: { Text("Передача") } footer: {
                    Text("Превью RAW показывает кадр сразу, пока 14-битный RAW ещё качается. Запрос /preview ещё не проверялся на настоящей камере, поэтому выключен по умолчанию.")
                }

                Section {
                    Toggle("Сохранять в «Фото»", isOn: $e.saveToPhotos)
                    Toggle("Складывать в альбом «A6400 Sync»", isOn: $e.useAlbum).disabled(!engine.saveToPhotos)
                    Toggle("Оставлять копию в «Файлы»", isOn: $e.keepCopyInFiles)
                    Button("Открыть в «Файлах»") {
                        let path = SyncStore.photosDir.path
                        if let u = URL(string: "shareddocuments://" + path) { openURL(u) }
                    }
                } header: { Text("Где хранятся снимки") } footer: {
                    Text("RAW сохраняется ровно таким, каким его записала камера. Копии с плёнкой — отдельными JPEG рядом. Альбому нужен полный доступ к «Фото».")
                }

                Section {
                    if engine.cameras.isEmpty {
                        Text("Пока нет снимков").foregroundStyle(.secondary)
                    }
                    ForEach(engine.cameras, id: \.id) { c in
                        HStack {
                            VStack(alignment: .leading) {
                                Text("Камера \(c.id)" + (c.id == engine.currentCamera ? " · эта камера" : ""))
                                Text("\(c.count) снимков · последний \(Fmt.since(c.last))")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                            Spacer()
                            Button("Забыть", role: .destructive) { forgetCamera = c.id }.buttonStyle(.borderless)
                        }
                    }
                    if !engine.cameras.isEmpty {
                        Button("Очистить всю историю", role: .destructive) { confirmClear = true }
                    }
                } header: { Text("История снимков") } footer: {
                    Text("«Забыть» убирает снимки только из списков приложения. Файлы остаются в «Фото», а на камере ничего не меняется.")
                }

                Section {
                    Label("iOS приостанавливает приложение примерно через 30 секунд после ухода в фон. Держите его открытым во время съёмки: экран не погаснет, пока идёт синхронизация.",
                          systemImage: "info.circle")
                        .font(.footnote)
                    Button("Журнал передачи") { showLog = true }
                } header: { Text("Фон") }
            }
            .scrollContentBackground(.hidden)
            .background(Backdrop())
            .navigationTitle("Настройки")
            .sheet(isPresented: $showLog) { LogView() }
            .confirmationDialog("Забыть снимки этой камеры?", isPresented: Binding(get: { forgetCamera != nil }, set: { if !$0 { forgetCamera = nil } }),
                                titleVisibility: .visible) {
                Button("Забыть", role: .destructive) { if let c = forgetCamera { engine.forget(camera: c) } }
            } message: { Text("Файлы останутся в «Фото».") }
            .confirmationDialog("Очистить всю историю?", isPresented: $confirmClear, titleVisibility: .visible) {
                Button("Очистить", role: .destructive) { engine.clearAllHistory() }
            } message: { Text("Все снимки уйдут из списков приложения. Файлы останутся в «Фото».") }
        }
    }
}
