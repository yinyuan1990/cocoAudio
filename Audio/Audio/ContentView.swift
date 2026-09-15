import SwiftUI

// 方案A（iOS 风）配色
private let bgColor = Color(red: 0.949, green: 0.949, blue: 0.969)
private let green = Color(red: 0.204, green: 0.780, blue: 0.349)
private let red = Color(red: 1.0, green: 0.231, blue: 0.188)
private let blue = Color(red: 0.0, green: 0.478, blue: 1.0)
private let keyFill = Color(white: 0.47, opacity: 0.12)
private let ink = Color(red: 0.11, green: 0.11, blue: 0.12)
private let sub = Color(red: 0.557, green: 0.557, blue: 0.576)

struct ContentView: View {
    @StateObject private var ws = WSClient.shared
    @StateObject private var controller = CallController()
    @State private var deviceId = ""
    @State private var showSettings = false
    @State private var showWifi = false

    private var inCall: Bool { ws.callState == .calling || ws.callState == .inCall }
    private var online: Bool { if let p = ws.deviceOnline { return p.id == deviceId && p.online }; return false }
    /// 板子（不是手机）的网络状态：只认当前输入的这台设备、且在线时才显示
    private var signal: WSClient.DeviceSignal? { if online, let s = ws.deviceSignal, s.id == deviceId { return s }; return nil }

    var body: some View {
        ZStack {
            bgColor.ignoresSafeArea()
            if inCall {
                InCallView(deviceId: deviceId, connected: ws.callState == .inCall, netText: signal?.text,
                           onMute: { controller.setMuted($0) },
                           onSpeaker: { controller.setSpeaker($0) },
                           onEnd: { ws.endCall() })
            } else {
                DialerView(deviceId: $deviceId, online: online, signal: signal,
                           onCall: { if deviceId.count >= 6 { ws.ensureConnected(); ws.callDevice(deviceId) } },
                           onSettings: { if deviceId.count >= 6 { showSettings = true } },
                           onWifi: { if deviceId.count >= 6 { ws.requestWifiScan(deviceId); showWifi = true } })
            }
            // App 新版本提示（服务器连接时下发）。通话中不打断，挂断后再弹；强制更新的框盖住整个界面、关不掉，只能去更新
            if let u = ws.appUpdate, !inCall {
                UpdateOverlay(update: u, onLater: { ws.dismissUpdate() })
                    .transition(.opacity).zIndex(10)
            }
        }
        .onChange(of: deviceId) { _ in if deviceId.count >= 6 { ws.ensureConnected(); ws.checkDeviceStatus(deviceId) } }
        .onChange(of: ws.callState) { state in
            if state == .inCall { controller.startAudio() }
            else if case .ended = state { controller.stopAudio() }
            else if state == .idle { controller.stopAudio() }
        }
        .sheet(isPresented: $showSettings) { SettingsView(deviceId: deviceId, signal: signal) }
        .sheet(isPresented: $showWifi) { WifiView(deviceId: deviceId) }
    }
}

/// 新版本弹层。强制：半透明遮罩盖住全屏、点遮罩无效、没有"稍后"，只有"去更新"（打开后台填的 App Store / TestFlight / 企业签链接）。
/// 非强制：多一个"稍后"，本次运行不再提示。
private struct UpdateOverlay: View {
    let update: WSClient.AppUpdate
    let onLater: () -> Void
    @Environment(\.openURL) private var openURL

    var body: some View {
        ZStack {
            Color.black.opacity(0.45).ignoresSafeArea()
                .onTapGesture { if !update.force { onLater() } }
            VStack(spacing: 14) {
                Image(systemName: update.force ? "exclamationmark.arrow.triangle.2.circlepath" : "arrow.down.circle.fill")
                    .font(.system(size: 40)).foregroundColor(update.force ? red : blue)
                Text(update.force ? "需要更新才能继续使用" : "发现新版本")
                    .font(.system(size: 19, weight: .bold)).foregroundColor(ink)
                Text("最新版本 \(update.versionName)，当前 \(WSClient.versionName)（\(WSClient.buildNumber)）")
                    .font(.system(size: 13)).foregroundColor(sub)
                if !update.notes.isEmpty {
                    Text(update.notes).font(.system(size: 14)).foregroundColor(ink)
                        .multilineTextAlignment(.leading).frame(maxWidth: .infinity, alignment: .leading)
                }
                if update.force {
                    Text("此版本为强制更新，更新完成前无法使用旧版。").font(.system(size: 13)).foregroundColor(red)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
                Button {
                    if let u = URL(string: update.url) { openURL(u) }
                } label: {
                    Text("去更新").font(.system(size: 16, weight: .semibold)).foregroundColor(.white)
                        .frame(maxWidth: .infinity).frame(height: 46)
                        .background(blue).clipShape(RoundedRectangle(cornerRadius: 12))
                }
                .disabled(URL(string: update.url) == nil)
                .padding(.top, 4)
                if update.url.isEmpty {
                    Text("后台还没填更新链接，请联系管理员").font(.system(size: 12)).foregroundColor(red)
                }
                if !update.force {
                    Button("稍后") { onLater() }.font(.system(size: 15)).foregroundColor(sub)
                }
            }
            .padding(24)
            .background(Color.white).clipShape(RoundedRectangle(cornerRadius: 18))
            .padding(.horizontal, 32)
        }
    }
}

private struct WifiView: View {
    let deviceId: String
    @ObservedObject var ws = WSClient.shared
    @Environment(\.dismiss) private var dismiss
    @State private var selected: String? = nil
    @State private var pwd = ""

    var body: some View {
        NavigationView {
            List {
                if ws.wifiList.isEmpty {
                    HStack { ProgressView(); Text("正在扫描设备周边 WiFi…").foregroundColor(.secondary) }
                }
                ForEach(ws.wifiList.indices, id: \.self) { i in
                    let item = ws.wifiList[i]
                    let ssid = item["ssid"] as? String ?? ""
                    Button {
                        selected = ssid
                    } label: {
                        HStack {
                            Image(systemName: "wifi").foregroundColor(.secondary)
                            Text(ssid).foregroundColor(.primary)
                            Spacer()
                            Text("\((item["rssi"] as? NSNumber)?.intValue ?? 0) dBm").font(.caption).foregroundColor(.secondary)
                            if selected == ssid { Image(systemName: "checkmark").foregroundColor(.accentColor) }
                        }
                    }
                }
                if let s = selected {
                    Section("连接至 \(s)") {
                        SecureField("WiFi 密码", text: $pwd)
                        Button("发送并测试") {
                            ws.sendWifiConfig(deviceId, s, pwd)
                            dismiss()
                        }
                    }
                }
            }
            .navigationTitle("选择 WiFi")
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("完成") { dismiss() } } }
        }
        .onDisappear { ws.clearWifi() }
    }
}

private struct DialerView: View {
    @Binding var deviceId: String
    let online: Bool
    let signal: WSClient.DeviceSignal?
    let onCall: () -> Void
    let onSettings: () -> Void
    let onWifi: () -> Void

    private let keys: [[(String, String)]] = [
        [("1", ""), ("2", "ABC"), ("3", "DEF")],
        [("4", "GHI"), ("5", "JKL"), ("6", "MNO")],
        [("7", "PQRS"), ("8", "TUV"), ("9", "WXYZ")],
        [("*", ""), ("0", "+"), ("#", "")]
    ]

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                circleButton("gearshape") { onSettings() }
                Spacer()
                presencePill
                Spacer()
                circleButton("wifi") { onWifi() }
            }
            .padding(.horizontal, 20).padding(.top, 12)

            Text("心声").font(.system(size: 22, weight: .bold)).foregroundColor(blue).padding(.top, 8)
            // 在线时这一行显示板子正在用的网络：Wi-Fi · 路由器名 / 4G · 运营商
            Text(signal?.text.map { "设备网络：\($0)" } ?? "远程语音对讲").font(.system(size: 12)).foregroundColor(sub)

            Text(deviceId.isEmpty ? "输入设备 ID" : deviceId)
                .font(.system(size: deviceId.isEmpty ? 22 : 40, weight: .semibold))
                .foregroundColor(deviceId.isEmpty ? sub : ink)
                .padding(.vertical, 22)

            ForEach(0..<keys.count, id: \.self) { r in
                HStack(spacing: 26) {
                    ForEach(0..<keys[r].count, id: \.self) { c in
                        dialKey(keys[r][c].0, keys[r][c].1)
                    }
                }.padding(.vertical, 8)
            }

            Spacer()

            ZStack {
                Button(action: onCall) {
                    ZStack { Circle().fill(green).frame(width: 74, height: 74)
                        Image(systemName: "phone.fill").font(.system(size: 30)).foregroundColor(.white) }
                }
                HStack {
                    Spacer()
                    Button { if !deviceId.isEmpty { deviceId.removeLast() } } label: {
                        Image(systemName: "delete.left").font(.system(size: 24)).foregroundColor(ink)
                    }
                    .padding(.trailing, 44)
                }
            }
            .frame(maxWidth: .infinity)
            .padding(.bottom, 40)
        }
    }

    /// 画出来的 4 格信号条
    private func signalBars(level: Int, color: Color) -> some View {
        HStack(alignment: .bottom, spacing: 2) {
            ForEach(1...4, id: \.self) { i in
                RoundedRectangle(cornerRadius: 1)
                    .fill(i <= level ? color : color.opacity(0.25))
                    .frame(width: 3, height: CGFloat(4 + i * 3))
            }
        }
    }

    private var presencePill: some View {
        let c = online ? green : red
        return HStack(spacing: 8) {
            Circle().fill(c).frame(width: 8, height: 8)
            Text(online ? "设备在线" : "不在线").font(.system(size: 13, weight: .semibold)).foregroundColor(c)
            if online, let s = signal {
                signalBars(level: s.bars, color: c).padding(.leading, 2)
                // 药丸里只放网络类型（Wi-Fi / 4G），名称放在标题下面那一行；老固件没类型就显示 dBm
                Text(s.typeLabel ?? "\(s.rssi)dBm").font(.system(size: 11)).foregroundColor(c.opacity(0.8))
                // 电池（v27 固件 + 板子焊了检测电阻才有）：图标 + 百分比，充电中闪电，低电量红字
                if let bt = s.batteryText {
                    Text(bt).font(.system(size: 11)).foregroundColor(s.batteryLow ? red : c.opacity(0.8)).padding(.leading, 2)
                }
            }
        }
        .padding(.horizontal, 14).padding(.vertical, 8)
        .background(c.opacity(0.12)).clipShape(Capsule())
    }

    private func dialKey(_ d: String, _ l: String) -> some View {
        Button { if deviceId.count < 10 { deviceId += d } } label: {
            ZStack {
                Circle().fill(keyFill).frame(width: 74, height: 74)
                VStack(spacing: 2) {
                    Text(d).font(.system(size: 30)).foregroundColor(ink)
                    if !l.isEmpty { Text(l).font(.system(size: 9, weight: .semibold)).foregroundColor(sub) }
                }
            }
        }
    }

    private func circleButton(_ symbol: String, _ action: @escaping () -> Void) -> some View {
        Button(action: action) {
            ZStack { Circle().fill(Color.white).frame(width: 42, height: 42)
                Image(systemName: symbol).font(.system(size: 18)).foregroundColor(blue) }
        }
    }
}

private struct InCallView: View {
    let deviceId: String
    let connected: Bool
    let netText: String?
    let onMute: (Bool) -> Void
    let onSpeaker: (Bool) -> Void
    let onEnd: () -> Void
    @State private var mic = false     // true = 已静音
    @State private var spk = true      // true = 免提(外放)，iOS 会话已 defaultToSpeaker
    @State private var micVolume: Double = 80
    @State private var speakerVolume: Double = 50

    var body: some View {
        ZStack {
            Color(white: 0.11).ignoresSafeArea()
            VStack {
                Spacer().frame(height: 96)
                Text(deviceId).font(.system(size: 34, weight: .medium)).foregroundColor(.white)
                Text(connected ? "通话中" : "正在呼叫…").font(.system(size: 16)).foregroundColor(Color(white: 0.9, opacity: 0.6)).padding(.top, 10)
                if let n = netText {
                    // 板子这一通走的网络（Wi-Fi · 路由器名 / 4G · 运营商）
                    Text("设备网络：\(n)").font(.system(size: 13)).foregroundColor(Color(white: 0.9, opacity: 0.5)).padding(.top, 6)
                }
                Spacer()

                // 通话中直接调设备两路音量：咪头（对方听到我们的）/ 喇叭（设备外放）
                VStack(spacing: 6) {
                    volumeRow("🎙 设备咪头音量", $micVolume) { WSClient.shared.sendVolume(deviceId, Int(micVolume)) }
                    volumeRow("🔊 设备喇叭音量", $speakerVolume) { WSClient.shared.sendSpeakerVolume(deviceId, Int(speakerVolume)) }
                }
                .padding(.horizontal, 36)
                Spacer().frame(height: 26)

                HStack(spacing: 34) {
                    ctrl("mic.slash.fill", mic ? "已静音" : "静音", mic) { mic.toggle(); onMute(mic) }
                    ctrl("speaker.wave.2.fill", spk ? "免提" : "听筒", spk) { spk.toggle(); onSpeaker(spk) }
                }
                Spacer().frame(height: 30)
                Button(action: onEnd) {
                    ZStack { Circle().fill(red).frame(width: 74, height: 74)
                        Image(systemName: "phone.down.fill").font(.system(size: 28)).foregroundColor(.white) }
                }
                Spacer().frame(height: 46)
            }
        }
    }

    /// 深色底上的音量滑块，松手时才发送指令
    private func volumeRow(_ label: String, _ value: Binding<Double>, onFinished: @escaping () -> Void) -> some View {
        VStack(spacing: 2) {
            HStack {
                Text(label).font(.system(size: 13)).foregroundColor(Color(white: 0.9, opacity: 0.85))
                Spacer()
                Text("\(Int(value.wrappedValue))%").font(.system(size: 13, weight: .semibold)).foregroundColor(.white)
            }
            Slider(value: value, in: 0...100, step: 5) { editing in if !editing { onFinished() } }
                .tint(blue)
        }
    }

    private func ctrl(_ symbol: String, _ label: String, _ active: Bool, _ action: @escaping () -> Void) -> some View {
        VStack(spacing: 8) {
            Button(action: action) {
                ZStack {
                    Circle().fill(active ? Color.white : Color.white.opacity(0.2)).frame(width: 64, height: 64)
                    Image(systemName: symbol).font(.system(size: 24)).foregroundColor(active ? ink : .white)
                }
            }
            Text(label).font(.system(size: 12)).foregroundColor(Color(white: 0.9, opacity: 0.85))
        }
    }
}

private struct SettingsView: View {
    let deviceId: String
    let signal: WSClient.DeviceSignal?
    @Environment(\.dismiss) private var dismiss
    @State private var volume: Double = 80
    @State private var speakerVolume: Double = 50

    var body: some View {
        NavigationView {
            Form {
                Section("设备") {
                    HStack { Text("设备 ID"); Spacer(); Text(deviceId).foregroundColor(.secondary) }
                    // 方便客户核对装的是哪一版：版本名（Build 号）；Build 号就是后台"最新版本号"要填的那个数
                    HStack { Text("App 版本"); Spacer(); Text("\(WSClient.versionName)（\(WSClient.buildNumber)）").foregroundColor(.secondary) }
                    // 板子当前网络：类型 · 名称 · 格数（离线 / 老固件没有类型信息时提示不在线）
                    HStack {
                        Text("当前网络"); Spacer()
                        if let s = signal, let t = s.text {
                            Text("\(t)（\(s.bars) 格，\(s.rssi) dBm）").foregroundColor(.secondary).font(.footnote)
                        } else {
                            Text("设备不在线").foregroundColor(.secondary)
                        }
                    }
                    // 电池（板子没接电池 / 没焊检测电阻时固件不报，这里就不显示）
                    if let s = signal, let b = s.battery {
                        HStack {
                            Text("电池"); Spacer()
                            let volt = s.battMv.map { String(format: "%.2f V · ", Double($0) / 1000) } ?? ""
                            Text("\(volt)\(b)%\(s.charging ? "（充电中）" : "")")
                                .foregroundColor(s.batteryLow ? red : .secondary).font(.footnote)
                        }
                    }
                }
                Section("咪头音量  \(Int(volume))%") {
                    Slider(value: $volume, in: 0...100, step: 5) { editing in
                        if !editing { WSClient.shared.sendVolume(deviceId, Int(volume)) }
                    }.tint(blue)
                }
                Section("喇叭音量  \(Int(speakerVolume))%") {
                    Slider(value: $speakerVolume, in: 0...100, step: 5) { editing in
                        if !editing { WSClient.shared.sendSpeakerVolume(deviceId, Int(speakerVolume)) }
                    }.tint(blue)
                }
                // 切 Wi-Fi = 只用 WiFi；切 4G = 4G 优先、没 4G 自动退 WiFi（v24 固件起）。当前在用的那个打勾
                Section("联网方式") {
                    netButton("Wi-Fi", mode: "wifi", active: signal?.net == "wifi")
                    netButton("4G", mode: "4g", active: signal?.net == "4g")
                }
                Section("设备操作") {
                    Button("复位（恢复出厂）", role: .destructive) { WSClient.shared.sendFactoryReset(deviceId) }
                }
            }
            .navigationTitle("设备设置")
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("完成") { dismiss() } } }
        }
    }

    private func netButton(_ label: String, mode: String, active: Bool) -> some View {
        Button { WSClient.shared.sendSwitchNetwork(deviceId, mode) } label: {
            HStack {
                Text(active ? "\(label)（当前）" : "切换 \(label)").foregroundColor(active ? blue : .primary)
                Spacer()
                if active { Image(systemName: "checkmark").foregroundColor(blue) }
            }
        }
    }
}
