import CoreLocation
import Foundation
import NetworkExtension

/// Networks already sent to the camera: names in UserDefaults (most recent
/// first), passwords in the Keychain (account "net:<ssid>").
@MainActor
@Observable
final class SavedNetworks {
    private static let key = "savedCameraNetworks"
    private static let limit = 20
    private(set) var names: [String]

    init() {
        names = UserDefaults.standard.stringArray(forKey: Self.key) ?? []
    }

    func password(for ssid: String) -> String { Keychain.get("net:" + ssid) ?? "" }

    /// After a successful send: to the top of the list, password updated.
    func remember(ssid: String, password: String) {
        guard !ssid.isEmpty else { return }
        Keychain.set("net:" + ssid, password)
        names.removeAll { $0 == ssid }
        names.insert(ssid, at: 0)
        if names.count > Self.limit {
            for old in names[Self.limit...] { Keychain.set("net:" + old, "") }
            names = Array(names.prefix(Self.limit))
        }
        UserDefaults.standard.set(names, forKey: Self.key)
    }

    func forget(_ ssid: String) {
        Keychain.set("net:" + ssid, "")
        names.removeAll { $0 == ssid }
        UserDefaults.standard.set(names, forKey: Self.key)
    }
}

/// The SSID the iPhone is on now. iOS gives it only with the "Access WiFi
/// Information" capability and location permission; without either the
/// answer is nil and the user types the name. The password is never given.
@MainActor
final class CurrentWiFi: NSObject, CLLocationManagerDelegate {
    private let lm = CLLocationManager()
    private var waiting: CheckedContinuation<Void, Never>?

    func ssid() async -> String? {
        lm.delegate = self
        if lm.authorizationStatus == .notDetermined {
            await withCheckedContinuation { c in
                waiting = c
                lm.requestWhenInUseAuthorization()
            }
        }
        switch lm.authorizationStatus {
        case .authorizedWhenInUse, .authorizedAlways: break
        default: return nil
        }
        let net = await NEHotspotNetwork.fetchCurrent()
        return net?.ssid
    }

    nonisolated func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        Task { @MainActor in
            guard manager.authorizationStatus != .notDetermined, let c = self.waiting else { return }
            self.waiting = nil
            c.resume()
        }
    }
}
