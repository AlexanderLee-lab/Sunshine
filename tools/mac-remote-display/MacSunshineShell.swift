import Cocoa
import Darwin
import Security
import WebKit

private let sunshineBundleID = "dev.lizardbyte.app.Sunshine"
private let credentialService = "\(sunshineBundleID).webui"

// Reads the base port straight from sunshine.conf (same rules as
// start-sunshine.py `_base_port`). Spawning python3 here ran on the main
// thread at launch and froze the menu bar while the system was still busy
// right after login.
private func sunshineWebPort() -> UInt16 {
    let defaultBasePort = 47989
    let config = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent(".config/sunshine/sunshine.conf")
    guard let text = try? String(contentsOf: config, encoding: .utf8) else {
        return UInt16(defaultBasePort + 1)
    }
    var basePort = defaultBasePort
    for rawLine in text.split(whereSeparator: \.isNewline) {
        let line = rawLine.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false).first ?? ""
        let parts = line.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
        guard parts.count == 2,
              parts[0].trimmingCharacters(in: .whitespaces) == "port" else { continue }
        let value = parts[1].trimmingCharacters(in: .whitespaces)
        if value.isEmpty { continue }
        if value.count <= 5, value.allSatisfy({ $0.isASCII && $0.isNumber }),
           let port = Int(value), (1029...65514).contains(port) {
            basePort = port
        }
        break
    }
    return UInt16(basePort + 1)
}

private let sunshinePort = sunshineWebPort()
private let sunshineOrigin = URL(string: "https://localhost:\(sunshinePort)")!
private let sunshineURL = URL(string: "/config/", relativeTo: sunshineOrigin)!.absoluteURL
private let pairingURL = URL(string: "/api/pin", relativeTo: sunshineOrigin)!.absoluteURL
private let licenseURL = URL(string: "/api/virtual-input/license", relativeTo: sunshineOrigin)!.absoluteURL
private let licensePanelURL = URL(string: "/troubleshooting#virtualhid-license", relativeTo: sunshineOrigin)!.absoluteURL

struct SunshineCredentials: Codable {
    let username: String
    let password: String
}

final class KeychainStore {
    func load() -> SunshineCredentials? {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: credentialService,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var result: CFTypeRef?
        guard SecItemCopyMatching(query as CFDictionary, &result) == errSecSuccess,
              let data = result as? Data else {
            return nil
        }
        return try? JSONDecoder().decode(SunshineCredentials.self, from: data)
    }

    func save(_ credentials: SunshineCredentials) throws {
        let data = try JSONEncoder().encode(credentials)
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: credentialService,
        ]
        let values: [String: Any] = [kSecValueData as String: data]
        let updateStatus = SecItemUpdate(query as CFDictionary, values as CFDictionary)
        if updateStatus == errSecItemNotFound {
            var item = query
            item[kSecValueData as String] = data
            item[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlock
            let addStatus = SecItemAdd(item as CFDictionary, nil)
            guard addStatus == errSecSuccess else {
                throw NSError(domain: NSOSStatusErrorDomain, code: Int(addStatus))
            }
        } else if updateStatus != errSecSuccess {
            throw NSError(domain: NSOSStatusErrorDomain, code: Int(updateStatus))
        }
    }

    func remove() {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: credentialService,
        ]
        SecItemDelete(query as CFDictionary)
    }
}

private struct PairingRequest: Decodable {
    let id: String
    let name: String?
    let address: String?
}

private struct PairingResponse: Decodable {
    let pairings: [PairingRequest]?
}

private struct PairingResult: Decodable {
    let status: Bool
}

private struct VirtualInputLicense: Decodable {
    let state: String

    var menuTitle: String {
        switch state {
        case "licensed": return "授权状态：已激活"
        case "unlicensed": return "授权状态：未激活"
        case "expired": return "授权状态：已过期"
        case "disabled": return "授权状态：已停用"
        case "invalid": return "授权状态：无效"
        default: return "授权状态：不可用"
        }
    }
}

final class SunshineShell: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate, WKNavigationDelegate, URLSessionDelegate, URLSessionTaskDelegate {
    private let keychain = KeychainStore()
    private var credentials: SunshineCredentials?
    private var statusItem: NSStatusItem!
    private var panelWindow: NSWindow?
    private var webView: WKWebView?
    private var statusMenuItem: NSMenuItem!
    private var startMenuItem: NSMenuItem!
    private var stopMenuItem: NSMenuItem!
    private var licenseStatusMenuItem: NSMenuItem!
    private var pairingTimer: Timer?
    private var pairingSession: URLSession?
    private var seenPairingIDs = Set<String>()
    private var singleInstanceFD: Int32 = -1
    private var isRefreshingStatus = false
    private var isPollingPairings = false
    private var currentPairingInterval: TimeInterval = 6.0
    private var fastPairingUntil = Date.distantPast
    private let certLock = NSLock()
    private var cachedPinnedCertData: Data?
    private var cachedCertMtime = timespec()

    func applicationDidFinishLaunching(_ notification: Notification) {
        if !acquireSingleInstanceLock() {
            NSApp.terminate(nil)
            return
        }
        NSApp.setActivationPolicy(.accessory)
        createStatusItem()
        // Login start stays silent: the panel and the credential prompt open
        // only from the menu. Opening the panel at login loaded the WebUI
        // before Sunshine was ready and left a stuck window after every boot.
        credentials = keychain.load()
        refreshStatus()
        pairingSession = URLSession(configuration: .ephemeral, delegate: self, delegateQueue: nil)
        schedulePairingTimer(interval: 6.0)
    }

    private func schedulePairingTimer(interval: TimeInterval) {
        if pairingTimer != nil && currentPairingInterval == interval {
            return
        }
        pairingTimer?.invalidate()
        currentPairingInterval = interval
        pairingTimer = Timer.scheduledTimer(withTimeInterval: interval, repeats: true) { [weak self] _ in
            self?.pollPairings()
        }
        pairingTimer?.tolerance = interval * 0.25
    }

    private func acquireSingleInstanceLock() -> Bool {
        let lockURL = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/RemoteDisplay/SunshineShell.lock")
        let descriptor = open(lockURL.path, O_CREAT | O_RDWR, S_IRUSR | S_IWUSR)
        guard descriptor >= 0 else { return false }
        if flock(descriptor, LOCK_EX | LOCK_NB) != 0 {
            close(descriptor)
            return false
        }
        singleInstanceFD = descriptor
        return true
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        false
    }

    private func createStatusItem() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let imageURL = Bundle.main.url(forResource: "SunshineMenu", withExtension: "png"),
           let image = NSImage(contentsOf: imageURL) {
            image.size = NSSize(width: 17, height: 17)
            statusItem.button?.image = image
        } else {
            statusItem.button?.image = NSImage(systemSymbolName: "sun.max", accessibilityDescription: "Sunshine")
        }
        statusItem.button?.toolTip = "Sunshine"
        statusItem.button?.setAccessibilityLabel("Sunshine")
        statusItem.menu = makeStatusMenu()
    }

    private func makeStatusMenu() -> NSMenu {
        let menu = NSMenu()
        menu.delegate = self
        menu.autoenablesItems = false
        menu.addItem(menuItem("打开控制面板", action: #selector(openPanelFromMenu), key: "o"))
        statusMenuItem = menuItem("状态读取中…")
        menu.addItem(statusMenuItem)
        menu.addItem(.separator())
        startMenuItem = menuItem("启动或重启 Sunshine", action: #selector(restartSunshine), key: "r")
        stopMenuItem = menuItem("停止 Sunshine", action: #selector(stopSunshine))
        stopMenuItem.isEnabled = false
        menu.addItem(startMenuItem)
        menu.addItem(stopMenuItem)
        menu.addItem(.separator())

        let virtualHID = NSMenu()
        virtualHID.autoenablesItems = false
        licenseStatusMenuItem = menuItem("授权状态：读取中…")
        virtualHID.addItem(licenseStatusMenuItem)
        virtualHID.addItem(menuItem("管理授权", action: #selector(openLicensePanel)))
        virtualHID.addItem(linkItem("下载 Virtual HID Broker", "https://github.com/LizardByte/libvirtualhid/releases/latest"))
        let virtualHIDItem = menuItem("Virtual HID Broker")
        virtualHIDItem.submenu = virtualHID
        virtualHIDItem.isEnabled = true
        menu.addItem(virtualHIDItem)

        let donate = NSMenu()
        donate.addItem(linkItem("GitHub Sponsors", "https://github.com/sponsors/LizardByte"))
        donate.addItem(linkItem("Patreon", "https://www.patreon.com/LizardByte"))
        donate.addItem(linkItem("PayPal", "https://www.paypal.com/paypalme/ReenigneArcher"))
        let donateItem = menuItem("捐赠")
        donateItem.submenu = donate
        donateItem.isEnabled = true
        menu.addItem(donateItem)

        menu.addItem(.separator())
        menu.addItem(menuItem("重新设置 WebUI 凭据", action: #selector(resetCredentials)))
        menu.addItem(menuItem("退出控制壳", action: #selector(quit), key: "q"))
        return menu
    }

    private func menuItem(_ title: String, action: Selector? = nil, key: String = "") -> NSMenuItem {
        let item = NSMenuItem(title: title, action: action, keyEquivalent: key)
        item.target = self
        item.isEnabled = action != nil
        return item
    }

    private func linkItem(_ title: String, _ address: String) -> NSMenuItem {
        let item = menuItem(title, action: #selector(openExternalLink(_:)))
        item.representedObject = URL(string: address)
        return item
    }

    @objc private func openExternalLink(_ item: NSMenuItem) {
        if let url = item.representedObject as? URL {
            NSWorkspace.shared.open(url)
        }
    }

    func menuWillOpen(_ menu: NSMenu) {
        refreshStatus()
        refreshLicenseStatus()
        pollPairings()
    }

    private func collectCredentials() {
        let alert = NSAlert()
        alert.messageText = "连接 Sunshine 控制面板"
        alert.informativeText = "首次输入一次 Sunshine WebUI 用户名和密码，之后由系统钥匙串自动登录。"
        alert.alertStyle = .informational

        let stack = NSStackView()
        stack.orientation = .vertical
        stack.spacing = 8
        stack.alignment = .leading
        let username = NSTextField(string: "")
        username.placeholderString = "用户名"
        username.frame.size = NSSize(width: 280, height: 24)
        let password = NSSecureTextField(string: "")
        password.placeholderString = "密码"
        password.frame.size = NSSize(width: 280, height: 24)
        stack.addArrangedSubview(username)
        stack.addArrangedSubview(password)
        stack.frame = NSRect(x: 0, y: 0, width: 280, height: 56)
        alert.accessoryView = stack
        alert.addButton(withTitle: "保存并打开")
        alert.addButton(withTitle: "稍后设置")

        guard alert.runModal() == .alertFirstButtonReturn else { return }
        let user = username.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !user.isEmpty, !password.stringValue.isEmpty else {
            collectCredentials()
            return
        }
        let saved = SunshineCredentials(username: user, password: password.stringValue)
        do {
            try keychain.save(saved)
            credentials = saved
            openPanel()
        } catch {
            showError("无法保存 Sunshine 凭据", error.localizedDescription)
        }
    }

    @objc private func openPanelFromMenu() {
        if credentials == nil {
            collectCredentials()
        } else {
            openPanel()
        }
    }

    @objc private func openLicensePanel() {
        if credentials == nil {
            collectCredentials()
        } else {
            openPanel(at: licensePanelURL)
        }
    }

    private func openPanel(at url: URL = sunshineURL) {
        guard let credentials else { return }
        if panelWindow == nil {
            let configuration = WKWebViewConfiguration()
            let view = WKWebView(frame: .zero, configuration: configuration)
            view.navigationDelegate = self
            webView = view

            let window = NSWindow(
                contentRect: NSRect(x: 0, y: 0, width: 1240, height: 820),
                styleMask: [.titled, .closable, .miniaturizable, .resizable],
                backing: .buffered,
                defer: false
            )
            window.title = "Sunshine 控制面板"
            window.contentView = view
            window.delegate = self
            window.center()
            panelWindow = window
        }
        panelWindow?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        panelTargetURL = url
        panelRetryCount = 0
        webView?.load(URLRequest(url: url))
        fastPairingUntil = Date().addingTimeInterval(30.0)
        schedulePairingTimer(interval: 2.0)
        pollPairings()
        _ = credentials
    }

    func windowWillClose(_ notification: Notification) {
        if Date() >= fastPairingUntil {
            schedulePairingTimer(interval: 6.0)
        }
    }

    private var panelTargetURL: URL = sunshineURL
    private var panelRetryCount = 0

    // Sunshine may still be starting when the panel opens; retry instead of
    // leaving an empty window behind.
    private func retryPanelLoad() {
        guard panelWindow?.isVisible == true, panelRetryCount < 15 else { return }
        panelRetryCount += 1
        DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
            guard let self, self.panelWindow?.isVisible == true else { return }
            self.webView?.load(URLRequest(url: self.panelTargetURL))
        }
    }

    func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        retryPanelLoad()
    }

    func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        retryPanelLoad()
    }

    func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
        panelRetryCount = 0
    }

    func webView(_ webView: WKWebView, decidePolicyFor navigationAction: WKNavigationAction,
                 decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
        guard let url = navigationAction.request.url,
              ["localhost", "127.0.0.1", "::1"].contains(url.host ?? ""),
              url.scheme == "https" else {
            decisionHandler(.cancel)
            return
        }
        decisionHandler(.allow)
    }

    func webView(_ webView: WKWebView, didReceive challenge: URLAuthenticationChallenge,
                 completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        complete(challenge: challenge, completionHandler: completionHandler)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask,
                    didReceive challenge: URLAuthenticationChallenge,
                    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        complete(challenge: challenge, completionHandler: completionHandler)
    }

    func urlSession(_ session: URLSession, didReceive challenge: URLAuthenticationChallenge,
                    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        complete(challenge: challenge, completionHandler: completionHandler)
    }

    private func complete(challenge: URLAuthenticationChallenge,
                          completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        if challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodHTTPBasic,
           let credentials,
           challenge.previousFailureCount == 0 {
            completionHandler(.useCredential, URLCredential(user: credentials.username, password: credentials.password, persistence: .forSession))
            return
        }
        if challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust,
           ["localhost", "127.0.0.1", "::1"].contains(challenge.protectionSpace.host),
           let trust = challenge.protectionSpace.serverTrust,
           isPinned(trust) {
            completionHandler(.useCredential, URLCredential(trust: trust))
            return
        }
        completionHandler(.cancelAuthenticationChallenge, nil)
    }

    private func loadPinnedCertificateData() -> Data? {
        let certificateURL = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent(".config/sunshine/credentials/cacert.pem")
        var fileStat = stat()
        guard stat(certificateURL.path, &fileStat) == 0 else {
            certLock.lock()
            cachedPinnedCertData = nil
            cachedCertMtime = timespec()
            certLock.unlock()
            return nil
        }

        certLock.lock()
        if let cached = cachedPinnedCertData,
           fileStat.st_mtimespec.tv_sec == cachedCertMtime.tv_sec,
           fileStat.st_mtimespec.tv_nsec == cachedCertMtime.tv_nsec {
            certLock.unlock()
            return cached
        }
        certLock.unlock()

        guard let pem = try? String(contentsOf: certificateURL, encoding: .utf8),
              let body = pem.components(separatedBy: "-----BEGIN CERTIFICATE-----").dropFirst().first?
                .components(separatedBy: "-----END CERTIFICATE-----").first,
              let data = Data(base64Encoded: body.filter { !$0.isWhitespace }),
              let pinned = SecCertificateCreateWithData(nil, data as CFData) else {
            return nil
        }
        let pinnedData = SecCertificateCopyData(pinned) as Data
        certLock.lock()
        cachedPinnedCertData = pinnedData
        cachedCertMtime = fileStat.st_mtimespec
        certLock.unlock()
        return pinnedData
    }

    private func isPinned(_ trust: SecTrust) -> Bool {
        guard let pinnedData = loadPinnedCertificateData() else {
            return false
        }
        let chain = SecTrustCopyCertificateChain(trust) as? [SecCertificate] ?? []
        return chain.contains { SecCertificateCopyData($0) as Data == pinnedData }
    }

    @objc private func restartSunshine() {
        runServiceCommand(["kickstart", "-k"], failure: "无法启动 Sunshine")
    }

    @objc private func stopSunshine() {
        runServiceCommand(["kill", "SIGTERM"], failure: "无法停止 Sunshine")
    }

    private func runServiceCommand(_ arguments: [String], failure: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        process.arguments = arguments + ["gui/\(getuid())/local.remotedisplay.sunshine"]
        process.terminationHandler = { [weak self] process in
            let failed = process.terminationStatus != 0
            DispatchQueue.main.async {
                if failed {
                    self?.showError(failure, "launchd 无法执行此操作。")
                }
                self?.refreshStatus()
            }
        }
        do {
            try process.run()
        } catch {
            showError(failure, error.localizedDescription)
        }
    }

    @objc private func resetCredentials() {
        keychain.remove()
        credentials = nil
        panelWindow?.close()
        panelWindow = nil
        collectCredentials()
    }

    private func isSunshineListening(port: UInt16, timeoutMs: Int32 = 250) -> Bool {
        let fd = socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else { return false }
        defer { close(fd) }

        let flags = fcntl(fd, F_GETFL, 0)
        guard flags >= 0, fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 else { return false }

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")

        let connectResult = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        if connectResult == 0 {
            return true
        }
        guard errno == EINPROGRESS else { return false }

        var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
        guard Darwin.poll(&pfd, 1, timeoutMs) > 0, (pfd.revents & Int16(POLLOUT)) != 0 else {
            return false
        }
        var socketError: Int32 = 0
        var errorLength = socklen_t(MemoryLayout<Int32>.size)
        return getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorLength) == 0 && socketError == 0
    }

    private func refreshStatus() {
        guard !isRefreshingStatus else { return }
        isRefreshingStatus = true
        let port = sunshinePort
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let running = self?.isSunshineListening(port: port) ?? false
            DispatchQueue.main.async {
                guard let self else { return }
                self.isRefreshingStatus = false
                self.statusMenuItem?.title = running ? "Sunshine 正在运行" : "Sunshine 未运行"
                self.startMenuItem?.title = running ? "重启 Sunshine" : "启动 Sunshine"
                self.stopMenuItem?.isEnabled = running
            }
        }
    }

    private func refreshLicenseStatus() {
        guard credentials != nil, let pairingSession else {
            licenseStatusMenuItem.title = "授权状态：不可用"
            return
        }
        pairingSession.dataTask(with: licenseURL) { [weak self] data, _, _ in
            let license = data.flatMap { try? JSONDecoder().decode(VirtualInputLicense.self, from: $0) }
            DispatchQueue.main.async {
                self?.licenseStatusMenuItem.title = license?.menuTitle ?? "授权状态：不可用"
            }
        }.resume()
    }

    private func pollPairings() {
        guard credentials != nil, let pairingSession, !isPollingPairings else { return }
        isPollingPairings = true
        pairingSession.dataTask(with: URLRequest(url: pairingURL)) { [weak self] data, _, _ in
            DispatchQueue.main.async {
                guard let self else { return }
                self.isPollingPairings = false
                if let data,
                   let response = try? JSONDecoder().decode(PairingResponse.self, from: data) {
                    let pending = response.pairings ?? []
                    self.seenPairingIDs.formIntersection(pending.map(\.id))
                    let newRequests = pending.filter { self.seenPairingIDs.insert($0.id).inserted }
                    if !pending.isEmpty {
                        self.fastPairingUntil = Date().addingTimeInterval(30.0)
                    }
                    for request in newRequests {
                        self.showPairingPrompt(request)
                    }
                }
                let wantFast = self.panelWindow?.isVisible == true || Date() < self.fastPairingUntil
                self.schedulePairingTimer(interval: wantFast ? 2.0 : 6.0)
            }
        }.resume()
    }

    private func showPairingPrompt(_ request: PairingRequest) {
        let alert = NSAlert()
        alert.messageText = "新的 Moonlight 配对请求"
        let device = request.name ?? request.address ?? "未知设备"
        alert.informativeText = "设备：\(device)\n输入 Moonlight 显示的 4 位 PIN。"
        alert.alertStyle = .informational

        let stack = NSStackView()
        stack.orientation = .vertical
        stack.spacing = 8
        stack.alignment = .leading
        let pin = NSTextField(string: "")
        pin.placeholderString = "4 位 PIN"
        pin.frame.size = NSSize(width: 280, height: 24)
        let name = NSTextField(string: request.name ?? "")
        name.placeholderString = "设备名称（可选）"
        name.frame.size = NSSize(width: 280, height: 24)
        stack.addArrangedSubview(pin)
        stack.addArrangedSubview(name)
        stack.frame = NSRect(x: 0, y: 0, width: 280, height: 56)
        alert.accessoryView = stack
        alert.addButton(withTitle: "完成配对")
        alert.addButton(withTitle: "忽略")

        guard alert.runModal() == .alertFirstButtonReturn else { return }
        let enteredPIN = pin.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard enteredPIN.range(of: "^\\d{4}$", options: .regularExpression) != nil else {
            showError("配对未提交", "PIN 必须是 4 位数字。")
            return
        }
        submitPairing(requestID: request.id, pin: enteredPIN, name: name.stringValue)
    }

    private func submitPairing(requestID: String, pin: String, name: String) {
        guard let pairingSession else { return }
        var request = URLRequest(url: pairingURL)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONSerialization.data(withJSONObject: [
            "pairing_id": requestID,
            "pin": pin,
            "name": name,
        ])
        pairingSession.dataTask(with: request) { [weak self] data, _, _ in
            let success = data.flatMap { try? JSONDecoder().decode(PairingResult.self, from: $0).status } ?? false
            guard !success else { return }
            DispatchQueue.main.async {
                self?.showError("配对失败", "Sunshine 没有接受这次 PIN，请确认 Moonlight 显示的数字后重试。")
            }
        }.resume()
    }

    private func showError(_ title: String, _ message: String) {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = message
        alert.alertStyle = .warning
        alert.runModal()
    }

    @objc private func quit() {
        pairingTimer?.invalidate()
        pairingSession?.invalidateAndCancel()
        NSApp.terminate(nil)
    }
}

let application = NSApplication.shared
let delegate = SunshineShell()
application.delegate = delegate
application.run()
