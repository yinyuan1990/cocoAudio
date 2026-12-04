# 心声 · AI 对接文档

本文件面向两类读者：
1. **AI/开发者**：快速理解整个系统，便于继续开发或接入。
2. **AI 语音接入**：把一个 AI 语音机器人（ASR+LLM+TTS）作为"通话端"接进来，实现"打电话给 AI / AI 应答设备来电"。

---

## 一、系统是什么

心声是一套 **基于 WebSocket 的实时语音对讲系统**：

```
心声 App(安卓/iOS)  ⇄  云服务器(转发)  ⇄  硬件设备(ESP32) / AI 语音端
        主叫/管理端         47.112.149.119:40000        被叫/终端
```

- App 与设备**不直接通信**，全部经服务器按 6 位设备 ID 转发。
- 一条 WebSocket 里同时跑两种数据：**JSON 文本信令** 与 **二进制语音帧**。
- 语音编码：**IMA-ADPCM，8kHz/单声道/16bit**，每帧 60ms、251 字节。

联调服务器（已部署，Docker，开机自启）：`ws://47.112.149.119:40000`
管理后台：`http://47.112.149.119:40000/`（账号 `admin` / 密码 `xinsheng2026`）

---

## 二、仓库结构

```
cocoAudio/
├── server/           转发服务器 + 管理API + 会话日志 (Node + ws)
│   ├── server.js
│   ├── Dockerfile
│   └── package.json
├── admin/            管理后台 (Vue3 + Element Plus + vite)
│   └── src/{api,stores,router,layouts,views}
├── android/          Android 客户端 (Kotlin + Compose)，包名 com.coco.audio
│   └── app/src/main/java/com/coco/audio/{audio,net,service}
├── Audio/            iOS 客户端 (SwiftUI)
│   └── Audio/{AdpcmCodec,WSClient,AudioEngine,CallController,ContentView}.swift
├── docs/             硬件对接文档.html / 方案A界面 / 系统讲解图 / 图标
├── hardware/         板子固件 v28.9（源码 + 升级包）、烧录脚本、调试工具 —— 详见第九章
├── 硬件对接文档.html  (docs 同款，给硬件客户)
└── AI对接文档.md      本文件
```

---

## 三、通信协议（完整）

### 3.1 App ↔ 服务器（文本 JSON）

App → 服务器：
| type | 字段 | 说明 |
|---|---|---|
| `connect_app` | — | 上线自报身份 |
| `ping` | — | 心跳（每 15s） |
| `check_device_status` | `device_id` | 查设备是否在线 |
| `call_request` | `device_id` | 发起呼叫 |
| `call_end` | — | 挂断 |
| `wifi_scan` | `device_id` | 让设备扫描 WiFi |
| `wifi_config` | `device_id,ssid,password` | 下发 WiFi 配置 |
| `set_volume` | `device_id,volume`(40/60/80/100) | 麦克风音量 |
| `factory_reset` | `device_id` | 恢复出厂 |
| `switch_network` | `device_id,mode`(wifi/4g) | 切换联网 |
| `pairing_gpio` | `device_id,level`(0/1) | 配对按键 |

服务器 → App：
| type | 字段 | 说明 |
|---|---|---|
| `device_status`/`device_online`/`device_offline` | `device_id,online` | 在线状态 |
| `call_connected` | — | 已接通，App 开始推流 |
| `call_ended` | — | 结束 |
| `call_result` | `success,error` | 呼叫失败原因 |
| `wifi_list` | `data:[{ssid,rssi}]` | 扫描结果 |
| `wifi_test_result` | `success` | 配网结果 |

### 3.2 设备 ↔ 服务器（文本 JSON）

设备（ESP32 或 AI 端）需实现：
| 方向 | 报文 | 说明 |
|---|---|---|
| 设备→服务器 | `{"type":"connect_device","device_id":"123456"}` | 上线注册 |
| 设备→服务器 | `{"type":"ping"}` | 心跳保活 |
| 服务器→设备 | `{"type":"incoming_call"}` | 有 App 呼叫本机 |
| 设备→服务器 | `{"type":"call_accept"}` | 接听（服务器随即通知 App `call_connected`） |
| 服务器→设备 | `{"type":"call_ended"}` | 通话结束 |
| 服务器→设备 | `wifi_scan/wifi_config/set_volume/...` | 管理指令（relay 模式透传） |

### 3.3 语音（二进制帧）

- 每个 WebSocket 二进制消息 = 1 个 **251 字节** IMA-ADPCM 包。
- 包结构：

| 偏移 | 长度 | 内容 |
|---|---|---|
| 0–3 | 4 | 魔数 `"ADPC"` = `41 44 50 43` |
| 4 | 1 | 版本 `0x01` |
| 5–6 | 2 | 采样数 480（小端：`E0 01`） |
| 7–8 | 2 | 首个 PCM 采样（int16 小端，预测器初值） |
| 9 | 1 | 步长索引初值 (0–88) |
| 10 | 1 | 保留 `0x00` |
| 11–250 | 240 | 4-bit ADPCM 数据（479 采样，低 nibble 在前） |

- PCM：8000Hz / 单声道 / 16bit LE，480 采样 = 960 字节 = 60ms。
- 参考实现：`android/.../audio/AdpcmCodec.kt`、`Audio/Audio/AdpcmCodec.swift`、`server` 无需编解码（纯转发）。

---

## 四、把 AI 语音机器人接入（作为一个"设备端"）

目标：App 呼叫某个设备 ID，由 AI 接听并对话（AI 听到用户语音 → ASR → LLM → TTS → 回传语音）。

### 4.1 接入流程

1. 用 WebSocket 连接 `ws://47.112.149.119:40000`。
2. 发送注册：`{"type":"connect_device","device_id":"900001"}`（选一个 AI 专属 ID）。
3. 收到 `{"type":"incoming_call"}` → 回 `{"type":"call_accept"}`。
4. 持续接收二进制帧：每 251 字节 → ADPCM 解码为 8kHz PCM → 送 ASR。
5. LLM 生成回复 → TTS 合成 8kHz 单声道 PCM → 按 480 采样/帧 ADPCM 编码 → 逐帧二进制发回。
6. 结束：收到/发送 `call_ended`。
7. 服务器需处于 **relay 模式**（管理后台或 `POST /api/mode {"mode":"relay"}` 切换）。

### 4.2 Node.js 参考骨架（AI 端）

```js
const WebSocket = require('ws');
const ws = new WebSocket('ws://47.112.149.119:40000');
const AI_ID = '900001';

ws.on('open', () => {
  ws.send(JSON.stringify({ type: 'connect_device', device_id: AI_ID }));
  setInterval(() => ws.readyState === 1 && ws.send(JSON.stringify({ type: 'ping' })), 15000);
});

ws.on('message', (data, isBinary) => {
  if (isBinary) {
    // data 为 251 字节 ADPCM 包 -> 解码 8kHz PCM -> 送 ASR（流式）
    const pcm = adpcmDecode(data);   // 见 AdpcmCodec 的解码逻辑
    asr.feed(pcm);
    return;
  }
  const msg = JSON.parse(data.toString());
  if (msg.type === 'incoming_call') ws.send(JSON.stringify({ type: 'call_accept' }));
  if (msg.type === 'call_ended') asr.reset();
});

// TTS 产出 8kHz/mono/16bit PCM 后，按 480 采样一帧编码发送：
function speak(pcm16le /* Buffer, 8kHz */) {
  for (let off = 0; off + 960 <= pcm16le.length; off += 960) {
    const frame = pcm16le.subarray(off, off + 960);
    ws.send(adpcmEncode(frame));   // 返回 251 字节包；编码器需保持帧间步长索引连续
  }
}
```

> ADPCM 编解码可直接移植仓库里的 `AdpcmCodec`（Kotlin/Swift 版逻辑完全一致，标准 IMA/DVI 4-bit，步长索引跨帧连续、通话开始复位为 0）。

### 4.3 反向：让 App 端接 AI（可选）

App 无需改动。只要 AI 以某个 `device_id` 注册在线，App 输入该 ID 呼叫即可与 AI 通话。

---

## 五、各部分如何运行

### 服务器
```bash
cd server && npm install
MODE=relay PORT=40000 node server.js       # 或用 Docker，见 server/README.md
```

### 管理后台
```bash
cd admin && npm install && npm run dev      # 本地 http://localhost:3000（已代理到线上服务器）
# 或 npm run build 后由服务器托管：http://47.112.149.119:40000/
```

### Android
用 Android Studio 打开 `android/`，Sync 后运行。服务器地址在 `net/WsClient.kt` 的 `SERVER_URL`。

### iOS
用 Xcode 打开 `Audio/Audio.xcodeproj`，真机运行（需麦克风权限，已配）。服务器地址在 `WSClient.swift` 的 `serverURL`。

---

## 六、测试方法（重要）

服务器有两种模式：

- **echo（回环自测，默认）**：`check_device_status` 恒返回在线；呼叫任意 6 位 ID 立即接通，语音**原样回传**。用来单独验证一端（App/AI/设备）的音频通道——对着说话能听到自己 = 通。
  > 这解释了"随便输 6 位 ID 都显示在线"——是 echo 模式的预期行为，不是 bug。
- **relay（中转对讲）**：`check_device_status` 只有设备真的注册了才在线；App 与设备之间转发语音。**接真硬件或 AI 端时用这个。**

切换：管理后台仪表盘一键切换，或 `POST http://47.112.149.119:40000/api/mode {"mode":"relay"}`（需登录 token）。

联调建议：
1. echo 模式：App 单独跑通"呼叫→听到自己"。
2. relay 模式 + 一个设备端（`server` 目录旁的 `fake-device.js` 或真 ESP32 或 AI 端）注册同一 ID。
3. App 呼叫该 ID → 双向通话。
4. 出问题看管理后台"会话记录"：每条连接的信令流 + 语音帧数 + **ADPCM 格式校验**（`audioBad>0` 说明对端语音包格式不对）。

---

## 七、管理后台 API（需登录 token，请求头 `x-token`）

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/api/login` | `{user,pass}` → `{ok,token}` |
| GET | `/api/stats` | 概览 + 在线设备 |
| GET | `/api/sessions` | 会话列表 |
| GET | `/api/session?id=` | 会话详情（事件流） |
| GET | `/api/logs` | 实时日志 |
| POST | `/api/mode` | `{mode:"echo"\|"relay"}` |
| POST | `/api/command` | `{device_id,type,...}` 向设备下发指令 |
| POST | `/api/kick` | `{device_id}` 断开设备 |
| WS | `/admin?token=` | 实时推送 hello/log/event |

---

## 八、已知事项 / 注意

- **无回声消除**：App(安卓)未做 AEC；iOS 用 `voiceChat` 模式系统自带 AEC。硬件外放需自行做 AEC 或用听筒，否则啸叫。
- **明文 ws + 固定口令**：仅供内部联调，正式上线需加 HTTPS/WSS 与更强鉴权。
- **4G**：ESP32-A1S 仅 WiFi，`switch_network:4g` 需外挂 4G 模组。
- 服务器为单进程内存态转发，重启后在线状态清空（会话日志已落盘 `/opt/audio/logs`）。

---

## 九、hardware/ 目录说明（板子固件、烧录、调试工具）

2026-12-04 从 `E:\esoft\audio` 整理进仓库。板子是 **ESP32-Audio-Kit V2.2（ES8388 编解码，Arduino 框架，无 PSRAM）**，可外接合宙 **Air780EHV** 4G 模块。

> 服务器已于 2026-12-04 迁到 `47.112.149.119:40000`，旧节点 `8.162.5.160` 停用。本目录里源码和脚本的服务器地址**已全部改成新 IP**，除此之外内容与原件一致。
> **例外：`xinsheng-update-v28.9.zip` 是原样保留的，里面预编译好的固件仍然连旧节点**，直接烧它板子连不上新服务器，要从源码重新编译，见 9.3 和 9.6。

### 9.1 目录一览

```
hardware/
├── xinsheng-update-v28.9.zip        固件升级包原件（预编译固件 + 源码 + 烧录脚本 + 改过的库）；里面的服务器地址是旧节点
├── esp32-dev/                       上面那个升级包里可读的部分，解出来方便直接看和对比
│   ├── sketchbook/xinsheng_device/  固件源码（15 个文件），config.h 的服务器地址已改成新 IP
│   ├── air780ehv/                   4G 模块里跑的程序 main.lua + 下载/接线说明
│   ├── drivers/                     CP210x USB 串口驱动
│   ├── build.cmd upload.cmd flash.cmd monitor.cmd acli.cmd 安装.cmd setup.ps1
│   ├── README.md                    板子使用说明（配网、按键、灯、调参表）——最全的一份
│   └── 升级说明.txt                  v28.9 及之前各版本的改动与测试步骤
├── mock-server/                     电脑上跑的 Node 调试脚本（看板子日志、抓语音、模拟设备、回归测试）
└── tools/
    ├── adpcm-ref.js                 App 端 ADPCM 算法的 JS 参考实现
    └── voice/                       板子语音提示生成器
```

### 9.2 固件版本（先看这个）

| 版本 | 情况 |
|---|---|
| **v28.9** | 仓库里这一版，2026-09-15 20:00 打包，是我方 v28 系列的最后一个升级包。`esp32-dev/` 里的源码取自这个包（已逐文件比对一致），之后只改了 `config.h` 里的服务器地址。 |
| v28（`xinsheng-update-v28.zip`） | v28 系列的第一版（09-15 17:45），当天又迭代了 v28.1 ~ v28.9。v2 ~ v28.8 各版升级包都还在 `E:\esoft\audio`，没放进仓库。 |
| v28.10 ~ v28.12-r9 | 板子后来实际刷过的版本，是对方在我方 v28 版本基础上**自行优化**的，源码和升级包不在我方，仓库里没有。 |

后面这些版本的依据是服务器会话日志里板子注册时上报的 `fw` 字段（日志在服务器 `/opt/audio/logs/sessions-*.jsonl`）：

| 日志日期 | 板子上报的固件 |
|---|---|
| 2026-09-16、09-24、10-25 | v28.9 |
| 2026-10-21、10-23 | v26、v28.4（旧版本短暂出现，原因未查，可能是另一块板子或临时回刷） |
| 2026-10-26 | v28.10 |
| 2026-10-27 | v28.11、v28.11a ~ d、v28.12-linear |
| 2026-10-28 | v28.12 |
| 2026-11-13 | v28.12-r3 |
| 2026-11-17 | v28.12-r4 |
| 2026-11-23 | **v28.12-r9**（最后一次上线记录） |

也就是说：**用仓库里的 v28.9 重新烧板子，会把板子从 v28.12-r9 换回 v28.9**，对方后来做的优化会被覆盖。

### 9.3 怎么给板子烧固件

仓库里的 `esp32-dev/` **不是完整的开发环境**，只有源码、脚本和文档，缺编译器、板卡包和大部分依赖库（共约 6.5GB，放不进 Git）。完整环境在：

- `E:\esoft\audio\esp32-dev\`（已装好，可直接用），或
- `E:\esoft\audio\xinsheng-esp32-dev.exe`（约 800MB 自解压包，给新电脑用：解压到**纯英文、无空格**路径如 `D:\esp32-dev`，双击 `安装.cmd`）。

**让板子连新服务器（现在要用这个流程，需要编译）：**

1. 把 `hardware/xinsheng-update-v28.9.zip` 解压，覆盖到完整环境的 `esp32-dev\` 根目录（带进来改过的三个库和各脚本）。
2. 用仓库里的 `hardware/esp32-dev/sketchbook/xinsheng_device/config.h` 覆盖完整环境里的同名文件；或者直接把那里的 `WS_HOST` 改成 `47.112.149.119`。**这一步不做，编出来的固件还是连旧节点。**
3. 用**数据线**接板子上标 `UART` 的 USB 口，设备管理器里应出现 COM 口（没有就装 `drivers/` 里的 CP210x 驱动）。
4. 双击 `upload.cmd`（或 `upload.cmd COM5` 指定串口），编译 + 烧录，第一次编译要几分钟。
5. 卡在 `Connecting.....`：按住板上 **BOOT**，点一下 **RST**，先松 RST 再松 BOOT。
6. 双击 `monitor.cmd` 看串口日志，开头会打印 `心声 设备端固件 v28.9`，之后应出现“已注册”。

**只烧录、不编译：** 解压升级包后双击 `flash.cmd`，它烧的是 `build\out\` 里预编译好的固件，约 30~60 秒。**注意升级包里预编译的这份连的是旧节点 `8.162.5.160`**，现在烧它没有用；等按上面流程编译过一次，`build\out\` 里就是新地址的固件，再用 `flash.cmd` 给别的板子烧才对。

**改别的参数再烧：** 改 `sketchbook\xinsheng_device\config.h`（所有可调参数都在这一个文件里）→ 双击 `upload.cmd`（编译 + 烧录）或 `build.cmd`（只编译）。

| 脚本 | 作用 |
|---|---|
| `flash.cmd [COMx]` | 烧预编译固件，不编译 |
| `upload.cmd [COMx]` | 编译 + 烧录 |
| `build.cmd` | 只编译，产物在 `build\out\` |
| `monitor.cmd [COMx]` | 串口日志（烧录前要先关掉它，否则占着串口） |
| `acli.cmd` | arduino-cli 入口，如 `acli.cmd board list` 看串口 |
| `安装.cmd` / `setup.ps1` | 新电脑首次使用：装驱动 + 自检 + 试编译 |

编译参数：开发板 `esp32:esp32:esp32`，`PSRAM=disabled`，分区 `huge_app`，烧录速率 921600。注意 `setup.ps1` 里试编译用的还是早期参数（`PSRAM=enabled`、`min_spiffs`），与上面三个脚本不一致，试编译失败不代表环境坏了（此项未实测）。

依赖库共 7 个。升级包自带改过的 3 个：`NimBLE-Arduino`、`ESP32-A2DP`、`WiFiManager`；另外 4 个 `WebSockets`、`ArduinoJson`、`audio-tools`、`audio-driver` 只在完整环境的 `sketchbook\libraries\` 里。

### 9.4 固件源码结构（`esp32-dev/sketchbook/xinsheng_device/`）

| 文件 | 内容 |
|---|---|
| `config.h` | **所有可调参数**：固件版本 `FW_VERSION`、设备号 `DEVICE_ID`、预存 WiFi、服务器 `WS_HOST`/`WS_PORT`、音量增益、蓝牙、4G、电池等 |
| `xinsheng_device.ino` | 主程序：联网、WebSocket 信令、通话状态机、配网、按键与三色灯 |
| `adpcm.h/.cpp` | IMA-ADPCM 编解码（与 App 逐字节一致，见第三章 3.3） |
| `ble_link.h/.cpp` | 蓝牙直连（BLE）传输层，基于 NimBLE（v16 起，v19 起默认关闭） |
| `bt_speaker.h/.cpp` | 蓝牙音箱模式：放歌（A2DP）+ 接电话（HFP）（v19 / v20 起） |
| `cell_link.h/.cpp` | 与 4G 模块的串口链路（v21a 起） |
| `log.h/.cpp` | 分模块日志，并上送服务器供远程查看（v17 起） |
| `voice.h/.cpp`、`voice_prompts.h` | 语音提示“WiFi/4G/蓝牙已连接”（v26 起）；`voice_prompts.h` 是生成的，不要手改 |

板子速查（细节都在 `esp32-dev/README.md`）：

- **设备号** `123456`（App 里输入它呼叫）；蓝牙名 `XS-123456`；配网热点 `XinSheng-123456`，手机连上后打开 `192.168.4.1`，只支持 2.4GHz。
- **两种模式**：对讲 ↔ 蓝牙音箱，板上 **KEY2 长按 5 秒**切换，重启后记住。蓝牙音箱模式下板子不连服务器，App 呼不进来。
- **灯**：红 = 走 WiFi，蓝 = 走 4G，绿 = 蓝牙音箱；常亮 = 在线，半秒一闪 = 正在连，1 秒一闪 = 配网热点，快闪 = 通话中。
- **4G 模块接线**：板子 IO23 → 模块 PIN17，板子 IO18 ← 模块 PIN18，GND 共地，模块单独 USB-C 供电，波特率 921600。模块程序用合宙 LuaTools 下载，步骤见 `esp32-dev/air780ehv/README.md`。
- **改源码的坑**：不要用 PowerShell 的 `Get-Content | Set-Content` 重写源文件，会把无 BOM 的 UTF-8 中文整文件变乱码；用编辑器改。

### 9.5 调试工具（`mock-server/`）

都是电脑上跑的 Node 脚本，先在该目录执行一次 `npm install`。

| 脚本 | 用途 | 用法 |
|---|---|---|
| `devlog.js` | **远程看板子日志、查状态、改设置**（固件 v17+，不用接串口线） | 见下 |
| `analyze-rec.js` | **语音抓包分析**：让服务器录一段通话，下载、解码成 WAV 并给出噪声诊断，输出到 `mock-server/rec/` | `node analyze-rec.js --start 123456 40` 开录 40 秒，通话后 `node analyze-rec.js 123456` |
| `fake-device.js` | **模拟一块板子**：注册设备号、自动接听、语音原样回传。没有真板子时联调 App 用 | `node fake-device.js 900001` |
| `test-app.js` | 模拟 App 把协议完整走一遍并逐项断言（配合 echo 模式） | `node test-app.js` |
| `test-busy.js` | 回归：通话中第二个人呼叫应收到 busy | `node test-busy.js` |
| `test-reconnect.js` | 回归：设备重连后旧连接关闭，不应被误判下线 | `node test-reconnect.js` |
| `test-signal-path.js` | 回归：设备信号强度经服务器转发给 App | `node test-signal-path.js` |
| `test-new-features.js`、`verify-new-features.js` | 回归：喇叭音量下发、`device_signal` 推送 | `node test-new-features.js 123456` |
| `最小验证方案.md` | 项目最早期的三阶段验证思路，历史文档，里面提到的 `server.js` 已被仓库的 `server/` 取代 | — |

`devlog.js` 常用命令：

```bash
node devlog.js 123456                  # 拉最近 200 行板子日志
node devlog.js 123456 --follow         # 实时跟随（Ctrl+C 退出）
node devlog.js 123456 --state          # 在线表：网络、状态、内存、蓝牙
node devlog.js 123456 --level ble 3    # 改某模块日志级别（sys/net/ws/audio/ble/cmd/all，0~3）
node devlog.js 123456 --net auto|wifi|4g       # 切网络模式，板子会重启
node devlog.js 123456 --mode bt_speaker        # 远程切到蓝牙音箱模式（切过去板子就断网，回来只能按键）
```

`tools/` 下的两个：

- `adpcm-ref.js`：App 端 `AdpcmCodec.kt` 的逐行 JS 转写，移植编解码时用来对照，固件自检指纹由它算出。
- `voice/make_voice.py`：文字 → edge-tts 合成 → 8kHz → ADPCM → 生成 `voice_prompts.h`。要加或改提示语就改脚本里的 `PROMPTS` 表重跑，再重新编译固件。依赖 `pip install edge-tts`、PATH 里有 `ffmpeg`、需要联网。旁边三个 `*_8k.wav` 是现有三句提示音。

### 9.6 服务器地址都写在哪

2026-12-04 换服务器时，仓库里下面这些位置**都已改成新 IP `47.112.149.119`**。以后再换服务器，照这张表改一遍。

| 位置 | 说明 |
|---|---|
| 固件 `hardware/esp32-dev/sketchbook/xinsheng_device/config.h` 的 `WS_HOST` | 改完要**重新编译并烧录**才生效 |
| 4G 模块 `hardware/esp32-dev/air780ehv/main.lua` 的 `DEF_URL` | 只是默认值，板子上电后会把 `config.h` 里的地址下发覆盖；要让模块单独上电也连新服务器，需用 LuaTools 重新下载 |
| Android `android/.../net/WsClient.kt` 的 `SERVER_URL` | 改完要重新打包 APK |
| iOS `Audio/Audio/WSClient.swift` 的 `serverURL` | 改完要用 Xcode 重新打包 |
| `server/server.js` 里 APK 下载地址的兜底值 | 只在请求没带 Host 头时用到 |
| `admin/vite.config.js` 的 `TARGET` | 本地 `npm run dev` 时代理到的服务器 |
| `hardware/mock-server/` 下的脚本 | `devlog.js` 可用环境变量 `HOST` 覆盖，`test-busy.js`、`test-signal-path.js`、`test-new-features.js`、`test-reconnect.js` 可用 `WS` 覆盖；`analyze-rec.js`、`verify-new-features.js` 是写死的。`fake-device.js`、`test-app.js` 默认连本机 `ws://127.0.0.1:8080`，连线上要设 `$env:WS='ws://47.112.149.119:40000'` |
| 各说明文档 | 本文件、`server/README.md`、`admin/README.md`、`docs/硬件对接文档.html`、`hardware/esp32-dev/` 下两个 README |

**改了源码不等于已经生效，下面这些还是旧地址，需要动手：**

| 东西 | 现状 | 要做什么 |
|---|---|---|
| 已经烧在板子里的固件 | 连旧节点 | 按 9.3 的流程重新编译、烧录 |
| `hardware/xinsheng-update-v28.9.zip` 里的预编译固件和源码 | 连旧节点（原件未改） | 不要直接烧；编译出新固件后可重新打一个升级包替换 |
| 完整开发环境 `E:\esoft\audio\esp32-dev\` 里的 `config.h` | 连旧节点 | 编译前用仓库里的 `config.h` 覆盖，见 9.3 第 2 步 |
| 仓库根目录的 `a.apk`、`b.ipa`，以及用户手机上已装的 App | 连旧节点 | 重新打包并发给用户 |
| 服务器后台“App 更新”里登记的下载地址 | `http://8.162.5.160:40000/app/dl/xs.apk`，且那个 `xs.apk` 本身也是连旧节点的旧包 | 新 APK 打好后在后台重新上传、发布 |

### 9.7 没放进仓库的东西（都还在 `E:\esoft\audio`）

| 路径 | 是什么 | 为什么没放 |
|---|---|---|
| `esp32-dev\data\`、`arduino-cli\`、`sketchbook\libraries\`、`build\` | 编译工具链、板卡包、依赖库、编译产物 | 约 6.5GB、6 万多个文件 |
| `xinsheng-esp32-dev.exe` | 完整开发环境自解压包 | 约 800MB，超过 GitHub 单文件 100MB 上限 |
| `xinsheng-update-v2.zip` ~ `v28.8.zip`、`tools\xinsheng-update-v27.zip` | 历史版本升级包 | 共约 200MB，都已被 v28.9 覆盖；要回退某一版时去那里找 |
| `mock-server\deploy*.js`、`inspect-server.js` | 一键部署 / 检查服务器的脚本 | **里面明文写着服务器 root 密码**，且指向已停用的旧节点 |
| `mock-server\rec\` | 抓下来的通话录音 | 真实通话内容 |
| `tools\7zip\`、`tools\update-stage\` | 打包用的 7-Zip 和暂存区 | 打升级包时才用 |
| `项目总结与交接.md` | 最完整的项目历史，每个固件版本改了什么、踩过什么坑 | 未整理，想查某一版的来龙去脉看它 |
| `hex\`、`nrf-audio\`、`jinagsan\`、`didi\`、`tools\nrf\`、`tools\xpack-arm-none-eabi-gcc-*\` | **另一个项目**：nRF52810 耳机/发射端固件 | 与心声无关，说明见 `jinagsan\交接提示词.md` |
| `jadx\`、`jadx_out\`、`apk_extract\`、`app\`、`FCcall-0714.apk` | 最初分析协议时反编译第三方 App 的产物 | 与硬件无关 |
