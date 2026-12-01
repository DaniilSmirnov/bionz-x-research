// CameraWiFiProvisioner.swift — the "WSYN" packet that hands the camera a Wi-Fi
// network (mods/wifisync/wifisync_ble.h). CameraNetworkSender sends it with
// POST /network over the camera's own access point. (The Bluetooth way it was
// first written for is gone from the mod and the app.)

import Foundation

enum CameraWiFiProvisionerError: LocalizedError {
    case invalidSSID
    case invalidPassphrase

    var errorDescription: String? {
        switch self {
        case .invalidSSID: return "Имя сети: от 1 до 32 байт."
        case .invalidPassphrase: return "Пароль: 8–63 символа ASCII или пусто для открытой сети."
        }
    }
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
