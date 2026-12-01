import Foundation

/// Finds a WiFiSync camera on the phone's own IPv4 networks (Wi-Fi, or the
/// Personal Hotspot when the camera runs in mode=sta): TCP :8765, then /status.
enum Discovery {
    struct Iface { var name: String; var addr: UInt32; var mask: UInt32 }

    static func interfaces() -> [Iface] {
        var out: [Iface] = []
        var head: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&head) == 0, let first = head else { return [] }
        defer { freeifaddrs(head) }
        var p: UnsafeMutablePointer<ifaddrs>? = first
        while let cur = p {
            defer { p = cur.pointee.ifa_next }
            let flags = Int32(cur.pointee.ifa_flags)
            guard flags & IFF_UP != 0, flags & IFF_LOOPBACK == 0,
                  let sa = cur.pointee.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET),
                  let nm = cur.pointee.ifa_netmask else { continue }
            let name = String(cString: cur.pointee.ifa_name)
            // Wi-Fi (en*) and Personal Hotspot bridge (bridge*/ap*); skip cellular pdp_ip*.
            guard name.hasPrefix("en") || name.hasPrefix("bridge") || name.hasPrefix("ap") else { continue }
            let a = sa.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { UInt32(bigEndian: $0.pointee.sin_addr.s_addr) }
            let m = nm.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { UInt32(bigEndian: $0.pointee.sin_addr.s_addr) }
            if a >> 16 == 0xA9FE { continue }  // 169.254/16 link-local
            out.append(Iface(name: name, addr: a, mask: m))
        }
        return out
    }

    static func ipString(_ v: UInt32) -> String {
        "\(v >> 24 & 0xFF).\(v >> 16 & 0xFF).\(v >> 8 & 0xFF).\(v & 0xFF)"
    }

    static func candidates() -> [String] {
        var hosts: [String] = ["192.168.122.1"]       // the camera's own AP first
        for i in interfaces() {
            var mask = i.mask
            if mask < 0xFFFF_FC00 { mask = 0xFFFF_FF00 } // no wider than /22 → use /24
            let net = i.addr & mask
            let bcast = net | ~mask
            guard bcast > net + 1 else { continue }
            for h in (net + 1)..<bcast where h != i.addr {
                hosts.append(ipString(h))
            }
        }
        var seen = Set<String>()
        return hosts.filter { seen.insert($0).inserted }
    }

    /// Returns the first host that answers /status as a WiFiSync camera.
    static func find(port: Int = 8765) async -> (String, CameraStatus)? {
        let hosts = candidates()
        return await withTaskGroup(of: (String, CameraStatus)?.self) { group in
            var it = hosts.makeIterator()
            var running = 0
            func addNext() -> Bool {
                guard let h = it.next() else { return false }
                group.addTask {
                    let c = CameraClient(host: h, port: port)
                    guard let st = try? await c.status(timeout: 1.5) else { return nil }
                    return (h, st)
                }
                return true
            }
            while running < 48, addNext() { running += 1 }
            while let r = await group.next() {
                if let r { group.cancelAll(); return r }
                _ = addNext()
            }
            return nil
        }
    }
}
