// CameraWiFiProvisioner.swift — sends a Wi-Fi network to an ILCE-6400 running
// WiFiSync over Bluetooth LE (see mods/wifisync/wifisync_ble.h).
//
// The camera has no stock Wi-Fi characteristic. WiFiSync watches writes to the
// stock location characteristic DD11 (service 8000DD00-DD00-FFFF-FFFF-FFFFFFFFFFFF)
// and takes a packet that starts with "WSYN". Sony's own handler then rejects
// that packet as an unknown location command, so the write usually completes
// with an ATT error: that is expected and counts as delivered. Only an
// authentication / encryption error means the phone is not paired yet.
//
// Info.plist needs NSBluetoothAlwaysUsageDescription.
//
// Usage:
//   let p = CameraWiFiProvisioner()
//   let result = try await p.send(ssid: "HomeNet", passphrase: "secret", join: true)

import CoreBluetooth
import Foundation

enum CameraWiFiProvisionerError: LocalizedError {
    case bluetoothUnavailable(CBManagerState)
    case invalidSSID
    case invalidPassphrase
    case cameraNotFound
    case serviceNotFound
    case notPaired
    case pairingLost
    case connectionFailed(Error?)
    case writeFailed(Error)

    var errorDescription: String? {
        switch self {
        case .bluetoothUnavailable(let s): return "Bluetooth недоступен (\(s.rawValue))."
        case .invalidSSID: return "Имя сети: от 1 до 32 байт."
        case .invalidPassphrase: return "Пароль: 8–63 символа ASCII или пусто для открытой сети."
        case .cameraNotFound: return "Камера не найдена. Включи Bluetooth на камере и подойди ближе."
        case .serviceNotFound: return "У камеры не найден сервис геолокации. Включи «Связь с инфо о местоп.» в меню камеры."
        case .notPaired: return "Камера не сопряжена с телефоном. Сопряги её в меню камеры (Bluetooth → Сопряжение)."
        case .pairingLost: return "Камера забыла сопряжение с телефоном. В Настройках iPhone → Bluetooth нажми «Забыть это устройство» у камеры, затем на камере включи Сопряжение и отправь ещё раз."
        case .connectionFailed(let e): return "Не удалось подключиться к камере: \(e?.localizedDescription ?? "нет ответа")."
        case .writeFailed(let e): return "Не удалось отправить сеть: \(e.localizedDescription)."
        }
    }
}

enum CameraWiFiProvisionResult {
    /// The camera acknowledged the write (unlikely: Sony's handler rejects our packet).
    case acknowledged
    /// The camera answered with the expected application error: WiFiSync has the packet.
    case deliveredWithStockError(CBATTError.Code)
}

/// Packet layout, mirrored from wifisync_ble.h.
enum WiFiSyncBLEPacket {
    static let version: UInt8 = 1
    static let flagJoin: UInt8 = 0x01

    static func make(ssid: String, passphrase: String, join: Bool) throws -> Data {
        let s = Array(ssid.utf8)
        let p = Array(passphrase.utf8)
        guard (1...32).contains(s.count), !s.contains(0) else { throw CameraWiFiProvisionerError.invalidSSID }
        let pskOK: Bool = {
            if p.isEmpty { return true }
            return (8...63).contains(p.count) && p.allSatisfy { $0 >= 0x20 && $0 <= 0x7E }
        }()
        guard pskOK else { throw CameraWiFiProvisionerError.invalidPassphrase }
        var b: [UInt8] = Array("WSYN".utf8) + [version, join ? flagJoin : 0, UInt8(s.count), UInt8(p.count)]
        b += s
        b += p
        let crc = crc32(b)
        b += [UInt8(crc & 0xFF), UInt8((crc >> 8) & 0xFF), UInt8((crc >> 16) & 0xFF), UInt8(crc >> 24)]
        return Data(b)
    }

    static func crc32(_ bytes: [UInt8]) -> UInt32 {
        var c: UInt32 = 0xFFFF_FFFF
        for byte in bytes {
            c ^= UInt32(byte)
            for _ in 0..<8 { c = (c >> 1) ^ (0xEDB8_8320 & (0 &- (c & 1))) }
        }
        return ~c
    }
}

@MainActor
final class CameraWiFiProvisioner: NSObject {
    static let locationService = CBUUID(string: "8000DD00-DD00-FFFF-FFFF-FFFFFFFFFFFF")
    static let locationInfo = CBUUID(string: "DD11")
    /// Sony's Bluetooth SIG company id, little-endian at the start of the manufacturer data,
    /// followed by 0x03 (camera).
    static let sonyCameraPrefix: [UInt8] = [0x2D, 0x01, 0x03]

    private var central: CBCentralManager!
    private var stateWaiters: [CheckedContinuation<Void, Error>] = []
    private var found: CheckedContinuation<CBPeripheral, Error>?
    private var connected: CheckedContinuation<Void, Error>?
    private var discovered: CheckedContinuation<CBCharacteristic, Error>?
    private var written: CheckedContinuation<CameraWiFiProvisionResult, Error>?
    private var peripheral: CBPeripheral?

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: .main)
    }

    /// Finds the camera, connects, writes the network to DD11 and disconnects.
    func send(ssid: String, passphrase: String, join: Bool = true,
              timeout: Duration = .seconds(20)) async throws -> CameraWiFiProvisionResult {
        let packet = try WiFiSyncBLEPacket.make(ssid: ssid, passphrase: passphrase, join: join)
        try await poweredOn()
        let cam = try await withTimeout(timeout, or: .cameraNotFound) { try await self.scan() }
        defer { central.cancelPeripheralConnection(cam) }
        try await withTimeout(timeout, or: .connectionFailed(nil)) { try await self.connect(cam) }
        let ch = try await withTimeout(timeout, or: .serviceNotFound) { try await self.characteristic(on: cam) }
        return try await withTimeout(timeout, or: .connectionFailed(nil)) { try await self.write(packet, to: ch, on: cam) }
    }

    // MARK: steps

    private func poweredOn() async throws {
        switch central.state {
        case .poweredOn: return
        case .unknown, .resetting:
            try await withCheckedThrowingContinuation { stateWaiters.append($0) }
        default:
            throw CameraWiFiProvisionerError.bluetoothUnavailable(central.state)
        }
    }

    private func scan() async throws -> CBPeripheral {
        // A paired camera may already be connected to the system (location link).
        if let p = central.retrieveConnectedPeripherals(withServices: [Self.locationService]).first {
            peripheral = p
            return p
        }
        return try await withCheckedThrowingContinuation { c in
            found = c
            central.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        }
    }

    private func connect(_ p: CBPeripheral) async throws {
        if p.state == .connected { return }
        try await withCheckedThrowingContinuation { c in
            connected = c
            central.connect(p)
        }
    }

    private func characteristic(on p: CBPeripheral) async throws -> CBCharacteristic {
        try await withCheckedThrowingContinuation { c in
            discovered = c
            p.delegate = self
            p.discoverServices([Self.locationService])
        }
    }

    private func write(_ data: Data, to ch: CBCharacteristic, on p: CBPeripheral) async throws -> CameraWiFiProvisionResult {
        try await withCheckedThrowingContinuation { c in
            written = c
            // With response: longer than the MTU, CoreBluetooth uses a prepared (long) write,
            // which the camera supports on DD11.
            p.writeValue(data, for: ch, type: .withResponse)
        }
    }

    private func withTimeout<T: Sendable>(_ d: Duration, or err: CameraWiFiProvisionerError,
                                          _ body: @escaping @MainActor () async throws -> T) async throws -> T {
        try await withThrowingTaskGroup(of: T.self) { g in
            g.addTask { try await body() }
            g.addTask {
                try await Task.sleep(for: d)
                throw err
            }
            defer { g.cancelAll() }
            guard let v = try await g.next() else { throw err }
            return v
        }
    }
}

extension CameraWiFiProvisioner: CBCentralManagerDelegate, CBPeripheralDelegate {
    nonisolated func centralManagerDidUpdateState(_ central: CBCentralManager) {
        MainActor.assumeIsolated {
            let waiters = stateWaiters
            stateWaiters = []
            for w in waiters {
                if central.state == .poweredOn { w.resume() }
                else if central.state != .unknown && central.state != .resetting {
                    w.resume(throwing: CameraWiFiProvisionerError.bluetoothUnavailable(central.state))
                } else { stateWaiters.append(w) }
            }
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                                    advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard let m = advertisementData[CBAdvertisementDataManufacturerDataKey] as? Data,
              m.count >= 3, Array(m.prefix(3)) == CameraWiFiProvisioner.sonyCameraPrefix else { return }
        MainActor.assumeIsolated {
            central.stopScan()
            self.peripheral = peripheral
            found?.resume(returning: peripheral)
            found = nil
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        MainActor.assumeIsolated {
            connected?.resume()
            connected = nil
        }
    }

    nonisolated func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        MainActor.assumeIsolated {
            if let e = error as? CBError, e.code == .peerRemovedPairingInformation {
                // The camera lost the bond (e.g. its pairing was reset); iOS still holds old keys.
                connected?.resume(throwing: CameraWiFiProvisionerError.pairingLost)
            } else {
                connected?.resume(throwing: CameraWiFiProvisionerError.connectionFailed(error))
            }
            connected = nil
        }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        MainActor.assumeIsolated {
            guard let s = peripheral.services?.first(where: { $0.uuid == CameraWiFiProvisioner.locationService }) else {
                discovered?.resume(throwing: CameraWiFiProvisionerError.serviceNotFound)
                discovered = nil
                return
            }
            peripheral.discoverCharacteristics([CameraWiFiProvisioner.locationInfo], for: s)
        }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        MainActor.assumeIsolated {
            if let ch = service.characteristics?.first(where: { $0.uuid == CameraWiFiProvisioner.locationInfo }) {
                discovered?.resume(returning: ch)
            } else {
                discovered?.resume(throwing: CameraWiFiProvisionerError.serviceNotFound)
            }
            discovered = nil
        }
    }

    nonisolated func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        MainActor.assumeIsolated {
            defer { written = nil }
            guard let error else {
                written?.resume(returning: .acknowledged)
                return
            }
            if let att = error as? CBATTError {
                switch att.code {
                case .insufficientAuthentication, .insufficientEncryption, .insufficientAuthorization,
                     .insufficientEncryptionKeySize:
                    written?.resume(throwing: CameraWiFiProvisionerError.notPaired)
                default:
                    // Sony's location handler rejects our packet after WiFiSync has read it.
                    written?.resume(returning: .deliveredWithStockError(att.code))
                }
                return
            }
            written?.resume(throwing: CameraWiFiProvisionerError.writeFailed(error))
        }
    }
}
