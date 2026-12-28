import Foundation

// MARK: - Helpers

private func cStringFromTuple<T>(_ tuple: T) -> String {
    var copy = tuple
    return withUnsafePointer(to: &copy) { ptr in
        ptr.withMemoryRebound(to: CChar.self, capacity: MemoryLayout<T>.size) { cstr in
            String(cString: cstr)
        }
    }
}

private func splitAnnexB(_ data: Data) -> (sps: Data?, pps: Data?, nals: [Data]) {
    var sps: Data?
    var pps: Data?
    var nals: [Data] = []
    let count = data.count
    guard count >= 4 else { return (nil, nil, []) }

    data.withUnsafeBytes { raw in
        guard let bytes = raw.bindMemory(to: UInt8.self).baseAddress else { return }
        var i = 0
        var nalStart = -1

        func flush(_ end: Int) {
            guard nalStart >= 0, end > nalStart else { return }
            let slice = Data(bytes: bytes + nalStart, count: end - nalStart)
            let nalType = slice[0] & 0x1F
            if nalType == 7 {
                sps = slice
            } else if nalType == 8 {
                pps = slice
            } else if nalType == 1 || nalType == 5 {
                nals.append(slice)
            }
        }

        while i + 3 < count {
            if bytes[i] == 0 && bytes[i + 1] == 0 {
                if bytes[i + 2] == 1 {
                    flush(i)
                    i += 3
                    nalStart = i
                    continue
                }
                if i + 4 < count && bytes[i + 2] == 0 && bytes[i + 3] == 1 {
                    flush(i)
                    i += 4
                    nalStart = i
                    continue
                }
            }
            i += 1
        }
        flush(count)
    }
    return (sps, pps, nals)
}

private func writeCString<T>(_ str: String, into tuple: inout T) {
    let capacity = MemoryLayout<T>.size
    withUnsafeMutablePointer(to: &tuple) { ptr in
        ptr.withMemoryRebound(to: CChar.self, capacity: capacity) { cstr in
            cstr.initialize(repeating: 0, count: capacity)
            let utf8 = Array(str.utf8)
            let count = min(utf8.count, max(0, capacity - 1))
            for i in 0..<count {
                cstr[i] = CChar(bitPattern: utf8[i])
            }
        }
    }
}

// MARK: - AppPaths

enum AppPaths {
    static var appSupportDir: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/FreeSpotCam", isDirectory: true)
    }

    static var configFileURL: URL {
        appSupportDir.appendingPathComponent("config.json")
    }

    static var cloudAuthFileURL: URL {
        appSupportDir.appendingPathComponent("cloud_auth.json")
    }
}

// MARK: - Cloud Account Models

struct CloudCameraInfo {
    var sn: String
    var uid: String
    var cid: String
    var cname: String
    var ptEnable: Bool
    var alive: Bool
}

struct CloudAuthInfo {
    var baseURL: String
    var email: String
    var password: String
    var uid: String
    var cid: String
    var isConfigured: Bool
}

struct CloudLoginError: LocalizedError {
    let message: String
    var errorDescription: String? { message }
}

// MARK: - AppConfig

struct AppConfig {
    var uid: String
    var sn: String
    var channel: Int
    var ip: String?
    var port: Int?
    var mode: Int?
    var raw: FscConfig

    static func hasUserConfig() -> Bool {
        return FileManager.default.isReadableFile(atPath: AppPaths.configFileURL.path)
    }

    static func load() -> AppConfig {
        var rawCfg = FscConfig()
        fsc_config_init_defaults(&rawCfg)

        let fm = FileManager.default
        let appSupportURL = AppPaths.configFileURL
        let bundleURL = Bundle.main.resourceURL?.appendingPathComponent("config.json")
        for url in [appSupportURL, bundleURL].compactMap({ $0 }) {
            if fm.isReadableFile(atPath: url.path) {
                fsc_load_config_file(url.path, &rawCfg)
                break
            }
        }

        let ipStr = cStringFromTuple(rawCfg.ip)
        rawCfg.mode = 0
        return AppConfig(
            uid: cStringFromTuple(rawCfg.uid),
            sn: cStringFromTuple(rawCfg.sn),
            channel: Int(rawCfg.channel),
            ip: ipStr.isEmpty ? nil : ipStr,
            port: rawCfg.port > 0 ? Int(rawCfg.port) : 49000,
            mode: 0,
            raw: rawCfg
        )
    }

    @discardableResult
    static func save(_ cfg: AppConfig) -> Bool {
        var rawCfg = FscConfig()
        fsc_config_init_defaults(&rawCfg)
        writeCString(cfg.uid, into: &rawCfg.uid)
        writeCString(cfg.sn, into: &rawCfg.sn)
        rawCfg.channel = Int32(cfg.channel)
        writeCString(cfg.ip ?? "", into: &rawCfg.ip)
        rawCfg.port = Int32(cfg.port ?? 49000)
        rawCfg.mode = 0
        return fsc_save_config_file(AppPaths.configFileURL.path, &rawCfg) != 0
    }
}

// MARK: - SpotCamCloudAccount

enum SpotCamCloudAccount {
    static func loadSavedAuth(fallbackUID: String) -> CloudAuthInfo {
        var auth = FscCloudAuth()
        let fm = FileManager.default
        let appSupport = AppPaths.cloudAuthFileURL
        let cwdAuth = URL(fileURLWithPath: fm.currentDirectoryPath)
            .appendingPathComponent("cloud_auth.json")
        var loadedPath: String?
        for candidate in [appSupport, cwdAuth] {
            if fm.isReadableFile(atPath: candidate.path) {
                loadedPath = candidate.path
                break
            }
        }
        fsc_load_cloud_auth_file(loadedPath, fallbackUID, &auth)
        let base = cStringFromTuple(auth.base_url)
        return CloudAuthInfo(
            baseURL: base.isEmpty ? "https://www.myspotcam.com" : base,
            email: cStringFromTuple(auth.email),
            password: cStringFromTuple(auth.password),
            uid: cStringFromTuple(auth.uid),
            cid: cStringFromTuple(auth.cid),
            isConfigured: auth.enabled != 0
        )
    }

    static func loginAndList(
        baseURL: String,
        email: String,
        password: String,
        completion: @escaping (Result<[CloudCameraInfo], Error>) -> Void
    ) {
        DispatchQueue.global(qos: .userInitiated).async {
            let maxCams = 64
            var cams = [FscCameraInfo](repeating: FscCameraInfo(), count: maxCams)
            var count: Int32 = 0
            var errBuf = [CChar](repeating: 0, count: 512)

            let ok = fsc_cloud_login_and_list(
                baseURL,
                email,
                password,
                &cams,
                Int32(maxCams),
                &count,
                &errBuf,
                errBuf.count
            )

            DispatchQueue.main.async {
                if ok != 0 {
                    var list: [CloudCameraInfo] = []
                    list.reserveCapacity(Int(max(0, count)))
                    for i in 0..<Int(max(0, count)) {
                        let c = cams[i]
                        list.append(CloudCameraInfo(
                            sn: cStringFromTuple(c.sn),
                            uid: cStringFromTuple(c.uid),
                            cid: cStringFromTuple(c.cid),
                            cname: cStringFromTuple(c.cname),
                            ptEnable: c.pt_enable != 0,
                            alive: c.alive != 0
                        ))
                    }
                    completion(.success(list))
                } else {
                    let msg = String(cString: errBuf)
                    completion(.failure(CloudLoginError(message: msg.isEmpty ? "Login failed" : msg)))
                }
            }
        }
    }

    @discardableResult
    static func saveAuth(_ auth: CloudAuthInfo) -> Bool {
        var raw = FscCloudAuth()
        writeCString(auth.baseURL, into: &raw.base_url)
        writeCString(auth.email, into: &raw.email)
        writeCString(auth.password, into: &raw.password)
        writeCString(auth.uid, into: &raw.uid)
        writeCString(auth.cid, into: &raw.cid)
        raw.enabled = (!auth.email.isEmpty && !auth.password.isEmpty) ? 1 : 0
        return fsc_save_cloud_auth_file(AppPaths.cloudAuthFileURL.path, &raw) != 0
    }

    @discardableResult
    static func clearAuth() -> Bool {
        let fm = FileManager.default
        let url = AppPaths.cloudAuthFileURL
        guard fm.fileExists(atPath: url.path) else { return true }
        do {
            try fm.removeItem(at: url)
            return true
        } catch {
            return false
        }
    }

    static func runLoginListTest() -> Int32 {
        let cfg = AppConfig.load()
        let saved = loadSavedAuth(fallbackUID: cfg.uid)
        guard saved.isConfigured else {
            print("{\"ok\":false,\"error\":\"cloud_auth_missing\"}")
            return 1
        }
        let maxCams = 64
        var cams = [FscCameraInfo](repeating: FscCameraInfo(), count: maxCams)
        var count: Int32 = 0
        var errBuf = [CChar](repeating: 0, count: 512)
        let ok = fsc_cloud_login_and_list(
            saved.baseURL,
            saved.email,
            saved.password,
            &cams,
            Int32(maxCams),
            &count,
            &errBuf,
            errBuf.count
        )
        if ok == 0 {
            let errStr = String(cString: errBuf)
            let payload: [String: Any] = ["ok": false, "error": errStr]
            if let data = try? JSONSerialization.data(withJSONObject: payload, options: [.sortedKeys]),
               let text = String(data: data, encoding: .utf8) {
                print(text)
            }
            return 1
        }
        var arr: [[String: Any]] = []
        for i in 0..<Int(max(0, count)) {
            let c = cams[i]
            arr.append([
                "sn": cStringFromTuple(c.sn),
                "uid": cStringFromTuple(c.uid),
                "cid": cStringFromTuple(c.cid),
                "cname": cStringFromTuple(c.cname),
                "pt_enable": c.pt_enable != 0,
                "alive": c.alive != 0,
            ])
        }
        let payload: [String: Any] = ["ok": true, "count": arr.count, "cameras": arr]
        if let data = try? JSONSerialization.data(withJSONObject: payload, options: [.prettyPrinted, .sortedKeys]),
           let text = String(data: data, encoding: .utf8) {
            print(text)
        }
        return 0
    }
}

// MARK: - OwspClient (Core Bridge)

enum ConnectionState: Equatable {
    case idle
    case discovering
    case connecting(host: String, port: Int)
    case connected(host: String, port: Int, mode: Int)
    case error(message: String)
}

final class OwspClient {
    var onStatusChange: ((ConnectionState) -> Void)?
    var onVideoFrame: ((_ sps: Data?, _ pps: Data?, _ nals: [Data], _ timestampMs: UInt32, _ isKeyframe: Bool) -> Void)?
    var onAudioFrame: ((_ g711ALaw: Data, _ timestampMs: UInt32) -> Void)?

    private var handle: OpaquePointer?
    private let config: AppConfig

    var mode: Int {
        guard let h = handle else { return config.mode ?? 0 }
        return Int(fsc_owsp_get_mode(h))
    }

    init(config: AppConfig) {
        self.config = config
        var rawCfg = config.raw
        var cbs = FscOwspCallbacks()
        cbs.user_data = Unmanaged.passUnretained(self).toOpaque()
        cbs.on_status = { userData, status, hostPtr, port, mode, msgPtr in
            guard let userData = userData else { return }
            let client = Unmanaged<OwspClient>.fromOpaque(userData).takeUnretainedValue()
            let host = hostPtr.map { String(cString: $0) } ?? ""
            let msg = msgPtr.map { String(cString: $0) } ?? ""
            let state: ConnectionState
            switch status {
            case FSC_STATUS_IDLE:
                state = .idle
            case FSC_STATUS_DISCOVERING:
                state = .discovering
            case FSC_STATUS_CONNECTING:
                state = .connecting(host: host, port: Int(port))
            case FSC_STATUS_CONNECTED:
                state = .connected(host: host, port: Int(port), mode: Int(mode))
            default:
                state = .error(message: msg.isEmpty ? "Connection error" : msg)
            }
            client.onStatusChange?(state)
        }
        cbs.on_video_frame = { userData, dataPtr, len, ts, isKey in
            guard let userData = userData, let dataPtr = dataPtr, len > 0 else { return }
            let client = Unmanaged<OwspClient>.fromOpaque(userData).takeUnretainedValue()
            let annexB = Data(bytes: dataPtr, count: len)
            let parsed = splitAnnexB(annexB)
            guard !parsed.nals.isEmpty else { return }
            client.onVideoFrame?(parsed.sps, parsed.pps, parsed.nals, ts, isKey != 0)
        }
        cbs.on_audio_frame = { userData, dataPtr, len, ts in
            guard let userData = userData, let dataPtr = dataPtr, len > 0 else { return }
            let client = Unmanaged<OwspClient>.fromOpaque(userData).takeUnretainedValue()
            let audio = Data(bytes: dataPtr, count: len)
            client.onAudioFrame?(audio, ts)
        }
        self.handle = fsc_owsp_create(&rawCfg, &cbs)
    }

    deinit {
        if let h = handle {
            fsc_owsp_destroy(h)
            handle = nil
        }
    }

    func start() {
        if let h = handle { fsc_owsp_start(h) }
    }

    func stop() {
        if let h = handle { fsc_owsp_stop(h) }
    }

    func switchMode(_ newMode: Int) {
        if let h = handle { fsc_owsp_switch_mode(h, Int32(newMode)) }
    }

    func reconnect() {
        if let h = handle { fsc_owsp_reconnect(h) }
    }
}

// MARK: - SpotCamCloudPTZ (Core Bridge)

final class SpotCamCloudPTZ {
    var onToast: ((_ message: String, _ ok: Bool) -> Void)?
    var onPresets: ((_ preset1: String?, _ preset2: String?) -> Void)?

    private var handle: OpaquePointer?
    private let sn: String
    private var auth = FscCloudAuth()

    var isConfigured: Bool {
        return handle != nil && fsc_ptz_is_enabled(handle) != 0
    }

    init(sn: String, fallbackUID: String) {
        self.sn = sn
        let fm = FileManager.default
        let appSupport = AppPaths.cloudAuthFileURL
        let cwdAuth = URL(fileURLWithPath: fm.currentDirectoryPath)
            .appendingPathComponent("cloud_auth.json")
        for candidate in [appSupport, cwdAuth] {
            if fm.isReadableFile(atPath: candidate.path) {
                fsc_load_cloud_auth_file(candidate.path, fallbackUID, &auth)
                break
            }
        }

        var cbs = FscPtzCallbacks()
        cbs.user_data = Unmanaged.passUnretained(self).toOpaque()
        cbs.on_toast = { userData, msgPtr, ok in
            guard let userData = userData, let msgPtr = msgPtr else { return }
            let ptz = Unmanaged<SpotCamCloudPTZ>.fromOpaque(userData).takeUnretainedValue()
            let msg = String(cString: msgPtr)
            DispatchQueue.main.async {
                ptz.onToast?(msg, ok != 0)
            }
        }
        cbs.on_presets = { userData, p1Ptr, p2Ptr in
            guard let userData = userData else { return }
            let ptz = Unmanaged<SpotCamCloudPTZ>.fromOpaque(userData).takeUnretainedValue()
            let p1 = p1Ptr.map { String(cString: $0) }
            let p2 = p2Ptr.map { String(cString: $0) }
            DispatchQueue.main.async {
                ptz.onPresets?(p1, p2)
            }
        }
        self.handle = fsc_ptz_create(&auth, sn, &cbs)
    }

    deinit {
        if let h = handle {
            fsc_ptz_destroy(h)
            handle = nil
        }
    }

    func start() {
        if let h = handle { fsc_ptz_start(h) }
    }

    func stop() {
        if let h = handle { fsc_ptz_stop(h) }
    }

    func move(cmd: String, angle: Int, label: String) {
        if let h = handle { fsc_ptz_move(h, cmd, Int32(angle), label) }
    }

    func stopAndClear() {
        if let h = handle { fsc_ptz_stop_and_clear(h) }
    }

    func goPreset(index: Int) {
        if let h = handle { fsc_ptz_go_preset(h, Int32(index)) }
    }

    func runSelfTest() -> Int32 {
        return fsc_ptz_self_test(&auth, sn)
    }
}

// MARK: - AppUpdater (GitHub Releases)

struct AppUpdateInfo {
    var available: Bool
    var currentVersion: String
    var latestVersion: String
    var assetName: String
    var downloadURL: String
    var htmlURL: String
    var releaseNotes: String
    var error: String
}

final class AppUpdater {
    static let macAssetName = "FreeSpotCam-macos-arm64.zip"

    static var currentVersion: String {
        String(cString: fsc_app_version())
    }

    static var githubRepo: String {
        String(cString: fsc_github_repo())
    }

    static func check() -> AppUpdateInfo {
        var raw = FscUpdateInfo()
        _ = fsc_update_check(nil, nil, macAssetName, &raw)
        return AppUpdateInfo(
            available: raw.available != 0,
            currentVersion: cStringFromTuple(raw.current_version),
            latestVersion: cStringFromTuple(raw.latest_version),
            assetName: cStringFromTuple(raw.asset_name),
            downloadURL: cStringFromTuple(raw.download_url),
            htmlURL: cStringFromTuple(raw.html_url),
            releaseNotes: cStringFromTuple(raw.release_notes),
            error: cStringFromTuple(raw.error)
        )
    }

    static func runCheckJSON() -> Int32 {
        let info = check()
        let dict: [String: Any] = [
            "available": info.available,
            "current_version": info.currentVersion,
            "latest_version": info.latestVersion,
            "asset_name": info.assetName,
            "download_url": info.downloadURL,
            "html_url": info.htmlURL,
            "release_notes": info.releaseNotes,
            "error": info.error,
        ]
        if let data = try? JSONSerialization.data(withJSONObject: dict, options: [.prettyPrinted, .sortedKeys]),
           let text = String(data: data, encoding: .utf8) {
            print(text)
            fflush(stdout)
        }
        return info.error.isEmpty ? 0 : 1
    }

    private final class ProgressBox {
        let handler: (UInt64, UInt64) -> Void
        init(_ handler: @escaping (UInt64, UInt64) -> Void) { self.handler = handler }
    }

    static func downloadAndInstall(
        info: AppUpdateInfo,
        onProgress: @escaping (Int) -> Void,
        onFailure: @escaping (String) -> Void
    ) -> Bool {
        let bundlePath = Bundle.main.bundlePath
        guard bundlePath.hasSuffix(".app") else {
            onFailure("無法取得目前 .app 路徑")
            return false
        }
        let pid = ProcessInfo.processInfo.processIdentifier
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("freespotcam_update_\(pid)", isDirectory: true)
        let fm = FileManager.default
        try? fm.removeItem(at: tmpDir)
        do {
            try fm.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        } catch {
            onFailure("無法建立暫存目錄：\(error.localizedDescription)")
            return false
        }

        let zipURL = tmpDir.appendingPathComponent("update.zip")
        let box = ProgressBox { done, total in
            if total > 0 {
                let pct = min(100, Int((Double(done) / Double(total)) * 100.0))
                onProgress(pct)
            }
        }
        let userData = Unmanaged.passRetained(box).toOpaque()
        var errBuf = [CChar](repeating: 0, count: 256)
        let ok = fsc_update_download(
            info.downloadURL,
            zipURL.path,
            { ud, done, total in
                guard let ud = ud else { return }
                let b = Unmanaged<ProgressBox>.fromOpaque(ud).takeUnretainedValue()
                b.handler(done, total)
            },
            userData,
            &errBuf,
            errBuf.count
        )
        Unmanaged<ProgressBox>.fromOpaque(userData).release()

        guard ok != 0 else {
            let msg = String(cString: errBuf)
            try? fm.removeItem(at: tmpDir)
            onFailure(msg.isEmpty ? "下載失敗" : msg)
            return false
        }

        let extractDir = tmpDir.appendingPathComponent("extracted", isDirectory: true)
        try? fm.createDirectory(at: extractDir, withIntermediateDirectories: true)

        let ditto = Process()
        ditto.executableURL = URL(fileURLWithPath: "/usr/bin/ditto")
        ditto.arguments = ["-x", "-k", zipURL.path, extractDir.path]
        do {
            try ditto.run()
            ditto.waitUntilExit()
        } catch {
            try? fm.removeItem(at: tmpDir)
            onFailure("解壓失敗：\(error.localizedDescription)")
            return false
        }
        guard ditto.terminationStatus == 0 else {
            try? fm.removeItem(at: tmpDir)
            onFailure("解壓失敗（exit \(ditto.terminationStatus)）")
            return false
        }

        let newApp = extractDir.appendingPathComponent("FreeSpotCam.app", isDirectory: true)
        let newExec = newApp.appendingPathComponent("Contents/MacOS/FreeSpotCam")
        guard fm.fileExists(atPath: newExec.path) else {
            try? fm.removeItem(at: tmpDir)
            onFailure("更新檔內容不完整（找不到 FreeSpotCam.app）")
            return false
        }

        // Remove quarantine flag if present
        let xattr = Process()
        xattr.executableURL = URL(fileURLWithPath: "/usr/bin/xattr")
        xattr.arguments = ["-dr", "com.apple.quarantine", newApp.path]
        try? xattr.run()
        xattr.waitUntilExit()

        let script = """
        #!/bin/sh
        PID="$1"
        NEW_APP="$2"
        CUR_APP="$3"
        TMP_DIR="$4"
        while kill -0 "$PID" 2>/dev/null; do
          sleep 0.2
        done
        rm -rf "${CUR_APP}.bak"
        mv "$CUR_APP" "${CUR_APP}.bak" && mv "$NEW_APP" "$CUR_APP" && rm -rf "${CUR_APP}.bak" || {
          if [ ! -e "$CUR_APP" ] && [ -e "${CUR_APP}.bak" ]; then
            mv "${CUR_APP}.bak" "$CUR_APP"
          fi
        }
        rm -rf "$TMP_DIR"
        open -n "$CUR_APP"
        """
        let scriptURL = tmpDir.appendingPathComponent("apply_update.sh")
        do {
            try script.write(to: scriptURL, atomically: true, encoding: .utf8)
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptURL.path)
        } catch {
            try? fm.removeItem(at: tmpDir)
            onFailure("無法建立更新腳本：\(error.localizedDescription)")
            return false
        }

        let helper = Process()
        helper.executableURL = URL(fileURLWithPath: "/bin/sh")
        helper.arguments = [scriptURL.path, "\(pid)", newApp.path, bundlePath, tmpDir.path]
        do {
            try helper.run()
            return true
        } catch {
            try? fm.removeItem(at: tmpDir)
            onFailure("無法啟動更新程式：\(error.localizedDescription)")
            return false
        }
    }
}

// MARK: - QrCodeHelper & PhoneSetupPortal (Unified QR Login)

import AppKit

enum QrCodeHelper {
    static func makeImage(for text: String, modulePx: Int = 6) -> NSImage? {
        var modules = [UInt8](repeating: 0, count: 29 * 29)
        var size: Int32 = 0
        let ok = modules.withUnsafeMutableBufferPointer { buf in
            fsc_qr_encode(text, buf.baseAddress, buf.count, &size)
        }
        guard ok != 0, size > 0 else { return nil }
        let s = Int(size)
        let quiet = 4
        let totalModules = s + quiet * 2
        let px = max(2, modulePx)
        let imgPx = totalModules * px

        guard let rep = NSBitmapImageRep(
            bitmapDataPlanes: nil,
            pixelsWide: imgPx,
            pixelsHigh: imgPx,
            bitsPerSample: 8,
            samplesPerPixel: 4,
            hasAlpha: true,
            isPlanar: false,
            colorSpaceName: .deviceRGB,
            bytesPerRow: imgPx * 4,
            bitsPerPixel: 32
        ), let dst = rep.bitmapData else {
            return nil
        }

        // Fill white background
        memset(dst, 255, imgPx * imgPx * 4)

        // Paint dark modules
        for my in 0..<s {
            for mx in 0..<s {
                guard modules[my * s + mx] != 0 else { continue }
                let x0 = (quiet + mx) * px
                let y0 = (quiet + my) * px
                for dy in 0..<px {
                    let row = (y0 + dy) * imgPx * 4
                    for dx in 0..<px {
                        let off = row + (x0 + dx) * 4
                        dst[off + 0] = 0
                        dst[off + 1] = 0
                        dst[off + 2] = 0
                        dst[off + 3] = 255
                    }
                }
            }
        }

        let img = NSImage(size: NSSize(width: imgPx, height: imgPx))
        img.addRepresentation(rep)
        return img
    }
}

final class PhoneSetupPortal {
    private var handle: OpaquePointer?
    var onReload: ((Bool, AppConfig, String) -> Void)?
    var onStateChanged: ((Bool, String) -> Void)?

    init(basePort: Int32 = 8099) {
        let userData = Unmanaged.passUnretained(self).toOpaque()
        var cbs = FscSetupCallbacks()
        cbs.user_data = userData
        cbs.on_reload = { ud, cfgChanged, newCfgPtr, _, toastPtr in
            guard let ud = ud, let newCfgPtr = newCfgPtr else { return }
            let portal = Unmanaged<PhoneSetupPortal>.fromOpaque(ud).takeUnretainedValue()
            let raw = newCfgPtr.pointee
            let ipStr = cStringFromTuple(raw.ip)
            let cfg = AppConfig(
                uid: cStringFromTuple(raw.uid),
                sn: cStringFromTuple(raw.sn),
                channel: Int(raw.channel),
                ip: ipStr.isEmpty ? nil : ipStr,
                port: raw.port > 0 ? Int(raw.port) : 49000,
                mode: 0,
                raw: raw
            )
            let toast = toastPtr.map { String(cString: $0) } ?? ""
            DispatchQueue.main.async {
                portal.onReload?(cfgChanged != 0, cfg, toast)
            }
        }
        cbs.on_state_changed = { ud, isRun, urlPtr in
            guard let ud = ud else { return }
            let portal = Unmanaged<PhoneSetupPortal>.fromOpaque(ud).takeUnretainedValue()
            let url = urlPtr.map { String(cString: $0) } ?? ""
            DispatchQueue.main.async {
                portal.onStateChanged?(isRun != 0, url)
            }
        }
        handle = fsc_setup_create(basePort, AppPaths.configFileURL.path, AppPaths.cloudAuthFileURL.path, &cbs)
    }

    deinit {
        if let h = handle {
            fsc_setup_destroy(h)
            handle = nil
        }
    }

    func updateSnapshot(config: AppConfig, ptzEnabled: Bool) {
        guard let h = handle else { return }
        var cfg = config.raw
        var auth = FscCloudAuth()
        let authPath = FileManager.default.isReadableFile(atPath: AppPaths.cloudAuthFileURL.path)
            ? AppPaths.cloudAuthFileURL.path : nil
        fsc_load_cloud_auth_file(authPath, config.uid, &auth)
        fsc_setup_update_snapshot(h, &cfg, &auth, ptzEnabled ? 1 : 0)
    }

    @discardableResult
    func start() -> Bool {
        guard let h = handle else { return false }
        return fsc_setup_start(h) != 0
    }

    func stop() {
        if let h = handle { fsc_setup_stop(h) }
    }

    var isRunning: Bool {
        guard let h = handle else { return false }
        return fsc_setup_is_running(h) != 0
    }

    var url: String {
        guard let h = handle else { return "" }
        var buf = [CChar](repeating: 0, count: 256)
        _ = fsc_setup_get_url(h, &buf, buf.count)
        return String(cString: buf)
    }
}
