import SwiftUI

/// Settings section "Сеть для камеры": hand the camera a Wi-Fi network with one
/// button, over the camera's own access point (POST /network, see
/// CameraNetworkSender.swift). Networks sent before are kept (SavedNetworks)
/// and can be sent again with one tap; the network the iPhone is on now is
/// offered when iOS tells its name.
struct BLEWiFiSection: View {
    @Environment(SyncEngine.self) private var engine
    @AppStorage("bleSSID") private var ssid = ""
    @State private var password = ""
    @State private var showPassword = false
    @AppStorage("bleJoinNow") private var joinNow = true
    @State private var busy = false
    @State private var status: String?
    @State private var failed = false
    @State private var saved = SavedNetworks()
    @State private var current: String?
    @State private var currentWiFi = CurrentWiFi()

    var body: some View {
        Section {
            if let current, current != ssid {
                Button {
                    pick(current)
                } label: {
                    Label("Текущая сеть iPhone: \(current)", systemImage: "wifi")
                }
            }
            TextField("Имя сети (SSID)", text: $ssid)
                .textInputAutocapitalization(.never).autocorrectionDisabled()
            HStack {
                Group {
                    if showPassword { TextField("Пароль сети", text: $password) }
                    else { SecureField("Пароль сети", text: $password) }
                }
                .textInputAutocapitalization(.never).autocorrectionDisabled()
                Button { showPassword.toggle() } label: { Image(systemName: showPassword ? "eye.slash" : "eye") }
                    .buttonStyle(.borderless)
            }
            Toggle("Подключиться сразу", isOn: $joinNow)
            Button {
                send(ssid: ssid, password: password)
            } label: {
                HStack {
                    Text("Отправить камере").bold()
                    if busy { Spacer(); ProgressView() }
                }
                .frame(maxWidth: .infinity)
            }
            .buttonStyle(.borderedProminent)
            .disabled(busy || ssid.isEmpty)
            if let status {
                Text(status).font(.footnote).foregroundStyle(failed ? .red : .secondary)
            }
        } header: { Text("Сеть для камеры") } footer: {
            Text(CameraNetworkSender.canJoinCameraAP
                 ? "Камера должна раздавать свой Wi-Fi (WiFiSync включён). Телефон сам подключится к ней, передаст сеть и вернётся к обычному Wi-Fi. Если камера не сможет подключиться, она снова включит свою сеть."
                 : "Камера должна раздавать свой Wi-Fi (WiFiSync включён), а телефон — быть подключён к нему. Если камера не сможет подключиться, она снова включит свою сеть.")
        }
        .task {
            if password.isEmpty, !ssid.isEmpty { password = saved.password(for: ssid) }
            // Read before the phone moves to the camera's AP; the camera's own
            // network is not one to send.
            if let s = await currentWiFi.ssid(), s != engine.ssid {
                current = s
                if ssid.isEmpty { pick(s) }
            }
        }

        if !saved.names.isEmpty {
            Section {
                ForEach(saved.names, id: \.self) { name in
                    HStack {
                        Button { pick(name) } label: {
                            HStack {
                                Text(name).foregroundStyle(.primary)
                                if saved.password(for: name).isEmpty {
                                    Text("без пароля").font(.caption).foregroundStyle(.secondary)
                                }
                            }
                        }
                        .buttonStyle(.borderless)
                        Spacer()
                        Button {
                            pick(name)
                            send(ssid: name, password: saved.password(for: name))
                        } label: {
                            Image(systemName: "paperplane.fill")
                        }
                        .buttonStyle(.borderless)
                        .disabled(busy)
                    }
                }
                .onDelete { idx in idx.map { saved.names[$0] }.forEach(saved.forget) }
            } header: { Text("Сохранённые сети") } footer: {
                Text("Нажми на имя, чтобы подставить сеть, или на самолётик, чтобы сразу отправить её камере. Смахни влево, чтобы удалить.")
            }
        }
    }

    private func pick(_ name: String) {
        ssid = name
        password = saved.password(for: name)
        status = nil
        failed = false
    }

    private func successText(_ name: String) -> String {
        joinNow
            ? "Готово. Камера переключается на сеть «\(name)»…"
            : "Готово. Камера подключится к «\(name)» при следующем включении Wi-Fi."
    }

    private func send(ssid name: String, password psk: String) {
        busy = true
        failed = false
        status = CameraNetworkSender.canJoinCameraAP ? "Подключаюсь к Wi-Fi камеры…" : "Отправляю…"
        let cameraSSID = engine.ssid
        let cameraPSK = engine.passphrase
        Task {
            defer { busy = false }
            do {
                try await CameraNetworkSender().send(ssid: name, passphrase: psk, join: joinNow,
                                                     cameraSSID: cameraSSID, cameraPassphrase: cameraPSK)
                saved.remember(ssid: name, password: psk)
                status = successText(name)
                if joinNow { engine.cameraChangedNetwork() }
            } catch CameraNetworkSenderError.cameraUnreachable where !CameraNetworkSender.canJoinCameraAP {
                failed = true
                status = "Подключись к Wi-Fi камеры «\(cameraSSID)» в Настройках и вернись, затем нажми ещё раз."
            } catch {
                failed = true
                status = error.localizedDescription
            }
        }
    }
}
