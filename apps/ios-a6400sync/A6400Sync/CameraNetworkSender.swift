// CameraNetworkSender.swift — one button: hand a Wi-Fi network to an ILCE-6400
// running WiFiSync, over the camera's own access point.
//
//  1. The iPhone joins the camera's AP (NEHotspotConfiguration, joinOnce).
//  2. POST http://192.168.122.1:8765/network with the "WSYN" packet
//     (same layout as over BLE, see WiFiSyncBLEPacket in CameraWiFiProvisioner.swift).
//  3. The app forgets the camera's AP, so iOS goes back to the usual network.
//     About 1.5 s after replying, the camera leaves its AP and joins the sent
//     network. If the join fails (wrong password, out of range), the camera
//     goes back to its own AP, and the button can be pressed again.
//
// Needs: the "Hotspot Configuration" capability
// (com.apple.developer.networking.HotspotConfiguration = true in the entitlements),
// NSLocalNetworkUsageDescription in Info.plist (local HTTP to 192.168.122.1).

import Foundation
import NetworkExtension

enum CameraNetworkSenderError: LocalizedError {
    case joinFailed(Error)
    case cameraUnreachable
    case rejected(Int, String)

    var errorDescription: String? {
        switch self {
        case .joinFailed(let e):
            return "Не удалось подключиться к Wi-Fi камеры: \(e.localizedDescription). Включи WiFiSync на камере (режим точки доступа)."
        case .cameraUnreachable:
            return "Wi-Fi камеры подключён, но WiFiSync не отвечает. Проверь, что WiFiSync включён."
        case .rejected(let code, let body):
            return "Камера отклонила сеть (\(code)): \(body)"
        }
    }
}

@MainActor
final class CameraNetworkSender {
    static let cameraHost = "192.168.122.1"
    static let cameraPort = 8765
    /// true when the app is signed with com.apple.developer.networking.HotspotConfiguration.
    /// The free personal team's profile does not include it, so the user joins the
    /// camera's Wi-Fi in Settings and the app only POSTs.
    nonisolated static let canJoinCameraAP = false

    /// Sends ssid/passphrase to the camera. `cameraSSID`/`cameraPassphrase` are the
    /// camera's own AP (ssid=/psk= in wifisync.cfg).
    /// With `joinCameraAP == false` (no Hotspot Configuration entitlement), the
    /// iPhone must already be on the camera's Wi-Fi; only the POST is made.
    func send(ssid: String, passphrase: String, join: Bool = true,
              cameraSSID: String, cameraPassphrase: String,
              joinCameraAP: Bool = CameraNetworkSender.canJoinCameraAP) async throws {
        let packet = try WiFiSyncBLEPacket.make(ssid: ssid, passphrase: passphrase, join: join)
        guard joinCameraAP else {
            try await post(packet, attempts: 1)
            return
        }
        try await joinCamera(ssid: cameraSSID, passphrase: cameraPassphrase)
        defer { NEHotspotConfigurationManager.shared.removeConfiguration(forSSID: cameraSSID) }
        try await post(packet)
    }

    private func joinCamera(ssid: String, passphrase: String) async throws {
        let cfg = NEHotspotConfiguration(ssid: ssid, passphrase: passphrase, isWEP: false)
        cfg.joinOnce = true
        do {
            try await NEHotspotConfigurationManager.shared.apply(cfg)
        } catch let e as NSError where e.domain == NEHotspotConfigurationErrorDomain
                    && e.code == NEHotspotConfigurationError.alreadyAssociated.rawValue {
            // Already on the camera's AP.
        } catch {
            throw CameraNetworkSenderError.joinFailed(error)
        }
    }

    /// The route can need a moment after joining: a few tries, ~10 s in all.
    private func post(_ packet: Data, attempts: Int = 5) async throws {
        var req = URLRequest(url: URL(string: "http://\(Self.cameraHost):\(Self.cameraPort)/network")!)
        req.httpMethod = "POST"
        req.setValue("application/octet-stream", forHTTPHeaderField: "Content-Type")
        req.httpBody = packet
        req.timeoutInterval = 3
        var lastError: Error?
        for attempt in 0..<attempts {
            if attempt > 0 { try await Task.sleep(for: .seconds(2)) }
            do {
                let (data, resp) = try await URLSession.shared.data(for: req)
                let code = (resp as? HTTPURLResponse)?.statusCode ?? 0
                if code == 200 { return }
                throw CameraNetworkSenderError.rejected(code, String(decoding: data, as: UTF8.self))
            } catch let e as CameraNetworkSenderError {
                throw e
            } catch {
                lastError = error
            }
        }
        _ = lastError
        throw CameraNetworkSenderError.cameraUnreachable
    }
}
