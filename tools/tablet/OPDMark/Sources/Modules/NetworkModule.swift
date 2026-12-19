// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 9 — Network & Wireless (Loopback TCP/UDP, CoreWLAN PHY, Gateway/Target RTT, Zero-TCC Bluetooth).

import Foundation
import CoreWLAN
import CoreBluetooth
import IOKit

public enum NetworkModule {

    public static func run(netTarget: String?) -> [BenchmarkItemResult] {
        return [
            runLoopbackStack(),
            runWiFiPhyProbe(),
            runWirelessRttOrTarget(netTarget: netTarget),
            runBluetoothProbe()
        ]
    }

    // MARK: 1. Local Loopback TCP + UDP Throughput (Mandatory, 100% offline, 0 TCC)
    private static func runLoopbackStack() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()

        let tcpGbps = measureLoopbackTCP(pairs: 4, bytesPerPair: 64 * 1024 * 1024)
        let udpRes = measureLoopbackUDP(packets: 25000, payloadSize: 1200)

        let valid = tcpGbps > 0.1
        let tcpScore = ScoringEngine.scoreHigherIsBetter(measured: tcpGbps, reference: 18.0)
        let udpScore = ScoringEngine.scoreHigherIsBetter(measured: max(1.0, udpRes.kpps), reference: 180.0)
        let score = valid ? ScoringEngine.geometricMean([tcpScore, udpScore]) : 0.0

        return BenchmarkItemResult(
            id: "network.loopback_stack",
            name: "Local TCP/UDP Loopback Stack (4x Pairs)",
            category: .network,
            status: valid ? .pass : .fail,
            score: score,
            metrics: [
                "tcp_gbps": .number((tcpGbps * 100.0).rounded() / 100.0),
                "udp_kpps": .number((udpRes.kpps * 10.0).rounded() / 10.0),
                "udp_delivery_pct": .number((udpRes.deliveryPct * 10.0).rounded() / 10.0),
                "primary_value": .number((tcpGbps * 100.0).rounded() / 100.0),
                "primary_unit": .text("Gbps")
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "TCP=%.2f Gbps, UDP=%.1f kpps (delivery=%.1f%%)", tcpGbps, udpRes.kpps, udpRes.deliveryPct)
        )
    }

    private static func measureLoopbackTCP(pairs: Int, bytesPerPair: Int) -> Double {
        let listenFd = socket(AF_INET, SOCK_STREAM, 0)
        guard listenFd >= 0 else { return 0 }
        defer { close(listenFd) }

        var yes: Int32 = 1
        setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = 0
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")

        let bindOk = withUnsafePointer(to: &addr) { ptr -> Int32 in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(listenFd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bindOk == 0, listen(listenFd, Int32(pairs * 2)) == 0 else { return 0 }

        var boundAddr = sockaddr_in()
        var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        withUnsafeMutablePointer(to: &boundAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                _ = getsockname(listenFd, $0, &addrLen)
            }
        }
        let port = boundAddr.sin_port

        let group = DispatchGroup()
        let lock = NSLock()
        var totalRxBytes: Int64 = 0
        let chunkSize = 65536

        // Server accept loop
        group.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            let rxGroup = DispatchGroup()
            for _ in 0..<pairs {
                let cfd = accept(listenFd, nil, nil)
                if cfd < 0 { continue }
                rxGroup.enter()
                DispatchQueue.global(qos: .userInitiated).async {
                    var buf = [UInt8](repeating: 0, count: chunkSize)
                    var got: Int64 = 0
                    while true {
                        let n = recv(cfd, &buf, chunkSize, 0)
                        if n <= 0 { break }
                        got += Int64(n)
                    }
                    close(cfd)
                    lock.lock()
                    totalRxBytes += got
                    lock.unlock()
                    rxGroup.leave()
                }
            }
            rxGroup.wait()
            group.leave()
        }

        let t0 = CFAbsoluteTimeGetCurrent()
        for _ in 0..<pairs {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                let fd = socket(AF_INET, SOCK_STREAM, 0)
                if fd >= 0 {
                    var saddr = sockaddr_in()
                    saddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                    saddr.sin_family = sa_family_t(AF_INET)
                    saddr.sin_port = port
                    saddr.sin_addr.s_addr = inet_addr("127.0.0.1")
                    let connOk = withUnsafePointer(to: &saddr) { ptr -> Int32 in
                        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                            connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                        }
                    }
                    if connOk == 0 {
                        let txBuf = [UInt8](repeating: 0x5a, count: chunkSize)
                        var sent = 0
                        while sent < bytesPerPair {
                            let toSend = min(chunkSize, bytesPerPair - sent)
                            let n = send(fd, txBuf, toSend, 0)
                            if n <= 0 { break }
                            sent += n
                        }
                    }
                    close(fd)
                }
                group.leave()
            }
        }

        _ = group.wait(timeout: .now() + 5.0)
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - t0)
        return (Double(totalRxBytes) * 8.0 / elapsed) / 1e9
    }

    private static func measureLoopbackUDP(packets: Int, payloadSize: Int) -> (kpps: Double, deliveryPct: Double) {
        let rxFd = socket(AF_INET, SOCK_DGRAM, 0)
        let txFd = socket(AF_INET, SOCK_DGRAM, 0)
        guard rxFd >= 0, txFd >= 0 else {
            if rxFd >= 0 { close(rxFd) }
            if txFd >= 0 { close(txFd) }
            return (0, 0)
        }
        defer { close(rxFd); close(txFd) }

        var rcvBuf: Int32 = 4 * 1024 * 1024
        setsockopt(rxFd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 0, tv_usec: 250_000)
        setsockopt(rxFd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = 0
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")

        let bindOk = withUnsafePointer(to: &addr) { ptr -> Int32 in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(rxFd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bindOk == 0 else { return (0, 0) }

        var boundAddr = sockaddr_in()
        var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        withUnsafeMutablePointer(to: &boundAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                _ = getsockname(rxFd, $0, &addrLen)
            }
        }

        let group = DispatchGroup()
        var received = 0
        group.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            var buf = [UInt8](repeating: 0, count: payloadSize + 64)
            while received < packets {
                let n = recv(rxFd, &buf, buf.count, 0)
                if n <= 0 { break }
                received += 1
            }
            group.leave()
        }

        let payload = [UInt8](repeating: 0xa5, count: payloadSize)
        let t0 = CFAbsoluteTimeGetCurrent()
        for _ in 0..<packets {
            _ = withUnsafePointer(to: &boundAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    sendto(txFd, payload, payloadSize, 0, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }
        _ = group.wait(timeout: .now() + 3.0)
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - t0)
        let kpps = (Double(received) / elapsed) / 1000.0
        let pct = (Double(received) / Double(max(1, packets))) * 100.0
        return (kpps, pct)
    }

    // MARK: 2. Wi-Fi PHY Hardware Status (CoreWLAN, location-free, zero TCC)
    private static func runWiFiPhyProbe() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let iface = CWWiFiClient.shared().interface() else {
            return BenchmarkItemResult(
                id: "network.wifi_phy",
                name: "Wi-Fi PHY Link Status (CoreWLAN)",
                category: .network,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "No Wi-Fi interface available"
            )
        }

        let powerOn = iface.powerOn()
        let txRate = iface.transmitRate()
        let rssi = iface.rssiValue()
        let noise = iface.noiseMeasurement()
        let ch = iface.wlanChannel()
        let chNum = ch?.channelNumber ?? 0
        let bandStr: String
        switch ch?.channelBand {
        case .band2GHz: bandStr = "2.4GHz"
        case .band5GHz: bandStr = "5GHz"
        case .band6GHz: bandStr = "6GHz"
        default: bandStr = "unknown"
        }
        let widthMHz: Int
        switch ch?.channelWidth {
        case .width20MHz: widthMHz = 20
        case .width40MHz: widthMHz = 40
        case .width80MHz: widthMHz = 80
        case .width160MHz: widthMHz = 160
        default: widthMHz = 0
        }
        let phyStr: String
        switch iface.activePHYMode() {
        case .mode11ax: phyStr = "802.11ax (Wi-Fi 6)"
        case .mode11ac: phyStr = "802.11ac (Wi-Fi 5)"
        case .mode11n:  phyStr = "802.11n"
        case .mode11g:  phyStr = "802.11g"
        case .mode11a:  phyStr = "802.11a"
        default:
            // macOS 15+/26+ may report Wi-Fi 7 (11be) raw value beyond enum cases
            let raw = iface.activePHYMode().rawValue
            phyStr = raw > 6 ? "802.11be (Wi-Fi 7, raw=\(raw))" : "none"
        }

        guard powerOn && txRate > 0 else {
            return BenchmarkItemResult(
                id: "network.wifi_phy",
                name: "Wi-Fi PHY Link Status (CoreWLAN)",
                category: .network,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Wi-Fi power=\(powerOn), unassociated (txRate=\(txRate) Mbps)"
            )
        }

        let score = ScoringEngine.scoreHigherIsBetter(measured: txRate, reference: 866.0, clampMax: 2500.0)
        return BenchmarkItemResult(
            id: "network.wifi_phy",
            name: "Wi-Fi PHY Link Status (CoreWLAN)",
            category: .network,
            status: .pass,
            score: score,
            metrics: [
                "tx_rate_mbps": .number(txRate),
                "primary_value": .number(txRate),
                "primary_unit": .text("Mbps"),
                "rssi_dbm": .number(Double(rssi)),
                "noise_dbm": .number(Double(noise)),
                "snr_db": .number(Double(rssi - noise)),
                "channel": .number(Double(chNum)),
                "band": .text(bandStr),
                "width_mhz": .number(Double(widthMHz)),
                "phy_mode": .text(phyStr)
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%@ %@ ch%d (%dMHz) Tx=%.0f Mbps RSSI=%ddBm (SNR=%ddB)",
                          phyStr, bandStr, chNum, widthMHz, txRate, rssi, rssi - noise)
        )
    }

    // MARK: 3. Active Wireless RTT Jitter (Default Gateway via /sbin/ping) or --net-target
    private static func runWirelessRttOrTarget(netTarget: String?) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()

        if let target = netTarget, !target.isEmpty {
            return runExplicitNetTarget(target: target, startTime: t0)
        }

        // Auto-discover default IPv4 gateway via /sbin/route (zero TCC!)
        let routeRes = SystemProbe.runCommand("/sbin/route", args: ["-n", "get", "default"], timeoutSeconds: 2.0)
        var gateway: String? = nil
        if !routeRes.timedOut && routeRes.exitCode == 0 {
            for line in routeRes.stdout.split(separator: "\n") {
                let trimmed = line.trimmingCharacters(in: .whitespaces)
                if trimmed.hasPrefix("gateway:") {
                    gateway = trimmed.replacingOccurrences(of: "gateway:", with: "").trimmingCharacters(in: .whitespaces)
                    break
                }
            }
        }

        guard let gw = gateway, !gw.isEmpty else {
            return BenchmarkItemResult(
                id: "network.wireless_rtt",
                name: "Active Network Gateway RTT & Jitter",
                category: .network,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "No default gateway or --net-target configured (auto-SKIP)"
            )
        }

        // 16 pings @ 100ms interval (~1.6s, hard timeout 4.5s) via system /sbin/ping (zero Local Network TCC)
        // Drop the first sample to exclude cold ARP resolution spike.
        let pingRes = SystemProbe.runCommand("/sbin/ping", args: ["-c", "16", "-i", "0.1", "-W", "800", gw], timeoutSeconds: 4.5)
        guard !pingRes.timedOut else {
            return BenchmarkItemResult(
                id: "network.wireless_rtt",
                name: "Active Network Gateway RTT & Jitter",
                category: .network,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Gateway \(gw) ping timed out (auto-SKIP)"
            )
        }

        var rtts: [Double] = []
        for line in pingRes.stdout.split(separator: "\n") {
            if let range = line.range(of: "time=") {
                let sub = line[range.upperBound...]
                let numStr = sub.prefix { $0.isNumber || $0 == "." }
                if let val = Double(numStr) { rtts.append(val) }
            }
        }

        guard !rtts.isEmpty else {
            return BenchmarkItemResult(
                id: "network.wireless_rtt",
                name: "Active Network Gateway RTT & Jitter",
                category: .network,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Gateway \(gw) unreachable (ICMP blocked or offline)"
            )
        }

        if rtts.count > 4 {
            rtts.removeFirst() // discard cold ARP warmup ping
        }
        let sorted = rtts.sorted()
        let avg = rtts.reduce(0, +) / Double(rtts.count)
        let p95 = sorted[min(sorted.count - 1, Int(Double(sorted.count - 1) * 0.95))]
        var jitter = 0.0
        if rtts.count >= 2 {
            var diffs = 0.0
            for i in 1..<rtts.count { diffs += abs(rtts[i] - rtts[i - 1]) }
            jitter = diffs / Double(rtts.count - 1)
        }
        let lossPct = (Double(max(0, 15 - rtts.count)) / 15.0) * 100.0
        let score = ScoringEngine.scoreLowerIsBetter(measured: max(0.5, avg + jitter), reference: 4.5, clampMax: 2000.0)

        return BenchmarkItemResult(
            id: "network.wireless_rtt",
            name: "Active Network Gateway RTT & Jitter",
            category: .network,
            status: .pass,
            score: score,
            metrics: [
                "gateway": .text(gw),
                "rtt_avg_ms": .number((avg * 100.0).rounded() / 100.0),
                "rtt_p95_ms": .number((p95 * 100.0).rounded() / 100.0),
                "rtt_jitter_ms": .number((jitter * 100.0).rounded() / 100.0),
                "packet_loss_pct": .number((lossPct * 10.0).rounded() / 10.0),
                "primary_value": .number((avg * 100.0).rounded() / 100.0),
                "primary_unit": .text("ms")
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "GW %@: avg=%.2fms P95=%.2fms jitter=%.2fms loss=%.0f%%", gw, avg, p95, jitter, lossPct)
        )
    }

    private static func runExplicitNetTarget(target: String, startTime: CFAbsoluteTime) -> BenchmarkItemResult {
        let parts = target.split(separator: ":")
        let host = String(parts[0])
        let port = parts.count > 1 ? (UInt16(parts[1]) ?? 80) : 80

        var hints = addrinfo()
        hints.ai_family = AF_UNSPEC
        hints.ai_socktype = SOCK_STREAM
        var res: UnsafeMutablePointer<addrinfo>?
        guard getaddrinfo(host, "\(port)", &hints, &res) == 0, let ai = res else {
            return BenchmarkItemResult(id: "network.wireless_rtt", name: "Target Network Probe", category: .network, status: .skip, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - startTime, notes: "Failed to resolve --net-target \(target)")
        }
        defer { freeaddrinfo(res) }

        var rtts: [Double] = []
        for _ in 0..<5 {
            let fd = socket(ai.pointee.ai_family, ai.pointee.ai_socktype, ai.pointee.ai_protocol)
            if fd < 0 { continue }
            var tv = timeval(tv_sec: 1, tv_usec: 0)
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
            let c0 = CFAbsoluteTimeGetCurrent()
            let ok = connect(fd, ai.pointee.ai_addr, ai.pointee.ai_addrlen)
            let dt = (CFAbsoluteTimeGetCurrent() - c0) * 1000.0
            close(fd)
            if ok == 0 { rtts.append(dt) }
        }

        guard !rtts.isEmpty else {
            return BenchmarkItemResult(id: "network.wireless_rtt", name: "Target Network Probe", category: .network, status: .skip, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - startTime, notes: "TCP connect to \(target) failed")
        }
        let avg = rtts.reduce(0, +) / Double(rtts.count)
        let score = ScoringEngine.scoreLowerIsBetter(measured: max(0.5, avg), reference: 5.0, clampMax: 2000.0)
        return BenchmarkItemResult(
            id: "network.wireless_rtt",
            name: "Target Network TCP RTT (\(target))",
            category: .network,
            status: .pass,
            score: score,
            metrics: [
                "target": .text(target),
                "tcp_rtt_avg_ms": .number((avg * 100.0).rounded() / 100.0),
                "primary_value": .number((avg * 100.0).rounded() / 100.0),
                "primary_unit": .text("ms")
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - startTime,
            notes: String(format: "TCP %@ avg connect RTT=%.2fms (%d/5 ok)", target, avg, rtts.count)
        )
    }

    // MARK: 4. Bluetooth Controller Probe (Zero-TCC, 3s hard timeout, no peripherals required)
    private final class BTProbeDelegate: NSObject, CBCentralManagerDelegate {
        let sem = DispatchSemaphore(value: 0)
        var state: CBManagerState = .unknown
        var discovered: Set<UUID> = []
        private var signaled = false

        func centralManagerDidUpdateState(_ central: CBCentralManager) {
            state = central.state
            if state == .poweredOn {
                central.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
            }
            if !signaled && state != .unknown {
                signaled = true
                sem.signal()
            }
        }

        func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral, advertisementData: [String: Any], rssi RSSI: NSNumber) {
            discovered.insert(peripheral.identifier)
        }
    }

    private static func probeIOKitBluetoothControllers() -> [String] {
        var found: [String] = []
        let classNames = [
            "IOBluetoothHCIController",
            "AppleBluetoothHostController",
            "IOBluetoothHostController",
            "Opd2515Bluetooth"
        ]
        for cls in classNames {
            var iter: io_iterator_t = 0
            if IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(cls), &iter) == KERN_SUCCESS {
                defer { IOObjectRelease(iter) }
                while true {
                    let svc = IOIteratorNext(iter)
                    if svc == 0 { break }
                    var nameBuf = [CChar](repeating: 0, count: 128)
                    IORegistryEntryGetName(svc, &nameBuf)
                    found.append("\(cls):\(String(cString: nameBuf))")
                    IOObjectRelease(svc)
                }
            }
        }
        return found
    }

    private static func runBluetoothProbe() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let hwControllers = probeIOKitBluetoothControllers()
        let auth = CBManager.authorization

        // CRITICAL: Never instantiate CBCentralManager unless authorization is ALREADY .allowedAlways!
        // Instantiating it when .notDetermined triggers an interactive macOS TCC popup.
        guard auth == .allowedAlways else {
            let authStr: String
            switch auth {
            case .notDetermined: authStr = "notDetermined"
            case .denied: authStr = "denied"
            case .restricted: authStr = "restricted"
            default: authStr = "other"
            }
            let hwNote = hwControllers.isEmpty ? "no IOKit BT controller matched" : "IOKit controllers=[\(hwControllers.joined(separator: ", "))]"
            return BenchmarkItemResult(
                id: "network.bluetooth_probe",
                name: "Bluetooth Controller & BLE Scan",
                category: .network,
                status: .skip,
                score: 0,
                metrics: [
                    "tcc_authorization": .text(authStr),
                    "iokit_controller_count": .number(Double(hwControllers.count))
                ],
                checksum: "",
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "BLE active scan skipped (TCC=\(authStr), avoiding interactive popup); \(hwNote)"
            )
        }

        let q = DispatchQueue(label: "org.unixnu.opdmark.bt")
        let delegate = BTProbeDelegate()
        let mgr = CBCentralManager(delegate: delegate, queue: q, options: [CBCentralManagerOptionShowPowerAlertKey: false])

        // 3.0s hard timeout for controller state
        let waitRes = delegate.sem.wait(timeout: .now() + 3.0)
        if waitRes == .timedOut || delegate.state != .poweredOn {
            mgr.stopScan()
            return BenchmarkItemResult(
                id: "network.bluetooth_probe",
                name: "Bluetooth Controller & BLE Scan",
                category: .network,
                status: .skip,
                score: 0,
                metrics: [
                    "bt_state": .number(Double(delegate.state.rawValue)),
                    "iokit_controller_count": .number(Double(hwControllers.count))
                ],
                checksum: "",
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Bluetooth not powered on or timed out (state=\(delegate.state.rawValue))"
            )
        }

        // Brief 1.2s read-only BLE passive scan
        Thread.sleep(forTimeInterval: 1.2)
        mgr.stopScan()
        let seenCount = delegate.discovered.count

        return BenchmarkItemResult(
            id: "network.bluetooth_probe",
            name: "Bluetooth Controller & BLE Scan",
            category: .network,
            status: .pass,
            score: 1000.0,
            metrics: [
                "powered_on": .bool(true),
                "ble_advertisers_seen": .number(Double(seenCount)),
                "iokit_controller_count": .number(Double(hwControllers.count))
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: "BLE poweredOn, read-only 1.2s scan saw \(seenCount) advertisers (0 peripherals required)"
        )
    }
}
