import Foundation
import Combine
import UIKit

/// 心声 WebSocket 客户端。收发 JSON 信令与二进制语音。
final class WSClient: NSObject, ObservableObject {
    static let shared = WSClient()
    static let serverURL = "ws://8.162.5.160:40000"

    enum CallState: Equatable { case idle, calling, inCall, ended(String) }

    @Published var connected = false
    @Published var callState: CallState = .idle
    @Published var deviceOnline: (id: String, online: Bool)? = nil
    /// 设备（板子，不是手机）的网络状态，由设备心跳经服务器 device_signal 转发：
    /// rssi 信号 dBm；net "wifi"/"4g"；netName WiFi 名 / 运营商（v25 固件起）；
    /// level 板子按自己网络门槛算好的 1~4 格（0 = 无信号）；netMode "auto"(4G 优先)/"wifi"(App 手动指定只用 WiFi)
    /// battery 电量 0~100（v27 固件 + 板子焊了检测电阻才有，否则 nil 不显示）；battMv 电池电压 mV；charging 板子判断在充电
    struct DeviceSignal: Equatable {
        let id: String; let rssi: Int; let net: String?; let netName: String?; let level: Int?; let netMode: String?
        var battery: Int? = nil; var battMv: Int? = nil; var charging: Bool = false
        /// "🔋85%" / 充电中 "⚡85%"；没电量信息 nil
        var batteryText: String? { guard let b = battery else { return nil }; return (charging ? "⚡" : "🔋") + "\(b)%" }
        var batteryLow: Bool { if let b = battery { return b <= 15 && !charging }; return false }
        /// "Wi-Fi" / "4G"；老固件没有类型信息时 nil
        var typeLabel: String? { net == "wifi" ? "Wi-Fi" : net == "4g" ? "4G" : nil }
        /// "Wi-Fi · 家里路由器" / "4G · 中国移动"
        var text: String? { guard let t = typeLabel else { return nil }; if let n = netName, !n.isEmpty { return "\(t) · \(n)" }; return t }
        /// 信号格数：优先板子给的 level，老固件按 WiFi dBm 估
        var bars: Int { if let l = level { return l }; return rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1 }
    }
    @Published var deviceSignal: DeviceSignal? = nil
    @Published var wifiList: [[String: Any]] = []

    /// 服务器下发的 App 新版本（连接时服务器按我们上报的 version_code = Build 号比对，只在需要更新时才发 app_update；后台改配置也会立刻推）。
    /// force = 本机 Build 号低于后台设的"最低允许版本号"：弹不可关闭的更新框，不更新不能用。iOS 不能 App 内装包，url 是 App Store / TestFlight / 企业签链接。
    struct AppUpdate: Equatable {
        let versionCode: Int; let versionName: String; let url: String; let notes: String; let force: Bool
    }
    @Published var appUpdate: AppUpdate? = nil
    /// 非强制更新点了"稍后"：本次运行不再提示（下次启动重连时服务器会再发）
    func dismissUpdate() { appUpdate = nil }

    /// 本机 Build 号（Xcode 的 CURRENT_PROJECT_VERSION / Info.plist CFBundleVersion），后台"最新版本号"填的就是它
    static var buildNumber: Int { Int(Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "") ?? 0 }
    static var versionName: String { Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?" }

    var onAudioReceived: ((Data) -> Void)?

    private var task: URLSessionWebSocketTask?
    private lazy var session = URLSession(configuration: .default, delegate: self, delegateQueue: .main)
    private var activeDeviceId: String?
    private var pingTimer: Timer?

    var isOnline: Bool { connected }
    var isInCall: Bool { callState == .calling || callState == .inCall }

    func connect() {
        guard let url = URL(string: WSClient.serverURL) else { return }
        task?.cancel()
        task = session.webSocketTask(with: url)
        task?.resume()
        receive()
    }

    func ensureConnected() { if !connected { connect() } }

    private func receive() {
        task?.receive { [weak self] result in
            guard let self else { return }
            switch result {
            case .failure:
                DispatchQueue.main.async { self.connected = false }
            case .success(let message):
                switch message {
                case .data(let data): self.onAudioReceived?(data)
                case .string(let text): self.handleText(text)
                @unknown default: break
                }
                self.receive()
            }
        }
    }

    private func handleText(_ text: String) {
        guard let d = text.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: d) as? [String: Any],
              let type = obj["type"] as? String else { return }
        DispatchQueue.main.async {
            switch type {
            case "device_status": self.deviceOnline = (obj["device_id"] as? String ?? "", obj["online"] as? Bool ?? false)
            case "device_online": self.deviceOnline = (obj["device_id"] as? String ?? "", true)
            case "device_offline": self.deviceOnline = (obj["device_id"] as? String ?? "", false)
            case "device_signal":
                // 服务器用 JSON null 表示"没有"，as? String 对 NSNull 会得到 nil，正好
                let name = (obj["net_name"] as? String).flatMap { $0.isEmpty ? nil : $0 }
                self.deviceSignal = DeviceSignal(id: obj["device_id"] as? String ?? "", rssi: obj["rssi"] as? Int ?? 0,
                                                 net: obj["net"] as? String, netName: name,
                                                 level: obj["level"] as? Int, netMode: obj["net_mode"] as? String,
                                                 battery: obj["battery"] as? Int, battMv: obj["batt_mv"] as? Int,
                                                 charging: obj["charging"] as? Bool ?? false)
            case "app_update":
                // 只认比自己新的（服务器已判过，这里再兜底一次，防止后台填错把同版本也弹出来）
                let code = obj["version_code"] as? Int ?? 0
                if code > WSClient.buildNumber, (obj["update"] as? Bool ?? true) {
                    self.appUpdate = AppUpdate(versionCode: code,
                                               versionName: (obj["version_name"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? "\(code)",
                                               url: obj["url"] as? String ?? "",
                                               notes: obj["notes"] as? String ?? "",
                                               force: obj["force"] as? Bool ?? false)
                }
            case "call_connected": self.callState = .inCall
            case "call_ended": self.callState = .ended("已结束")
            case "call_result":
                if (obj["success"] as? Bool ?? true) == false { self.callState = .ended(obj["error"] as? String ?? "呼叫失败") }
            case "wifi_list":
                self.wifiList = (obj["data"] as? [[String: Any]]) ?? []
            default: break
            }
        }
    }

    private func sendJson(_ dict: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: dict),
              let s = String(data: data, encoding: .utf8) else { return }
        task?.send(.string(s)) { _ in }
    }

    func checkDeviceStatus(_ id: String) { guard !id.isEmpty else { return }; sendJson(["type": "check_device_status", "device_id": id]) }
    /// 发起呼叫；已在呼叫/通话中则忽略（防止连点呼叫键几十毫秒内发出多个 call_request 把刚接通的一通拆掉）
    func callDevice(_ id: String) {
        if isInCall { return }
        activeDeviceId = id; callState = .calling; sendJson(["type": "call_request", "device_id": id])
    }
    func endCall() { activeDeviceId = nil; callState = .idle; sendJson(["type": "call_end"]) }
    func requestWifiScan(_ id: String) { wifiList = []; sendJson(["type": "wifi_scan", "device_id": id]) }
    func clearWifi() { wifiList = [] }
    func sendWifiConfig(_ id: String, _ ssid: String, _ pass: String) { sendJson(["type": "wifi_config", "device_id": id, "ssid": ssid, "password": pass]) }
    func sendVolume(_ id: String, _ v: Int) { sendJson(["type": "set_volume", "device_id": id, "volume": v]) }
    func sendSpeakerVolume(_ id: String, _ v: Int) { sendJson(["type": "set_speaker_volume", "device_id": id, "volume": v]) }
    func sendFactoryReset(_ id: String) { sendJson(["type": "factory_reset", "device_id": id]) }
    func sendSwitchNetwork(_ id: String, _ mode: String) { sendJson(["type": "switch_network", "device_id": id, "mode": mode]) }
    func sendAudio(_ data: Data) { task?.send(.data(data)) { _ in } }

    func disconnect() { task?.cancel(with: .goingAway, reason: nil); task = nil; connected = false }
}

extension WSClient: URLSessionWebSocketDelegate {
    func urlSession(_ session: URLSession, webSocketTask: URLSessionWebSocketTask, didOpenWithProtocol protocol: String?) {
        DispatchQueue.main.async { self.connected = true }
        // 带上平台与版本，服务器日志里可区分 Android / iOS；version_code（Build 号）给服务器判断要不要提示更新
        sendJson(["type": "connect_app", "platform": "ios", "version": WSClient.versionName, "version_code": WSClient.buildNumber,
                  "os": "iOS " + UIDevice.current.systemVersion])
        pingTimer?.invalidate()
        pingTimer = Timer.scheduledTimer(withTimeInterval: 15, repeats: true) { [weak self] _ in self?.sendJson(["type": "ping"]) }
    }
    func urlSession(_ session: URLSession, webSocketTask: URLSessionWebSocketTask, didCloseWith closeCode: URLSessionWebSocketTask.CloseCode, reason: Data?) {
        DispatchQueue.main.async { self.connected = false }
        pingTimer?.invalidate()
    }
}
