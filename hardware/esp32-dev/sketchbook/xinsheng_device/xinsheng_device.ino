/*
 * 心声 语音对讲 · ESP32-Audio-Kit 设备端固件 —— 第三阶段（网络通话 + 蓝牙直连）
 *
 * 信令：连 WiFi -> WebSocket -> connect_device 注册 -> 每 15s ping
 *       -> 收 incoming_call 回 call_accept -> 通话 -> call_ended 挂断
 * 蓝牙：开机即 BLE 广播 XS-<设备号>，App 直连后走同样的 JSON 信令 + 251 字节语音帧
 * 音频：ES8388 麦克风 8kHz -> IMA-ADPCM 251 字节帧 -> 服务器 / BLE
 *       服务器 / BLE -> ADPCM 解码 -> 抖动缓冲 -> ES8388 喇叭/耳机
 * 配网：保存的 WiFi 连不上 -> 开热点 XinSheng-<设备号> -> 手机连上后网页配置
 * 4G（v21）：接合宙 Air780EHV 模块（串口），模块自己连 4G 和服务器，板子的信令/语音经串口透传过去。
 *          v24 起网络自动、4G 永远优先：开机有模块走 4G（WiFi 不开），没有才 WiFi；走 WiFi 时模块有网了立刻切 4G；走 4G 时模块掉了/没网才退 WiFi。
 *
 * 通话仲裁：喇叭/麦克风同一时刻只归一路（网络通话 / 蓝牙通话 / 电话卡通话）。
 *          先来先占线；占线期间其他来源的呼叫一律拒绝，并向服务器上报 device_state 忙。
 *
 * 工作模式（v24 两选一）：对讲（联网，灯色 = 当前网络：蓝 4G / 红 WiFi）/ 蓝牙音箱（绿灯，WiFi 不开、叫 4G 模块断服务器，手机系统蓝牙连上放歌接电话）。
 *          板上 KEY2 长按 5 秒来回切（目标颜色快闪三下后重启）；模式存 NVS 下次开机沿用；第一次开机默认蓝牙。
 *
 * LED：只亮一种颜色。慢闪 = 等 4G 模块 / 连 WiFi / 连服务器；1 秒闪 = 配网热点模式；常亮 = 在线；快闪 = 通话中
 *      音箱模式（绿）：双闪 = 等手机连接；常亮 = 手机已连接；快闪 = 来电/通话中（短按模式键接听或挂断）
 */
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include "AudioTools.h"
#include "AudioTools/AudioLibs/AudioBoardStream.h"
#include "adpcm.h"
#include "log.h"
#include "ble_link.h"
#include "bt_speaker.h"
#include "cell_link.h"
#include "voice.h"
#include "config.h"

// ---------------- 全局状态 ----------------
WebSocketsClient ws;
Preferences prefs;
AudioBoardStream kit(AudioKitEs8388V1);
AdpcmCodec encoder, decoder;

static QueueHandle_t txQueue;   // 音频任务 -> 主循环：251 字节 ADPCM 包
static QueueHandle_t rxQueue;   // 主循环 -> 音频任务：960 字节 PCM 帧

// 当前占用喇叭/麦克风的通话来源
enum CallSrc : uint8_t { SRC_NONE = 0, SRC_WS, SRC_BLE, SRC_CELL };
// 一条信令从哪条线来的，回复就从哪条线回
enum Channel : uint8_t { CH_WS = 0, CH_BLE };

static volatile bool    wsConnected = false;   // WiFi 这条 WebSocket 是否连着（4G 链路的状态在 CellLink 里）
// 服务器链路当前走哪条：WiFi 自己的 WebSocket，还是 4G 模块透传
enum ServerVia : uint8_t { VIA_NONE = 0, VIA_WIFI, VIA_CELL };
static ServerVia via = VIA_NONE;
static volatile bool    inCall      = false;
static volatile CallSrc callSrc     = SRC_NONE;
static Channel  replyCh      = CH_WS;
static bool     portalMode   = false;
static bool     bleUp        = false;
static bool     bleInfoPending = false;
// 网络策略 netMode（NVS "net"）：auto = 默认，4G 优先（有模块走 4G，没有才 WiFi）；wifi = App 上点了"切换 Wi-Fi"，只用 WiFi、不走 4G。
// App 点"切换 4G" = 回到 auto（4G 优先）。App 只有这两个按钮，所以不设"只 4G"：模块不在时死等没意义，auto 已经是"能 4G 一定 4G"。
// 板上 KEY2 不管网络，只切 对讲 / 蓝牙音箱。
static String   netMode      = "auto";   // wifiOnly() 在下面（Arduino 会把第一个函数定义之前当作插入原型的位置，函数别放在 enum 前面）
static uint32_t lastPing     = 0;
static uint32_t audioRx = 0, audioBad = 0, audioTx = 0;
// 电话卡桥接电平统计（音频任务累计、主循环每 5 秒打一行并清零），凭这行调 CELL_BRIDGE_TX_SCALE / AUX_PGA / 模块音量
struct BridgeStats {
  volatile uint32_t frames;
  volatile uint32_t farSum, farPeak, farClip;     // AUX 进来的对方声音：平均振幅、峰值、削顶样本数（峰值 >30000 = AUX 过载，调小模块 SPK_VOL）
  volatile uint32_t micSum, micPeak;              // 板载麦克风原始：平均、峰值
  volatile uint32_t txSum, txPeak;                // 送模块的右声道（缩放后）：平均、峰值（目标峰值 2000~4000）
  volatile uint32_t farSpeechFrames, micSpeechFrames, micSuppFrames;   // 判定对方在说/本地在说/因回声抑制压掉麦克风 的帧数
  volatile float agc, farNoise, micNoise;
};
static BridgeStats bstat = {};

#if ENABLE_CELL && CELL_AUDIO_BRIDGE && CELL_BRIDGE_FAR_SRC == 1
// 电话卡对方声音（串口 PCM）环形缓冲：主循环（CellLink 回调）写、音频任务读，单生产者单消费者，头尾下标各自只被一方改，不用锁。
// 统一存 8k 样本；模块送 16k 时相邻两点取平均（顺带低通）抽成 8k。
constexpr size_t FAR_RING = 4096;   // 8KB，512ms
static int16_t* farRing = nullptr;
static volatile size_t farHead = 0, farTail = 0;
static volatile uint32_t farOver = 0, farUnder = 0;   // 满了丢 / 空了补静音 的次数
static volatile int  cellPcmRate = 0;                 // 0 = 还没判断；8000 / 16000
static uint32_t pcmChunks = 0, pcmFirstMs = 0, pcmSamplesAcc = 0;
static inline size_t farAvail() { return (farHead + FAR_RING - farTail) % FAR_RING; }
static inline void farPush(int16_t s) { size_t n = (farHead + 1) % FAR_RING; if (n == farTail) { farOver++; return; } farRing[farHead] = s; farHead = n; }
static inline void farReset() { farTail = farHead; pcmChunks = 0; pcmSamplesAcc = 0; cellPcmRate = 0; }
static void onCellPcm(const int16_t* s, size_t n) {
  if (!farRing || callSrc != SRC_CELL) return;
  // 采样率判断：模块每块样本数固定（PCM_CHUNK/2），16k 时 40ms 到一块、8k 时 80ms 到一块。
  // 从第一块到当前块之间的时间里到了 pcmSamplesAcc 个样本（不含当前块），相除就是每秒样本数
  uint32_t now = millis();
  if (pcmChunks == 0) { pcmFirstMs = now; pcmSamplesAcc = 0; }
  pcmChunks++;
  if (!cellPcmRate) {   // 模块报了通话质量就直接用（1 = 8k，2 = 16k），不用猜
    int q = CellLink::status().quality;
    if (q == 1 || q == 2) { cellPcmRate = q == 2 ? 16000 : 8000; LOGI(LM_AUDIO, "电话卡下行 PCM：模块报质量 %d → 按 %d Hz 处理%s", q, cellPcmRate, q == 2 ? "（抽一半到 8k）" : ""); }
  }
  if (!cellPcmRate && pcmChunks >= 8 && now - pcmFirstMs >= 200) {
    uint32_t sps = (uint32_t)((uint64_t)pcmSamplesAcc * 1000 / (now - pcmFirstMs));
    cellPcmRate = sps > 12000 ? 16000 : 8000;
    LOGI(LM_AUDIO, "电话卡下行 PCM：每块 %u 样本，测得约 %lu 样本/秒 → 按 %d Hz 处理%s", (unsigned)n, (unsigned long)sps, cellPcmRate,
         cellPcmRate == 16000 ? "（抽一半到 8k）" : "");
  }
  pcmSamplesAcc += n;
  int rate = cellPcmRate ? cellPcmRate : 16000;   // 没判断出来之前按 16k（VoLTE 大多是 16k）
  if (rate == 16000) { for (size_t i = 0; i + 1 < n; i += 2) farPush((int16_t)(((int)s[i] + (int)s[i + 1]) / 2)); }
  else               { for (size_t i = 0; i < n; i++) farPush(s[i]); }
}
#endif
static float    micGain      = MIC_GAIN;
static volatile float speakerGain = SPEAKER_VOLUME_DEFAULT / 100.0f * SPEAKER_MAX_GAIN;

// 工作模式（v24 两选一）：NVS "wmode" = intercom / bt_speaker。没存过（第一次开机）= MODE_DEFAULT。
// 用键名 "wmode" 而不是 v19~v22 的 "mode"，是为了让升级上来的板子第一次开机按 MODE_DEFAULT（蓝牙）起，不受旧值影响。
enum WorkMode : uint8_t { MODE_INTERCOM = 0, MODE_BTSPK, MODE_COUNT };
static const char* const MODE_NAMES[MODE_COUNT]  = { "intercom", "bt_speaker" };
static const char* const MODE_LABELS[MODE_COUNT] = { "对讲（蓝灯 4G / 红灯 WiFi）", "蓝牙音箱（绿灯）" };
static WorkMode workMode      = MODE_INTERCOM;
static bool     btSpeakerMode = false;   // == (workMode == MODE_BTSPK)，下面很多地方用这个名字

static bool wifiOnly() { return netMode == "wifi"; }

static bool parseMode(const char* s, WorkMode& out) {
  for (int i = 0; i < MODE_COUNT; i++) if (!strcmp(s, MODE_NAMES[i])) { out = (WorkMode)i; return true; }
  if (!strcmp(s, "wifi") || !strcmp(s, "4g")) { out = MODE_INTERCOM; return true; }   // v23 的叫法，都算对讲（网络现在自动选）
  return false;
}

// 三色灯：同一时刻只亮一种颜色。对讲模式颜色跟着网络走（等模块/走 4G = 蓝，连 WiFi/走 WiFi = 红），音箱模式绿。
// ledUse(pin) 换颜色；ledSet(on) 是"当前颜色的灯亮/灭"，原有的各种闪法不用改
static void ledPin(int pin, bool on) { digitalWrite(pin, (on == (bool)LED_ACTIVE_LOW) ? LOW : HIGH); }
static void ledAllOff() { ledPin(PIN_LED_RED, false); ledPin(PIN_LED_BLUE, false); ledPin(PIN_LED_GREEN, false); }
static int  ledCur = PIN_LED_BLUE;
static void ledUse(int pin) { if (pin != ledCur) { ledPin(ledCur, false); ledCur = pin; } }
static void ledSet(bool on) { ledPin(ledCur, on); }
static int  modePin(WorkMode m) { return m == MODE_BTSPK ? PIN_LED_GREEN : PIN_LED_BLUE; }   // 切模式时闪的颜色：对讲用蓝（4G 优先）

// ---------------- 工作模式切换 ----------------
// 存下目标模式，LED 快闪三下告诉用户"按到了"，然后重启（两种模式的协议栈不能热切换，重启最干净）
// 重启前把待上送的日志尽量发出去（否则"收到 set_mode""切换工作模式"这些行会随重启丢失，远程看不到）
// ---------------- 服务器链路（WiFi WebSocket 或 4G 模块透传，上层不用区分）----------------
static bool serverUp() {
  if (via == VIA_WIFI) return wsConnected;
  if (via == VIA_CELL) return CellLink::wsUp();
  return false;
}
static void srvSendTXT(String& s) {
  if (via == VIA_CELL) CellLink::sendText(s.c_str(), s.length());
  else if (via == VIA_WIFI) ws.sendTXT(s);
}
static void srvSendBIN(uint8_t* p, size_t n) {
  if (via == VIA_CELL) CellLink::sendBinary(p, n);
  else if (via == VIA_WIFI) ws.sendBIN(p, n);
}
static void srvLoop() {   // 把两条链路都泵一下（4G 模块的状态帧不管走哪条都要收）
  if (via == VIA_WIFI) ws.loop();
  CellLink::loop();
}

static void flushRemoteLogs(uint32_t maxMs) {
  if (!serverUp()) return;
  uint32_t t0 = millis();
  static char line[LOG_LINE_MAX];
  while (millis() - t0 < maxMs && Log::popRemote(line, sizeof(line))) {
    JsonDocument doc; doc["type"] = "device_log"; doc["device_id"] = DEVICE_ID; doc["text"] = line;
    String out; serializeJson(doc, out); srvSendTXT(out); srvLoop();
  }
  delay(150); srvLoop();
}

static void switchMode(WorkMode target, const char* why) {
  LOGI(LM_SYS, "切换工作模式 %s -> %s（%s），目标颜色的灯快闪三下后重启，下次开机沿用", MODE_LABELS[workMode], MODE_LABELS[target], why);
  prefs.putString("wmode", MODE_NAMES[target]);
  flushRemoteLogs(800);
  ledAllOff();
  for (int i = 0; i < 3; i++) { ledPin(modePin(target), true); delay(120); ledPin(modePin(target), false); delay(120); }
  delay(200);
  ESP.restart();
}
static WorkMode nextMode(WorkMode m) { return (WorkMode)((m + 1) % MODE_COUNT); }   // 按键切换：对讲 ↔ 蓝牙音箱

// 模式键：长按 MODE_KEY_HOLD_MS 触发一次；开机时若键仍被按着，先等松开再武装，避免重启后接着被误触发
// 按下/松开各打一行正常级日志，客户看串口就知道按键线路通不通（板上拨码开关可能把 KEY2 切到 SD 卡那边）
static void modeKeyLoop() {
  static bool     armed = false;
  static uint32_t pressedAt = 0;
  static bool     fired = false;
  bool down = digitalRead(PIN_MODE_KEY) == LOW;
  uint32_t now = millis();
  if (!armed) {
    static bool warned = false;
    if (!down) armed = true;
    else if (!warned) { warned = true; LOGE(LM_SYS, "开机时模式键 GPIO%d 一直是按下状态（可能被拨码开关接到 SD 卡或短路），松开前不会响应", PIN_MODE_KEY); }
    return;
  }
  if (!down) {
    if (pressedAt) {
      uint32_t held = now - pressedAt;
      // 短按（50ms~1s）：音箱模式下 = 接听 / 挂断手机电话
      bool used = false;
      if (!fired && held >= 50 && held < 1000 && btSpeakerMode) used = BtSpeaker::keyShortPress();
      const char* note = fired ? "" : used ? "（短按：接听/挂断）" : "（不够长，不切换）";
      LOGI(LM_SYS, "模式键松开，按了 %lu ms%s", (unsigned long)held, note);
    }
    pressedAt = 0; fired = false;
    return;
  }
  if (!pressedAt) { pressedAt = now; LOGI(LM_SYS, "模式键按下（GPIO%d），按住 %d 秒切到 %s", PIN_MODE_KEY, MODE_KEY_HOLD_MS / 1000, MODE_LABELS[nextMode(workMode)]); return; }
  if (!fired && now - pressedAt >= MODE_KEY_HOLD_MS) {
    fired = true;
    if (inCall || BtSpeaker::inCall()) { LOGI(LM_SYS, "通话中长按模式键，忽略（先挂断再切换）"); return; }
    switchMode(nextMode(workMode), "长按模式键");
  }
}

static const char* stateName() {
  switch (callSrc) { case SRC_WS: return "ws_call"; case SRC_BLE: return "ble_call"; case SRC_CELL: return "cell_call"; default: return "idle"; }
}
static const char* netName() {
  if (via == VIA_CELL) return CellLink::netReady() ? "4g" : "none";
  return WiFi.status() == WL_CONNECTED ? "wifi" : "none";
}
static int netSignal() {   // 统一给 dBm（负数）：WiFi 直接 RSSI；4G 由 CSQ(0~31) 换算 -113 + 2*CSQ
  if (via == VIA_CELL) { int csq = CellLink::status().csq; return (csq >= 0 && csq <= 31) ? -113 + 2 * csq : 0; }
  return WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
}
// 信号格数 1~4（0 = 没信号/未知），板子按各自网络的门槛算好给 App 显示，App 不用再猜 dBm 是 WiFi 的还是 4G 的（v25）
static int netLevel() {
  if (via == VIA_CELL) {
    if (!CellLink::netReady()) return 0;
    int csq = CellLink::status().csq;                   // 0~31，99 = 未知
    return csq > 31 || csq < 0 ? 0 : csq >= 20 ? 4 : csq >= 14 ? 3 : csq >= 8 ? 2 : 1;
  }
  if (WiFi.status() != WL_CONNECTED) return 0;
  int r = WiFi.RSSI();
  return r >= -55 ? 4 : r >= -65 ? 3 : r >= -75 ? 2 : 1;
}
// 网络名称给 App 显示：WiFi = 路由器名（SSID）；4G = 运营商（按 SIM 卡 ICCID 前缀判断，不用改模块脚本）
static String netDisplayName() {
  if (via == VIA_CELL) {
    const char* iccid = CellLink::status().iccid;
    if (strlen(iccid) >= 6 && !strncmp(iccid, "8986", 4)) {
      int op = (iccid[4] - '0') * 10 + (iccid[5] - '0');
      switch (op) {
        case 0: case 2: case 4: case 7: case 8: return "中国移动";
        case 1: case 6: case 9:                 return "中国联通";
        case 3: case 5: case 11:                return "中国电信";
        case 15:                                return "中国广电";
        default: break;
      }
    }
    return CellLink::netReady() ? "4G" : "";
  }
  return WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("");
}

// ---------------- 电池电量（v27）----------------
// 分压网络：BAT+ ─R─ 引脚 ─R─ GND，引脚另有板上上拉 Rpu 到 3.3V。令 k = R/Rpu：
//   Vpin = (Vbat/R + 3.3/Rpu) / (2/R + 1/Rpu)  =>  Vbat = Vpin·(2 + k) − 3.3·k
// 校准点 (Vb0, Vp0) 可反推 k = (Vb0 − 2·Vp0) / (Vp0 − 3.3)。k = 0 即没有上拉时退化为 Vbat = 2·Vpin。
static int  battMv       = -1;      // 最近一次算出的电池电压 mV；-1 = 没接电池 / 没焊电阻 / 未采过
static bool battCharging = false;
static int  battPinMv    = 0;       // 引脚原始 mV（校准用，日志里打）
static float battK() {
#if BATT_CAL_VBAT_MV > 0 && BATT_CAL_PIN_MV > 0
  float vb = BATT_CAL_VBAT_MV / 1000.0f, vp = BATT_CAL_PIN_MV / 1000.0f;
  return (vb - 2 * vp) / (vp - 3.3f);
#else
  return BATT_PULLUP_K > 0 ? BATT_DIV_K / BATT_PULLUP_K : 0.0f;
#endif
}
// 锂电池放电曲线（空载），电压 → 百分比，分段线性
static int battPercent(int mv) {
  static const int16_t T[][2] = { {4200,100},{4060,90},{3980,80},{3920,70},{3870,60},{3820,50},{3790,40},{3770,30},{3740,20},{3680,10},{3450,5},{3400,0} };
  if (mv >= T[0][0]) return 100;
  const int n = sizeof(T) / sizeof(T[0]);
  if (mv <= T[n - 1][0]) return 0;
  for (int i = 1; i < n; i++)
    if (mv > T[i][0]) return T[i][1] + (int)((long)(mv - T[i][0]) * (T[i - 1][1] - T[i][1]) / (T[i - 1][0] - T[i][0]));
  return 0;
}
static void battLoop() {
#if BATT_ENABLE
  static uint32_t lastSample = 0;
  static int ring[8]; static int ringN = 0, ringI = 0;
  static int hist[10]; static int histN = 0, histI = 0; static uint32_t lastHist = 0;   // 每 30 秒一格，10 格 = 5 分钟，判充电趋势
  uint32_t now = millis();
  if (now - lastSample < BATT_SAMPLE_MS) return;
  lastSample = now;
  long acc = 0;
  for (int i = 0; i < 16; i++) acc += analogReadMilliVolts(BATT_PIN);
  battPinMv = (int)(acc / 16);
  float vbat = battPinMv / 1000.0f * (2.0f + battK()) - 3.3f * battK();
  int mv = (int)(vbat * 1000);
  static bool everLogged = false;
  if (mv < BATT_ABSENT_MV || mv > 4600 || battPinMv > 3000) {   // 没接电池 / 电阻没焊（引脚只剩上拉 3.3V）
    if (battMv != -1 || !everLogged) {
      LOGI(LM_SYS, "电池检测：读数不合理（引脚 %d mV → 电池 %d mV），当作没接电池%s", battPinMv, mv,
           battPinMv > 3000 ? "（引脚是 3.3V 上拉电平：分压电阻没焊上 / GPIO36 那只脚没接对）" : mv < BATT_ABSENT_MV ? "（电压太低：电池没接 / BAT+ 那颗电阻没接上）" : "");
      everLogged = true;
    }
    battMv = -1; battCharging = false; ringN = 0; histN = 0; return;
  }
  everLogged = true;
  ring[ringI] = mv; ringI = (ringI + 1) % 8; if (ringN < 8) ringN++;
  long s = 0; for (int i = 0; i < ringN; i++) s += ring[i];
  int avg = (int)(s / ringN);
  bool first = battMv == -1;
  battMv = avg;
  if (first || now - lastHist >= 30000) {
    lastHist = now;
    hist[histI] = avg; histI = (histI + 1) % 10; if (histN < 10) histN++;
    int oldest = hist[histN < 10 ? 0 : histI];
    battCharging = histN >= 3 && avg - oldest >= BATT_CHARGE_RISE_MV;
    // 30 秒一条调试级；每 5 分钟（历史绕一圈）提一条到 INFO 级，默认日志级别也能在串口看到
    if (histI == 0) LOGI(LM_SYS, "电池检测：引脚 %d mV → 电池 %d mV（%d%%）%s", battPinMv, avg, battPercent(avg), battCharging ? " 充电中" : "");
    else            LOGD(LM_SYS, "电池检测：引脚 %d mV → 电池 %d mV（%d%%）%s", battPinMv, avg, battPercent(avg), battCharging ? " 充电中" : "");
  }
  if (first) LOGI(LM_SYS, "电池检测：接到电池，引脚 %d mV → 电池 %d mV（%d%%，k=%.2f）", battPinMv, avg, battPercent(avg), battK());
#endif
}
// 心跳 / device_info 里带的电池字段：没接电池就不带
static void fillBattery(JsonDocument& doc) {
  if (battMv < 0) return;
  doc["battery"] = battPercent(battMv);
  doc["batt_mv"] = battMv;
  doc["charging"] = battCharging;
}

// ---------------- 信令发送 ----------------
static void sendJsonTo(Channel ch, JsonDocument& doc) {
  String out;
  serializeJson(doc, out);
  const char* type = doc["type"] | "";
  if (ch == CH_BLE) BleLink::sendCtrl(out.c_str());
  else              srvSendTXT(out);
  // 心跳和日志上送太频繁，只在调试级打；其余信令正常级
  bool quiet = !strcmp(type, "ping") || !strcmp(type, "device_log");
  if (quiet) LOGD(ch == CH_BLE ? LM_BLE : LM_WS, "发送 %s", out.c_str());
  else       LOGI(ch == CH_BLE ? LM_BLE : LM_WS, "发送 %s", out.c_str());
}
static void sendJson(JsonDocument& doc) { sendJsonTo(replyCh, doc); }   // 回到指令来的那条线
static void sendSimple(const char* type) {
  JsonDocument doc;
  doc["type"] = type;
  sendJson(doc);
}
static void fillDeviceInfo(JsonDocument& doc) {
  doc["type"] = "device_info";
  doc["device_id"] = DEVICE_ID;
  doc["fw"] = FW_VERSION;
  doc["state"] = stateName();
  doc["net"] = netName();
  doc["rssi"] = netSignal();
  doc["level"] = netLevel();
  doc["net_name"] = netDisplayName();
  doc["mode"] = MODE_NAMES[workMode];
  doc["net_mode"] = netMode;   // auto = 4G 优先 / wifi = App 手动指定只用 WiFi
  fillBattery(doc);            // battery / batt_mv / charging（v27，没接电池不带）
}
// 向服务器上报占线状态：非网络通话（蓝牙/电话卡）占线时，服务器据此直接回 App 忙线
static void reportState() {
  if (!serverUp()) return;
  JsonDocument doc;
  doc["type"] = "device_state";
  doc["device_id"] = DEVICE_ID;
  doc["state"] = stateName();
  doc["busy"] = (bool)inCall;
  sendJsonTo(CH_WS, doc);
}

// ---------------- 通话控制 ----------------
static void startCall(CallSrc src) {
  encoder.reset();
  decoder.reset();
  xQueueReset(txQueue);
  xQueueReset(rxQueue);
  audioRx = audioBad = audioTx = 0;
  kit.setInputVolume(1.0f);   // 硬件 PGA 开满，响度由 AGC 控制
  kit.setVolume(SPEAKER_VOLUME);
  bool pa = PA_ENABLE;
#if ENABLE_CELL && CELL_AUDIO_BRIDGE
  if (src == SRC_CELL && !CELL_BRIDGE_SPEAKER) pa = false;   // 电话卡私密接听：喇叭不响，对方声音只走 EARPHONES 孔（耳机）
#endif
  kit.setPAPower(pa);
  memset(&bstat, 0, sizeof(bstat));   // 桥接电平统计从零开始（否则接通瞬间会打出上一通的残留）
#if ENABLE_CELL && CELL_AUDIO_BRIDGE && CELL_BRIDGE_FAR_SRC == 1
  if (src == SRC_CELL) { farReset(); farOver = farUnder = 0; }   // 对方声音缓冲清空、采样率重新判断
#endif
  callSrc = src;
  inCall = true;
  LOGI(LM_AUDIO, "通话开始（%s），音频已启动，喇叭增益 %.2f 咪头 %d%%%s", stateName(), speakerGain, (int)(micGain * 100),
       pa ? "" : "，功放不开（耳机私密接听）");
  if (src != SRC_WS) reportState();
}
static void stopCall() {
  const char* was = stateName();
  bool wasBle = callSrc == SRC_BLE;
  inCall = false;
  callSrc = SRC_NONE;
  kit.setPAPower(false);
  LOGI(LM_AUDIO, "通话结束（%s）：收 %lu 帧(异常 %lu)，发 %lu 帧", was, audioRx, audioBad, audioTx);
  if (wasBle) BleLink::logStats("蓝牙通话结束统计");
  reportState();
}

// ---------------- 语音提示（v26）----------------
// 对讲模式：音频板归音频任务管，主程序只"点单"（pendingVoice），音频任务空闲时播放；通话中不插播，也不补播。
// 音箱模式：主循环里直接播（见 loopBtSpeaker），播前让 BtSpeaker 把放歌路径暂时关上。
static const VoiceClip* volatile pendingVoice = nullptr;
static void voiceRequest(const VoiceClip& c) {
#if VOICE_PROMPTS
  if (inCall) { LOGD(LM_AUDIO, "通话中，跳过语音提示：%s", c.text); return; }
  pendingVoice = &c;
#else
  (void)c;
#endif
}
static float voiceGain(float base) { return base < VOICE_MIN_GAIN ? VOICE_MIN_GAIN : (base > VOICE_MAX_GAIN ? VOICE_MAX_GAIN : base); }
// 音频任务里调：此刻空闲、没人在写音频板
static void voicePlayNow(const VoiceClip& c) {
  LOGI(LM_AUDIO, "语音提示：%s", c.text);
  kit.setMute(false);
  kit.setPAPower(PA_ENABLE);
  Voice::play(kit, 8000, c, voiceGain(speakerGain));
  if (!inCall) kit.setPAPower(false);   // 放的这 1 秒多里若刚好接通了电话，功放由 startCall 管，别关
}

// 收到一帧 ADPCM（来自 WS 或 BLE）：解码进抖动缓冲
static void queueIncomingAudio(const uint8_t* payload, size_t len) {
  audioRx++;
  int16_t pcm[ADPCM_SAMPLES_PER_FRAME];   // 放栈上（960 字节），不占静态内存（音箱模式用不到它）
  if (!decoder.decodeFrame(payload, len, pcm)) {
    audioBad++;
    if (audioBad <= 3) LOGE(LM_AUDIO, "收到异常帧 %u 字节（来源 %s）", (unsigned)len, stateName());
    return;
  }
  // 抖动缓冲满了就丢最旧的一帧，保证延迟不累积
  if (xQueueSend(rxQueue, pcm, 0) != pdTRUE) {
    int16_t drop[ADPCM_SAMPLES_PER_FRAME];
    xQueueReceive(rxQueue, drop, 0);
    xQueueSend(rxQueue, pcm, 0);
    LOGD(LM_AUDIO, "抖动缓冲满，丢最旧一帧");
  }
  if (audioRx == 1) LOGI(LM_AUDIO, "收到首帧（%s）", stateName());
  else if (audioRx % 200 == 0) LOGI(LM_AUDIO, "收 %lu 帧(异常 %lu) 发 %lu 帧 缓冲 %u", audioRx, audioBad, audioTx, (unsigned)uxQueueMessagesWaiting(rxQueue));
}

// ---------------- 管理指令 ----------------
static void wifiCountryCN();
static int wifiSavedCount();
static String wifiSavedSsid(int i);
static String wifiSavedPass(int i);
// App 点"配网"→ 板子扫周围 WiFi 回给 App 选。v28.7：同名只留信号最强的一条（一个路由器多个 AP / 多台同名会重复出现十几次），
// 不列隐藏网络（没名字没法选），按信号从强到弱（扫描结果本身就是这个顺序）。
// v28.8 多回三个字段给 App 标记：current = 现在连着的 WiFi 名（走 4G / 没连为空）、preset = 固件预存的名字、saved = 记住的几组
// v28.9 saved 改为 [{ssid, pass}]，并加 preset_pass：App 里点已知的 WiFi 时密码自动填上（客户要求）。走 BLE 时不带密码（单帧 512 字节限制）
static void handleWifiScan() {
  LOGI(LM_CMD, "WiFi 扫描...");
  wifiCountryCN();
  int n = WiFi.scanNetworks(false, false, false, 300);
  bool withPass = replyCh != CH_BLE;
  JsonDocument doc;
  doc["type"] = "wifi_list";
  doc["device_id"] = DEVICE_ID;
  doc["current"] = (via == VIA_WIFI && WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : String("");
  doc["preset"] = WIFI_SSID;
  if (withPass) doc["preset_pass"] = WIFI_PASSWORD;
  JsonArray sv = doc["saved"].to<JsonArray>();
  for (int i = 0, ns = wifiSavedCount(); i < ns; i++) {
    String s = wifiSavedSsid(i);
    if (s.isEmpty()) continue;
    JsonObject o = sv.add<JsonObject>();
    o["ssid"] = s;
    if (withPass) o["pass"] = wifiSavedPass(i);
  }
  JsonArray arr = doc["data"].to<JsonArray>();
  int limit = replyCh == CH_BLE ? 8 : 20;   // BLE 单条信令不超过 512 字节
  int sent = 0;
  for (int i = 0; i < n && sent < limit; i++) {
    String s = WiFi.SSID(i);
    if (s.isEmpty()) continue;
    bool dup = false;
    for (int j = 0; j < i; j++) if (WiFi.SSID(j) == s) { dup = true; break; }   // 前面已有同名且更强的
    if (dup) continue;
    JsonObject o = arr.add<JsonObject>();
    o["ssid"] = s;
    o["rssi"] = WiFi.RSSI(i);
    sent++;
  }
  LOGI(LM_NET, "扫到 %d 个 WiFi（只有 2.4GHz，板子收不到 5G），去重后回给 App %d 个", n, sent);
  WiFi.scanDelete();
  sendJson(doc);
}

static void wifiRemember(const String& ssid, const String& pass);
static void handleWifiConfig(const char* ssid, const char* pass) {
  LOGI(LM_CMD, "配网 ssid=%s，保存后重启", ssid);
  if (strcmp(ssid, WIFI_SSID)) wifiRemember(ssid, pass);   // 和预存同名就不用记（预存永远第一个试）
  else LOGI(LM_CMD, "\"%s\" 就是固件预存的 WiFi，不另外记", ssid);
  JsonDocument doc;
  doc["type"] = "wifi_test_result";
  doc["success"] = true;
  sendJson(doc);
  delay(800);
  ESP.restart();
}

// 咪头音量：硬件 PGA 固定开满，滑块只改 AGC 的目标响度
static void handleSetVolume(int volume) {
  if (volume < 0) volume = 0;
  if (volume > 100) volume = 100;
  micGain = volume / 100.0f;
  prefs.putFloat("mic", micGain);
  LOGI(LM_CMD, "麦克风音量 -> %d%%（基础增益 %.1f 倍）", volume, 1.0f + micGain * (MIC_BASE_GAIN_MAX - 1.0f));
}

static void handleSetSpeakerVolume(int volume) {
  if (volume < 0) volume = 0;
  if (volume > 100) volume = 100;
  speakerGain = volume / 100.0f * SPEAKER_MAX_GAIN;
  prefs.putInt("spk", volume);
  LOGI(LM_CMD, "喇叭音量 -> %d%%（增益 %.2f）", volume, speakerGain);
}

// App 的"复位（恢复出厂）"：清掉记住的 WiFi 列表（固件预存的不受影响）、咪头/喇叭音量、联网方式、日志级别等所有存盘设置，然后重启。
// v28.7：工作模式（对讲/蓝牙音箱）保留——之前 prefs.clear() 把它一起清了，板子重启后按 MODE_DEFAULT（蓝牙音箱）起来、
// 直接掉线，App 上看就是"复位后跳到蓝牙模式"。App 能发这个指令说明板子正在对讲模式，复位后应该还是对讲。
static void handleFactoryReset() {
  LOGI(LM_CMD, "恢复出厂：清除记住的 WiFi、音量、联网方式等设置（预存 WiFi 与当前工作模式 %s 保留），重启", MODE_LABELS[workMode]);
  prefs.clear();
  prefs.putString("wmode", MODE_NAMES[workMode]);
  WiFiManager wm;
  wm.resetSettings();
  delay(500);
  ESP.restart();
}

// 网络切换（App 的"切换 Wi-Fi / 切换 4G"按钮）：
//   wifi      → 只用 WiFi（存盘，重启后仍然），4G 模块只留电话功能
//   4g / auto → 回到默认的 4G 优先（有模块走 4G，没有才 WiFi）
// 改了就重启按新策略联网（和 v21 一样）。板上 KEY2 与此无关。
static void handleSwitchNetwork(const char* mode) {
  JsonDocument r; r["type"] = "network_result"; r["device_id"] = DEVICE_ID; r["mode"] = mode; r["current"] = netName();
  String target;
  if (!strcmp(mode, "wifi")) target = "wifi";
  else if (!strcmp(mode, "4g") || !strcmp(mode, "auto")) target = "auto";
  else { r["success"] = false; r["error"] = "mode 只能是 wifi / 4g"; sendJson(r); LOGE(LM_CMD, "切换网络：未知模式 %s，忽略", mode); return; }
  bool changed = (netMode != target);
  netMode = target;
  prefs.putString("net", target);
  r["success"] = true;
  r["note"] = target == "wifi" ? (changed ? "已切为只用 WiFi，重启生效" : "已经是只用 WiFi")
                               : (changed ? "已恢复 4G 优先（有 4G 模块走 4G，没有才 WiFi），重启生效" : "已经是 4G 优先");
  sendJson(r);
  LOGI(LM_CMD, "网络策略 -> %s（%s）%s", target.c_str(), target == "wifi" ? "只用 WiFi" : "4G 优先", changed ? "，重启按新策略联网" : "（未变）");
  if (changed && !inCall) { flushRemoteLogs(600); delay(300); ESP.restart(); }
}

// 日志控制：{"type":"set_log","module":"ble","level":3,"remote":true}
// module = sys/net/ws/audio/ble/cmd/all；level 0~3；remote 是否把日志上送服务器。字段都可选。
static void handleSetLog(JsonDocument& doc) {
  const char* module = doc["module"] | "";
  if (doc["level"].is<int>()) {
    int lv = doc["level"];
    if (Log::setLevel(*module ? module : "all", lv)) LOGI(LM_CMD, "日志级别 %s -> %d", *module ? module : "all", lv);
    else LOGE(LM_CMD, "set_log：模块 %s 或级别 %d 不合法", module, lv);
  }
  if (doc["remote"].is<bool>()) {
    bool r = doc["remote"];
    Log::setRemote(r);
    LOGI(LM_CMD, "日志上送服务器 -> %s", r ? "开" : "关");
  }
  if (doc["ble_stats"] | false) BleLink::logStats("按指令打印");
  JsonDocument r;
  r["type"] = "log_config";
  r["device_id"] = DEVICE_ID;
  r["remote"] = Log::remote();
  r["levels"] = serialized(Log::levelsJson());
  sendJson(r);
}

// ---------------- 信令分发（WS 与 BLE 共用）----------------
static void handleMessage(JsonDocument& doc, Channel ch) {
  replyCh = ch;
  const char* type = doc["type"] | "";

  if (!strcmp(type, "incoming_call")) {                     // 服务器：有 App 呼叫
    if (ch != CH_WS) return;
    if (inCall && callSrc == SRC_WS) {
      // 已经在和 App 通话中又来一个 incoming_call：服务器保证同一时刻只有一个 App 能配对到本机，所以这一定是同一个 App 重复发的
      // call_request（连点/重发）。以前回 call_reject，服务器会把刚接通的这一通也拆掉、App 显示"忙"、板子却一直卡在通话中（2026-09-14 真机）。
      // 现在改为再回一次 call_accept（无害），通话照常。
      LOGI(LM_WS, "通话中收到重复的网络来电，再回一次接听");
      sendSimple("call_accept");
      return;
    }
    if (inCall) {
      LOGI(LM_WS, "%s 中收到网络来电，拒绝", stateName());
      JsonDocument r; r["type"] = "call_reject"; r["reason"] = stateName(); sendJson(r);
      return;
    }
    LOGI(LM_WS, "网络来电，自动接听");
    sendSimple("call_accept");
    startCall(SRC_WS);
  } else if (!strcmp(type, "call_ended")) {                 // 服务器：对方挂断
    if (ch == CH_WS && callSrc == SRC_WS) stopCall();
  } else if (!strcmp(type, "call_request")) {               // 蓝牙：手机发起对讲
    if (ch != CH_BLE) { LOGD(LM_WS, "call_request 只接受蓝牙通道，忽略"); return; }
    const char* id = doc["device_id"] | "";
    if (inCall) {
      LOGI(LM_BLE, "%s 中收到蓝牙呼叫，拒绝", stateName());
      JsonDocument r; r["type"] = "call_result"; r["success"] = false; r["error"] = String("busy 设备正在通话中(") + stateName() + ")"; sendJson(r);
      return;
    }
    if (strcmp(id, DEVICE_ID)) {
      LOGE(LM_BLE, "蓝牙呼叫 device_id \"%s\" 与本机 %s 不符，拒绝", id, DEVICE_ID);
      JsonDocument r; r["type"] = "call_result"; r["success"] = false; r["error"] = "device_id mismatch"; sendJson(r);
      return;
    }
    LOGI(LM_BLE, "蓝牙呼叫，接听（MTU %d）", BleLink::mtu());
    startCall(SRC_BLE);
    sendSimple("call_connected");
  } else if (!strcmp(type, "call_end")) {                   // 蓝牙：手机挂断
    if (ch == CH_BLE && callSrc == SRC_BLE) stopCall();
    if (ch == CH_BLE) sendSimple("call_ended");
  } else if (!strcmp(type, "get_state")) {
    JsonDocument r; fillDeviceInfo(r); sendJson(r);
  } else if (!strcmp(type, "wifi_scan")) {
    handleWifiScan();
  } else if (!strcmp(type, "wifi_config")) {
    handleWifiConfig(doc["ssid"] | "", doc["password"] | "");
  } else if (!strcmp(type, "set_volume")) {
    handleSetVolume(doc["volume"] | 80);
  } else if (!strcmp(type, "set_speaker_volume")) {
    handleSetSpeakerVolume(doc["volume"] | 50);
  } else if (!strcmp(type, "factory_reset")) {
    handleFactoryReset();
  } else if (!strcmp(type, "switch_network")) {
    handleSwitchNetwork(doc["mode"] | "");
  } else if (!strcmp(type, "set_log")) {
    handleSetLog(doc);
  } else if (!strcmp(type, "pairing_gpio")) {
    LOGI(LM_CMD, "pairing_gpio 已停用（v23 起 GPIO%d 改作 4G 模式蓝灯），忽略", PIN_LED_BLUE);
  } else if (!strcmp(type, "set_mode")) {                   // 远程切模式（等同长按模式键）。进音箱模式后板子断网，回来只能靠键
    const char* m = doc["mode"] | "";
    JsonDocument r; r["type"] = "mode_result"; r["device_id"] = DEVICE_ID; r["mode"] = m;
    WorkMode target;
    if (!parseMode(m, target)) {
      r["success"] = false; r["error"] = "mode 只能是 intercom / bt_speaker"; sendJson(r);
    } else if (inCall) {
      r["success"] = false; r["error"] = String("busy 通话中不能切换(") + stateName() + ")"; sendJson(r);
    } else if (target == workMode) {
      r["success"] = true; r["note"] = String("已经是 ") + MODE_LABELS[workMode]; sendJson(r);
    } else {
      r["success"] = true; sendJson(r);
      srvLoop(); delay(300); srvLoop();   // 让回执先发出去
      switchMode(target, "远程指令");
    }
  } else {
    LOGD(ch == CH_BLE ? LM_BLE : LM_WS, "未处理的消息类型 %s", type);
  }
  replyCh = CH_WS;
}

// ---------------- WebSocket 事件 ----------------
static void onText(const uint8_t* payload, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) {
    LOGE(LM_WS, "收到非 JSON: %.*s", (int)len, payload);
    return;
  }
  const char* type = doc["type"] | "";
  if (!strcmp(type, "pong")) { LOGD(LM_WS, "收到 pong"); return; }
  LOGI(LM_WS, "收到 %.*s", (int)len, payload);
  handleMessage(doc, CH_WS);
}

static void onBinary(uint8_t* payload, size_t len) {
  if (callSrc != SRC_WS) return;   // 蓝牙/电话卡通话中，服务器来的语音不放（服务器也不会转发）
#if ECHO_AUDIO
  audioRx++;
  bool ok = AdpcmCodec::isPacket(payload, len) && len == ADPCM_PACKET_BYTES;
  if (!ok) audioBad++;
  srvSendBIN(payload, len);
  audioTx++;
#else
  queueIncomingAudio(payload, len);
#endif
}

// 服务器链路连上/断开（WiFi 的 WebSocket 和 4G 模块透传都走这两个）
static void onServerConnected() {
  LOGI(LM_WS, "已连上服务器 ws://%s:%d%s（经 %s）", WS_HOST, WS_PORT, WS_PATH, via == VIA_CELL ? "4G 模块" : "WiFi");
  JsonDocument doc;
  doc["type"] = "connect_device";
  doc["device_id"] = DEVICE_ID;
  doc["fw"] = FW_VERSION;
  doc["net"] = netName();
  doc["state"] = stateName();
  sendJsonTo(CH_WS, doc);
  LOGI(LM_WS, "已注册，设备号 %s，固件 %s，等待 App 呼叫...", DEVICE_ID, FW_VERSION);
  lastPing = millis();
  if (inCall) reportState();   // 蓝牙通话中重连上服务器：马上告诉它我忙
}
static void onServerDisconnected() {
  LOGI(LM_WS, "与服务器断开，自动重连中...");
  if (callSrc == SRC_WS) stopCall();
}

static void onWsEvent(WStype_t type, uint8_t* payload, size_t len) {
  switch (type) {
    case WStype_CONNECTED:
      wsConnected = true;
      onServerConnected();
      break;
    case WStype_DISCONNECTED:
      if (wsConnected) onServerDisconnected();
      wsConnected = false;
      break;
    case WStype_TEXT:  onText(payload, len);   break;
    case WStype_BIN:   onBinary(payload, len); break;
    case WStype_ERROR: LOGE(LM_WS, "WebSocket 错误"); break;
    default: break;
  }
}

// 4G 模块透传来的服务器消息 / 链路状态（CellLink::loop 在主循环里回调）
static void onCellServerLink(bool up) {
  if (via != VIA_CELL) return;   // 走 WiFi 时模块那条不该连着（会让它断开），即便连着也不理
  if (up) onServerConnected(); else onServerDisconnected();
}
static void onCellText(const uint8_t* payload, size_t len)  { if (via == VIA_CELL) onText(payload, len); }
static void onCellBinary(uint8_t* payload, size_t len)      { if (via == VIA_CELL) onBinary(payload, len); }

// 电话卡来电 / 接通 / 结束。
// CELL_CALL_ARBITRATE 1（v24 客户定：App 电话与拨号电话互斥）：板子空闲叫模块接并向服务器报忙；板子 App 通话中叫模块拒；板子不表态 3 秒模块会自己接。
// CELL_CALL_ARBITRATE 0（v22）：板子不管电话，App 对讲和电话可同时。
// 两种取值下都有：模块通话超过 CELL_CALL_SLEEP_AFTER_MS 板子进休眠，挂断后重启重新联网。
static uint32_t cellCallActiveSince = 0;   // 模块通话接通的时刻，0 = 没在通话
static bool     cellSleeping = false;

#if ENABLE_CELL && CELL_CALL_SLEEP_AFTER_MS > 0
static void enterCellSleep() {
  cellSleeping = true;
  LOGI(LM_SYS, "电话卡通话已持续 %lu 分钟，板子进休眠：挂 App 通话、关 WiFi、断服务器、CPU 降频；模块挂断后重启联网",
       (unsigned long)(CELL_CALL_SLEEP_AFTER_MS / 60000));
  flushRemoteLogs(600);
  if (inCall) {
#if CELL_AUDIO_BRIDGE
    stopCall();
#else
    if (callSrc == SRC_CELL) { inCall = false; callSrc = SRC_NONE; }   // 电话卡占线只是个标记，没起音频
    else stopCall();
#endif
  }
  ws.disconnect(); wsConnected = false;
  CellLink::setServerEnabled(false);   // 叫模块把服务器连接也断了（它只留网络给电话）
  WiFi.disconnect(true, true); WiFi.mode(WIFI_OFF);
  setCpuFrequencyMhz(80);              // APB 仍 80MHz，串口 921600 不受影响
  ledSet(false);
}
static void cellSleepLoop() {
  // 休眠中只做三件事：收模块状态帧、每 3 秒眨一下灯、通话结束就重启
  CellLink::loop();
  ledSet((millis() % 3000) < 60);
  if (!CellLink::present()) {   // 模块都没了（断电/线松）：没必要睡了，重启按正常流程联网
    static uint32_t lostAt = 0;
    if (!lostAt) lostAt = millis();
    if (millis() - lostAt > 15000) { LOGI(LM_SYS, "休眠中 4G 模块失联，重启重新联网"); delay(200); ESP.restart(); }
  }
  delay(20);
}
#endif

static void onCellCall(CellLink::CallState state, const char* num) {
#if !CELL_CALL_ARBITRATE
  switch (state) {
    case CellLink::CALL_RINGING:
      LOGI(LM_NET, "电话卡来电 %s（模块自己接，板子不参与）", num[0] ? num : "未知号码");
      break;
    case CellLink::CALL_ACTIVE:
      cellCallActiveSince = millis();
      if (CELL_CALL_SLEEP_AFTER_MS > 0) LOGI(LM_NET, "电话卡通话中 %s（板子照常工作；通话超过 %lu 分钟板子休眠）", num, (unsigned long)(CELL_CALL_SLEEP_AFTER_MS / 60000));
      else LOGI(LM_NET, "电话卡通话中 %s（板子照常工作，不参与）", num);
      break;
    case CellLink::CALL_IDLE:
      cellCallActiveSince = 0;
      if (cellSleeping) {
        LOGI(LM_SYS, "电话卡通话结束，板子退出休眠：重启，按记住的模式（%s）重新联网", MODE_LABELS[workMode]);
        delay(300);
        ESP.restart();
      }
      LOGI(LM_NET, "电话卡通话结束");
      break;
  }
  return;
#endif
  // 电话超时休眠的计时（两种仲裁取值共用）
  if (state == CellLink::CALL_ACTIVE) cellCallActiveSince = millis();
  if (state == CellLink::CALL_IDLE) {
    cellCallActiveSince = 0;
    if (cellSleeping) { LOGI(LM_SYS, "电话卡通话结束，板子退出休眠：重启，重新联网（4G 优先）"); delay(300); ESP.restart(); }
  }
  switch (state) {
    case CellLink::CALL_RINGING:
      if (inCall) {
        LOGI(LM_NET, "%s 中收到电话卡来电 %s，拒接（App 电话与拨号电话互斥）", stateName(), num);
        CellLink::callHangup();
      } else {
        CellLink::callAccept();   // 先回话（模块 3 秒没等到会自己接），再起音频
#if CELL_AUDIO_BRIDGE
        LOGI(LM_NET, "电话卡来电 %s，空闲，自动接听（声音走板子喇叭/麦克风，模拟桥接）", num[0] ? num : "未知号码");
        startCall(SRC_CELL);      // 开功放、音频任务切桥接模式、向服务器报忙
#else
        callSrc = SRC_CELL;
        inCall = true;
        LOGI(LM_NET, "电话卡来电 %s，空闲，叫模块接听（声音在模块侧耳机/麦克风）；向服务器报忙，App 打进来得到忙", num[0] ? num : "未知号码");
        reportState();   // 告诉服务器"忙：电话卡"，App 打进来直接 busy
#endif
      }
      break;
    case CellLink::CALL_ACTIVE:
      if (callSrc == SRC_CELL) LOGI(LM_NET, "电话卡通话已接通 %s", num);
      else LOGI(LM_NET, "电话卡通话已接通 %s（模块自行接听，板子当时%s）", num, inCall ? "正在通话" : "未表态");
      break;
    case CellLink::CALL_IDLE:
      if (callSrc == SRC_CELL) {
        LOGI(LM_NET, "电话卡通话结束");
#if CELL_AUDIO_BRIDGE
        stopCall();               // 关功放、音频任务恢复麦克风路由、向服务器报空闲
#else
        inCall = false;
        callSrc = SRC_NONE;
        reportState();
#endif
      }
      break;
  }
}

// ---------------- 蓝牙事件（由 BleLink::loop 在主循环里回调；连接/断开/MTU/订阅的日志在 ble_link 里打）----------------
static void onBleLink(bool connected) {
  bleUp = connected;
  if (connected) {
    bleInfoPending = true;   // 等手机订阅通知后再推 device_info
  } else {
    bleInfoPending = false;
    if (callSrc == SRC_BLE) { LOGI(LM_BLE, "通话中蓝牙断开，结束蓝牙通话"); stopCall(); }
  }
}
static void onBleCtrl(const char* json) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) { LOGE(LM_BLE, "收到非 JSON: %s", json); return; }
  LOGI(LM_BLE, "收到 %s", json);
  handleMessage(doc, CH_BLE);
}
static void onBleAudio(const uint8_t* pkt, size_t len) {
  if (callSrc != SRC_BLE) {
    static uint32_t stray = 0;
    if (++stray <= 3) LOGD(LM_BLE, "非蓝牙通话中收到语音帧，丢弃（%s）", stateName());
    return;
  }
  queueIncomingAudio(pkt, len);
}

// 软限幅：拐点以内原样，拐点以上按比例压缩，最后再硬夹到 int16，避免硬削顶的刺耳破音
static inline int16_t softLimit(int v) {
  int a = v < 0 ? -v : v;
  if (a > LIMITER_KNEE) a = LIMITER_KNEE + (int)((a - LIMITER_KNEE) * LIMITER_RATIO);
  if (a > 32767) a = 32767;
  return (int16_t)(v < 0 ? -a : a);
}

// 电话卡通话的模拟桥接（v21c，CELL_AUDIO_BRIDGE）：直接改 ES8388 寄存器，把 ADC 左路切到 AUX IN（模块送来的对方声音）、
// 右路留在板载麦克风；左路前级 0dB（AUX 是线路电平，24dB 会削顶），右路 +24dB（麦克风）。挂断后恢复两路都是麦克风。
// 寄存器 0x0A ADCCONTROL2：[7:6] 左路选 LIN1/LIN2，[5:4] 右路选 RIN1/RIN2；0x09 ADCCONTROL1：[7:4] 左前级，[3:0] 右前级（每档 3dB）。
#if ENABLE_CELL && CELL_AUDIO_BRIDGE
static void cellBridgeCodec(bool on) {
  auto* drv = static_cast<AudioDriverES8388Class*>(kit.board().getDriver());
  if (!drv) return;
  ES8388& es = drv->driver();
  uint8_t reg = 0;
  es.readReg(ES8388::ES8388_ADCCONTROL2, &reg);
  reg &= 0x0F;
  const uint8_t micSel = (MIC_INPUT_LINE == 1) ? 0 : 1;   // 板载麦克风在 LINE1 还是 LINE2
  const uint8_t auxSel = micSel ^ 1;                       // AUX IN 在另一路
  if (on) {
#if CELL_BRIDGE_FAR_SRC
    // 对方声音走串口，ADC 两路都留给板载麦克风（和 App 对讲一样），只把前级从 +24dB 降到 CELL_BRIDGE_MIC_PGA
    (void)auxSel;
    es.writeReg(ES8388::ES8388_ADCCONTROL1, ((CELL_BRIDGE_MIC_PGA & 0x0F) << 4) | (CELL_BRIDGE_MIC_PGA & 0x0F));
    LOGI(LM_AUDIO, "电话卡桥接：对方声音%s；麦克风(LINE%d, 前级 +%d dB) → 耳机口右声道 → 模块 PIN3，缩放 %.2f",
         CELL_BRIDGE_FAR_SRC == 2 ? "由模块 SPK+(PIN5) 直接推耳机，板子不放" : "走串口 PCM → 耳机口左声道",
         micSel + 1, CELL_BRIDGE_MIC_PGA * 3, (double)CELL_BRIDGE_TX_SCALE);
#else
    es.writeReg(ES8388::ES8388_ADCCONTROL2, reg | (auxSel << 6) | (micSel << 4));
    es.writeReg(ES8388::ES8388_ADCCONTROL1, ((CELL_BRIDGE_AUX_PGA & 0x0F) << 4) | (CELL_BRIDGE_MIC_PGA & 0x0F));
    LOGI(LM_AUDIO, "电话卡桥接：ES8388 左路 AUX IN(LINE%d, 前级 +%d dB) 右路麦克风(LINE%d, +%d dB)，麦克风送模块缩放 %.2f",
         auxSel + 1, CELL_BRIDGE_AUX_PGA * 3, micSel + 1, CELL_BRIDGE_MIC_PGA * 3, (double)CELL_BRIDGE_TX_SCALE);
#endif
  } else {
    es.writeReg(ES8388::ES8388_ADCCONTROL2, reg | (micSel << 6) | (micSel << 4));
    kit.setInputVolume(1.0f);
    LOGI(LM_AUDIO, "电话卡桥接结束：ES8388 两路恢复麦克风");
  }
}
#endif

// ---------------- 音频任务（独立 FreeRTOS 任务）----------------
// 每轮：读 60ms 麦克风(立体声) -> 混成单声道 -> ADPCM -> txQueue
//       从 rxQueue 取一帧(或静音) -> 扩成立体声 -> 写喇叭
// 电话卡桥接（callSrc == SRC_CELL 且 CELL_AUDIO_BRIDGE）：左路 = 对方声音（模块→AUX IN）直接当"远端一帧"，右路 = 麦克风；
//       处理后左声道出喇叭、右声道出耳机口送模块 MIC，不走 ADPCM/队列。
static void audioTask(void*) {
  // 工作缓冲放堆上（约 7KB）：只有对讲模式才起这个任务，不再用 static 数组把音箱模式的内存也占着
  struct Bufs {
    int16_t stereoIn[ADPCM_SAMPLES_PER_FRAME * 2];
    int16_t stereoOut[ADPCM_SAMPLES_PER_FRAME * 2];
    int16_t mono[ADPCM_SAMPLES_PER_FRAME];
    int16_t micMono[ADPCM_SAMPLES_PER_FRAME];
    int16_t farMono[ADPCM_SAMPLES_PER_FRAME];
    uint8_t pkt[ADPCM_PACKET_BYTES];
  };
  Bufs* b = (Bufs*)malloc(sizeof(Bufs));
  if (!b) { LOGE(LM_AUDIO, "音频任务缓冲分配失败（%u 字节）", (unsigned)sizeof(Bufs)); vTaskDelete(nullptr); return; }
  int16_t* stereoIn  = b->stereoIn;
  int16_t* stereoOut = b->stereoOut;
  int16_t* mono      = b->mono;
  int16_t* micMono   = b->micMono;
  int16_t* farMono   = b->farMono;
  uint8_t* pkt       = b->pkt;
  bool playReady = false;
  int  emptyStreak = 0;
  uint32_t farActiveUntil = 0;   // 远端(手机)语音持续到这个时刻，其间抑制本地麦克风
  int  lastFarLevel = 0;
  float agcGain = 1.0f;          // 麦克风匀化增益（0.5~2）
  float micNoise = 150, farNoise = 150;   // 自适应底噪估计（平均振幅）
  float micGate = 1.0f, farGate = 1.0f;   // 噪声门当前开度（平滑，避免忽开忽关）
  float prevMicGain = 0, prevFarGain = 0; // 上一帧末尾的总增益，用于帧内平滑过渡
  float hpPrevIn = 0, hpPrevOut = 0, lpState = 0;   // 滤波器状态
  bool dacMuted = false; int farQuietFrames = 0;    // 远端持续安静时把 DAC 硬件静音，切掉模拟本底噪声
  bool bridgeCfgd = false;                          // 电话卡桥接：ES8388 已切成"左 AUX / 右麦克风"

  for (;;) {
#if ENABLE_CELL && CELL_AUDIO_BRIDGE
    const bool bridge = inCall && callSrc == SRC_CELL;
    if (bridge != bridgeCfgd) { cellBridgeCodec(bridge); bridgeCfgd = bridge; }
#else
    const bool bridge = false;
#endif
    if (!inCall || (callSrc == SRC_CELL && !bridge)) {   // 空闲；或电话卡通话声音走模块（不桥接），板子音频链不动
      playReady = false; emptyStreak = 0; farActiveUntil = 0; agcGain = 1.0f; micGate = farGate = 1.0f;
      prevMicGain = prevFarGain = 0; hpPrevIn = hpPrevOut = lpState = 0; farQuietFrames = 0;
      if (dacMuted) { kit.setMute(false); dacMuted = false; }
      // 有排队的语音提示且真的空闲（不是"电话卡通话声音走模块"的那种空闲）：放一句
      const VoiceClip* vc = pendingVoice;
      if (vc && !inCall) { pendingVoice = nullptr; voicePlayNow(*vc); }
      vTaskDelay(pdMS_TO_TICKS(50)); continue;
    }

    // ---- 采集（立体声）----
    size_t need = sizeof(b->stereoIn), got = 0;
    while (got < need && inCall) {
      size_t n = kit.readBytes((uint8_t*)stereoIn + got, need - got);
      if (n == 0) vTaskDelay(1);
      got += n;
    }
    if (!inCall) continue;
    long micSum = 0;
    bool bridgeHave = true;   // 桥接模式这一帧有没有对方声音
    if (bridge) {
      uint32_t fp = 0, mp = 0, clip = 0; long fs = 0;
#if CELL_BRIDGE_FAR_SRC == 2
      // 对方声音由模块 SPK+ 直接推耳机，板子不管；只采麦克风（左右板载麦克风混单声道）送模块
      bridgeHave = false;
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
        int v = ((int)stereoIn[2 * i] + (int)stereoIn[2 * i + 1]) / 2;
        micMono[i] = (int16_t)v;
        uint32_t ma = labs(v); micSum += ma; if (ma > mp) mp = ma;
      }
#elif CELL_BRIDGE_FAR_SRC == 1
      // 对方声音来自串口 PCM 环形缓冲；麦克风 = 左右板载麦克风混单声道（和 App 对讲一样）
      size_t avail = farAvail();
      if (!playReady && avail >= CELL_FAR_PREBUF) playReady = true;
      if (playReady && avail >= CELL_FAR_TRIM_AT) { farTail = (farTail + ADPCM_SAMPLES_PER_FRAME) % FAR_RING; avail -= ADPCM_SAMPLES_PER_FRAME; }  // 追时钟
      if (playReady && avail >= (size_t)ADPCM_SAMPLES_PER_FRAME) {
        for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) { farMono[i] = farRing[farTail]; farTail = (farTail + 1) % FAR_RING; }
      } else {
        bridgeHave = false;              // 下面公共代码会补静音、累计 emptyStreak，断流 600ms 后重新预缓冲
        if (playReady) farUnder++;
      }
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
        int v = ((int)stereoIn[2 * i] + (int)stereoIn[2 * i + 1]) / 2;
        micMono[i] = (int16_t)v;
        uint32_t ma = labs(v); micSum += ma; if (ma > mp) mp = ma;
        if (bridgeHave) { uint32_t fa = labs(farMono[i]); fs += fa; if (fa > fp) fp = fa; if (fa > 32000) clip++; }
      }
#else
      // 对方声音 = ADC 左路（LINEIN ← 模块 SPK+），麦克风 = ADC 右路
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
        farMono[i] = stereoIn[2 * i];
        micMono[i] = stereoIn[2 * i + 1];
        uint32_t fa = labs(farMono[i]), ma = labs(micMono[i]);
        micSum += ma; fs += fa;
        if (fa > fp) fp = fa; if (ma > mp) mp = ma; if (fa > 32000) clip++;
      }
#endif
      bstat.frames++; bstat.farSum += fs / ADPCM_SAMPLES_PER_FRAME; bstat.micSum += micSum / ADPCM_SAMPLES_PER_FRAME;
      if (fp > bstat.farPeak) bstat.farPeak = fp; if (mp > bstat.micPeak) bstat.micPeak = mp; bstat.farClip += clip;
      if (bridgeHave) audioRx++;
      (void)fs; (void)fp; (void)clip;
    } else {
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
        int v = ((int)stereoIn[2 * i] + (int)stereoIn[2 * i + 1]) / 2;   // 原始混单声道
        micMono[i] = (int16_t)v;
        micSum += labs(v);
      }
    }
    int micLevel = (int)(micSum / ADPCM_SAMPLES_PER_FRAME);

    // ---- 取远端一帧、放到喇叭 ----
    bool have = bridgeHave;
    if (!bridge) {
      UBaseType_t waiting = uxQueueMessagesWaiting(rxQueue);
      if (!playReady && waiting >= JITTER_PREBUFFER) playReady = true;
      if (playReady && waiting >= JITTER_TRIM_AT) xQueueReceive(rxQueue, farMono, 0);  // 时钟纠偏
      have = playReady && xQueueReceive(rxQueue, farMono, 0) == pdTRUE;
    }
    uint32_t now = millis();
    if (have) {
      emptyStreak = 0;
      long farSum = 0;
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) farSum += labs(farMono[i]);
      int farLevel = (int)(farSum / ADPCM_SAMPLES_PER_FRAME);
      // 远端噪声门：手机那头没人说话时压掉它的底噪
      if (farLevel < farNoise) farNoise = farNoise * 0.8f + farLevel * 0.2f; else farNoise += (farLevel - farNoise) * 0.01f;
      bool farSpeech = farLevel > farNoise * GATE_SPEECH_RATIO + GATE_SPEECH_OFFSET;
      if (bridge && farSpeech) bstat.farSpeechFrames++;
      // 远端有声(自适应判定，或高于固定阈值)就认为对方在说话 -> 之后一段时间压掉本地麦克风，切断回路
      if (farSpeech || farLevel > ECHO_FAR_THRESHOLD) { farActiveUntil = now + ECHO_HANGOVER_MS; lastFarLevel = farLevel; }
      float farTarget = farSpeech ? 1.0f : FAR_GATE_ATTEN;
      farGate += (farTarget - farGate) * (farTarget > farGate ? 0.6f : 0.3f);
      // 远端安静超过 DAC_MUTE_AFTER_FRAMES 帧 -> DAC 硬件静音；一有声音立刻解除（此时数字信号从 0 起 ramp，无咔哒）
      // 桥接模式不做硬件静音：右声道还在给模块送麦克风信号，静音会把它一起掐掉
      if (farSpeech) { farQuietFrames = 0; if (dacMuted) { kit.setMute(false); dacMuted = false; } }
      else if (!bridge && !dacMuted && ++farQuietFrames >= DAC_MUTE_AFTER_FRAMES && farGate < 0.02f) { kit.setMute(true); dacMuted = true; }
      // 增益在一帧内从上一帧的值线性过渡到新值，避免帧边界处波形跳变产生"咔哒"声
      float gEnd = speakerGain * farGate, gStep = (gEnd - prevFarGain) / ADPCM_SAMPLES_PER_FRAME, g = prevFarGain;
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++, g += gStep) {
        int16_t s = softLimit((int)(farMono[i] * g));
        stereoOut[2 * i] = stereoOut[2 * i + 1] = s;   // 桥接时右声道稍后会被麦克风信号覆盖
      }
      prevFarGain = gEnd;
    } else {
      memset(stereoOut, 0, sizeof(b->stereoOut));
      prevFarGain = 0;
      if (playReady && ++emptyStreak > 10) playReady = false;   // 对端停了 600ms，重新预缓冲
    }
    if (!bridge) kit.write((uint8_t*)stereoOut, sizeof(b->stereoOut));   // 桥接模式等右声道填好再一起写

    // ---- 回声抑制：远端说话时压掉麦克风，切断"喇叭→麦克风"回声 ----
#if ENABLE_ECHO_SUPPRESS
    bool farActive = now < farActiveUntil;
    // 本地声音明显盖过远端时允许插话（打断）
    bool breakIn = micLevel > ECHO_FAR_THRESHOLD && micLevel > lastFarLevel * ECHO_BREAKIN_RATIO;
    float micScale = (farActive && !breakIn) ? ECHO_MIC_ATTEN : 1.0f;
#else
    float micScale = 1.0f;
#endif
    // ---- 麦克风噪声门：没人说话时压掉底噪（"呲呲"声的来源）----
    if (micLevel < micNoise) micNoise = micNoise * 0.8f + micLevel * 0.2f; else micNoise += (micLevel - micNoise) * 0.01f;
    bool micSpeech = micLevel > micNoise * GATE_SPEECH_RATIO + GATE_SPEECH_OFFSET;
    float gateTarget = micSpeech ? 1.0f : GATE_ATTEN;
    micGate += (gateTarget - micGate) * (gateTarget > micGate ? 0.6f : 0.3f);

    // ---- 响度：基础增益由 App 咪头音量决定，AGC 只做 0.5~2 倍的匀化 ----
    float baseGain = 1.0f + micGain * (MIC_BASE_GAIN_MAX - 1.0f);
    if (micSpeech && micScale > 0.5f) {
      float desired = MIC_LEVEL_TARGET / (micLevel * baseGain);
      if (desired < MIC_AGC_MIN) desired = MIC_AGC_MIN;
      if (desired > MIC_AGC_MAX) desired = MIC_AGC_MAX;
      if (desired < agcGain) agcGain = desired;                              // 太响立刻收，防破音
      else                   agcGain += (desired - agcGain) * MIC_AGC_SMOOTH;
    }
    // 电话带宽滤波（去 150Hz 以下嗡嗡/直流，去 3.4kHz 以上沙沙），增益在帧内平滑过渡
    float micEnd = baseGain * agcGain * micGate * micScale;
    float mStep = (micEnd - prevMicGain) / ADPCM_SAMPLES_PER_FRAME, mg = prevMicGain;
    for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++, mg += mStep) {
      float x = micMono[i];
      float hp = x - hpPrevIn + HPF_COEF * hpPrevOut;     // 一阶高通
      hpPrevIn = x; hpPrevOut = hp;
      lpState += LPF_COEF * (hp - lpState);               // 一阶低通
      micMono[i] = softLimit((int)(lpState * mg));
    }
    prevMicGain = micEnd;
    if (bridge) {
      // 麦克风处理结果缩小后放右声道 → 耳机口右声道 → 模块 MIC 口；左声道是对方声音 → 喇叭（L 喇叭座）
      uint32_t tp = 0; long ts = 0;
      for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
        int16_t o = (int16_t)(micMono[i] * CELL_BRIDGE_TX_SCALE);
        stereoOut[2 * i + 1] = o;
        uint32_t a = labs(o); ts += a; if (a > tp) tp = a;
      }
      bstat.txSum += ts / ADPCM_SAMPLES_PER_FRAME; if (tp > bstat.txPeak) bstat.txPeak = tp;
      if (micSpeech) bstat.micSpeechFrames++;
      if (micScale < 0.5f) bstat.micSuppFrames++;
      bstat.agc = agcGain; bstat.farNoise = farNoise; bstat.micNoise = micNoise;
      kit.write((uint8_t*)stereoOut, sizeof(b->stereoOut));
      audioTx++;
      continue;
    }
    encoder.encodeFrame(micMono, pkt);
    if (xQueueSend(txQueue, pkt, 0) != pdTRUE) {
      uint8_t drop[ADPCM_PACKET_BYTES];
      xQueueReceive(txQueue, drop, 0);
      xQueueSend(txQueue, pkt, 0);
    }
  }
}

// ---------------- WiFi ----------------
// 路由器偶尔会拒绝刚重启的设备（Association refused），所以失败后隔几秒重试几次再放弃
static bool tryConnect(const String& ssid, const String& pass, int retries = WIFI_CONNECT_RETRIES) {
  if (ssid.isEmpty()) return false;
  ledUse(PIN_LED_RED);   // 连 WiFi 期间红灯慢闪
  for (int attempt = 1; attempt <= retries; attempt++) {
    LOGI(LM_NET, "连接 WiFi \"%s\" ...（第 %d/%d 次）", ssid.c_str(), attempt, retries);
    // 彻底关掉射频再开，清掉上一次残留的关联状态——针对部分路由器的
    // "Association refused too many times, max allowed 1" 报错
    WiFi.persistent(false);
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_OFF);
    delay(400);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    uint32_t t0 = millis();
    while (millis() - t0 < WIFI_CONNECT_TIMEOUT_MS) {
      wl_status_t st = WiFi.status();
      if (st == WL_CONNECTED) {
        LOGI(LM_NET, "WiFi 已连接，IP %s，信号 %d dBm，信道 %d", WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
        voiceRequest(VOICE_WIFI);
        return true;
      }
      if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) { LOGD(LM_NET, "WiFi 状态 %d，提前结束本次等待", (int)st); break; }   // 明确失败，不用等满超时
      ledSet(millis() / 500 % 2);
      BleLink::loop();   // 连 WiFi 期间也处理蓝牙事件（此时不会开始通话，但能回 device_info）
      CellLink::loop();  // 4G 模块的状态帧也别积压
      delay(50);
    }
    LOGI(LM_NET, "本次连接失败（状态 %d）", (int)WiFi.status());
    if (attempt < retries) delay(WIFI_RETRY_GAP_MS);
  }
  return false;
}

// ---- 记住的 WiFi 列表（v28）：NVS 键 w0s/w0p … w{N-1}s/w{N-1}p，下标 0 = 最近用过的；wifi_n = 组数 ----
// 内置预存 WIFI_SSID 不进这个表（它在固件里，永远第一个试）。
static int wifiSavedCount() { int n = prefs.getInt("wifi_n", 0); return n < 0 ? 0 : n > WIFI_SAVED_MAX ? WIFI_SAVED_MAX : n; }
static String wifiSavedSsid(int i) { char k[8]; snprintf(k, sizeof(k), "w%ds", i); return prefs.getString(k, ""); }
static String wifiSavedPass(int i) { char k[8]; snprintf(k, sizeof(k), "w%dp", i); return prefs.getString(k, ""); }
static void   wifiSavedPut(int i, const String& s, const String& p) {
  char k[8]; snprintf(k, sizeof(k), "w%ds", i); prefs.putString(k, s);
  snprintf(k, sizeof(k), "w%dp", i); prefs.putString(k, p);
}
// 把一组放到最前面（已有就更新密码并上移，没有就插入，超过 WIFI_SAVED_MAX 挤掉最后一组）
static void wifiRemember(const String& ssid, const String& pass) {
  if (ssid.isEmpty()) return;
  int n = wifiSavedCount();
  String s[WIFI_SAVED_MAX], p[WIFI_SAVED_MAX];
  int m = 0;
  for (int i = 0; i < n && m < WIFI_SAVED_MAX; i++) {
    String si = wifiSavedSsid(i);
    if (si.isEmpty() || si == ssid) continue;   // 去掉空的和同名的（同名的会以新密码插到最前）
    s[m] = si; p[m] = wifiSavedPass(i); m++;
  }
  if (m == WIFI_SAVED_MAX) m--;                // 满了：最后一组挤掉
  for (int i = m; i > 0; i--) { s[i] = s[i - 1]; p[i] = p[i - 1]; }
  s[0] = ssid; p[0] = pass; m++;
  for (int i = 0; i < m; i++) wifiSavedPut(i, s[i], p[i]);
  prefs.putInt("wifi_n", m);
  LOGI(LM_NET, "记住 WiFi \"%s\"（现共 %d 组，上限 %d；预存 \"%s\" 不占名额）", ssid.c_str(), m, WIFI_SAVED_MAX, WIFI_SSID);
}
// v27 及以前只存一组在 ssid/pass 两个键里：开机搬进列表，搬完删掉旧键
static void wifiMigrateLegacy() {
  String s = prefs.getString("ssid", "");
  if (s.isEmpty()) return;
  wifiRemember(s, prefs.getString("pass", ""));
  prefs.remove("ssid"); prefs.remove("pass");
  LOGI(LM_NET, "旧版单组 WiFi \"%s\" 已并入列表", s.c_str());
}
static void wifiLogSaved() {
  int n = wifiSavedCount();
  String all;
  for (int i = 0; i < n; i++) { if (i) all += "、"; all += wifiSavedSsid(i); }
  LOGI(LM_NET, "WiFi 预存 \"%s\"；记住的 %d 组%s%s", WIFI_SSID, n, n ? "：" : "", all.c_str());
}

// 按中国规则用 1~13 信道（v28.3）：SDK 默认"世界安全"只主动扫 1~11，国内路由器自动选到 12/13 信道时可能扫不到、连不上
static void wifiCountryCN() {
  esp_err_t e = esp_wifi_set_country_code("CN", true);
  if (e != ESP_OK) LOGE(LM_NET, "设置 WiFi 国家码 CN 失败 %d（只扫 1~11 信道）", (int)e);
}

// 连 WiFi：先扫一遍周围，按"预存 → 记住的（最近用过的优先）"顺序只试扫得到的；一个都没扫到就只试预存（隐藏 SSID 兜底）。
// 成功返回 true 并把连上的那组提到最前；失败不开配网。
static bool connectWiFi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  delay(100);
  wifiCountryCN();
  int found = WiFi.scanNetworks(false, true, false, 300);   // 隐藏网络也计入（SSID 为空，不会误配对，只影响诊断行）
  auto visible = [&](const String& ssid) {
    if (found <= 0) return true;                // 扫描失败/没结果：不筛，都试
    for (int i = 0; i < found; i++) if (WiFi.SSID(i) == ssid) return true;
    return false;
  };
  int n = wifiSavedCount();
  String cand;
  if (WIFI_SSID[0]) cand += (visible(WIFI_SSID) ? "[预存]" : "[预存·未扫到]") + String(WIFI_SSID) + " ";
  for (int i = 0; i < n; i++) { String s = wifiSavedSsid(i); if (!s.isEmpty()) cand += (visible(s) ? "" : "(未扫到)") + s + " "; }
  LOGI(LM_NET, "扫到 %d 个 WiFi，候选：%s", found < 0 ? 0 : found, cand.c_str());
  if (WIFI_SSID[0] && found > 0 && !visible(WIFI_SSID)) {
    // 预存没扫到：把扫到的名字按信号强弱列出来（分几行，每行不超日志上限），方便对比是不是名字差一个字符 / 只开了 5G / 隐藏了
    String line = "预存 \"" + String(WIFI_SSID) + "\" 未扫到，周围 2.4G 有：";
    int shown = 0;
    for (int i = 0; i < found; i++) {
      String s = WiFi.SSID(i);
      String item = (s.isEmpty() ? String("<隐藏>") : s) + "(" + String(WiFi.RSSI(i)) + "/信道" + String(WiFi.channel(i)) + ") ";
      if (line.length() + item.length() > 150) { LOGI(LM_NET, "%s", line.c_str()); line = "  "; }
      line += item;
      shown++;
    }
    if (line.length() > 2) LOGI(LM_NET, "%s", line.c_str());
    (void)shown;
  }

  bool ok = false;
  bool anyVisible = false;
  if (WIFI_SSID[0] && visible(WIFI_SSID)) { anyVisible = true; ok = tryConnect(WIFI_SSID, WIFI_PASSWORD); }
  else if (WIFI_PRESET_BLIND_HIDDEN && WIFI_SSID[0] && found > 0) {
    // 预存没扫到但周围有隐藏网络（v28.4）：iPhone 热点不停在"个人热点"页面时就不广播名字，但连过的设备报名字仍能连上。
    // 只试 1 次（最多 15 秒），免得客户现场没预存时每次开机白等太久
    int hidden = 0;
    for (int i = 0; i < found; i++) if (WiFi.SSID(i).isEmpty()) hidden++;
    if (hidden > 0) {
      LOGI(LM_NET, "预存 \"%s\" 未扫到，但周围有 %d 个隐藏网络（手机热点不在热点页面时就是这样），报名字盲连一次", WIFI_SSID, hidden);
      ok = tryConnect(WIFI_SSID, WIFI_PASSWORD, 1);
    }
  }
  for (int i = 0; !ok && i < n; i++) {
    String s = wifiSavedSsid(i);
    if (s.isEmpty() || !visible(s)) continue;
    anyVisible = true;
    if (tryConnect(s, wifiSavedPass(i))) { ok = true; if (i > 0) wifiRemember(s, wifiSavedPass(i)); }
  }
  if (!ok && !anyVisible && WIFI_SSID[0]) {   // 什么都没扫到：预存可能是隐藏网络，盲连一次
    LOGI(LM_NET, "周围没扫到任何已知 WiFi，盲连预存 \"%s\" 一次", WIFI_SSID);
    ok = tryConnect(WIFI_SSID, WIFI_PASSWORD);
  }
  WiFi.scanDelete();
  return ok;
}

// "WiFi 无用"看守（v28.6）：走 WiFi、WiFi 显示已连，但连不上服务器超过 WIFI_DEAD_MS（路由器/热点没上网、被限速、DNS 坏……）
// → 当作没网：每 WIFI_DEAD_SCAN_MS 异步扫一次，预存优先、再记住的其他几组，扫到就换过去；4G 模块有网走原有逻辑切 4G；
// 都没有就继续重试服务器，每分钟报一次。网络正常（服务器连着）时什么都不做，不切来切去。
static void wifiDeadWatch() {
  static uint32_t deadSince = 0, lastScan = 0, lastSaid = 0, checks = 0;
  static bool scanning = false, announced = false;
  if (WIFI_DEAD_MS <= 0) return;
  bool wifiUp = via == VIA_WIFI && WiFi.status() == WL_CONNECTED && !portalMode;
  if (!wifiUp || wsConnected || inCall || callSrc != SRC_NONE) {
    if (scanning) { WiFi.scanDelete(); scanning = false; }
    deadSince = 0; announced = false; checks = 0;
    return;
  }
  uint32_t now = millis();
  if (!deadSince) { deadSince = now; return; }
  if (now - deadSince < (uint32_t)WIFI_DEAD_MS) return;
  String cur = WiFi.SSID();
  if (!announced) {
    announced = true; lastSaid = now; lastScan = 0;
    LOGI(LM_NET, "WiFi \"%s\" 连着但 %d 秒连不上服务器（这个 WiFi 可能没上网），当作没网：每 %d 秒找别的已知 WiFi，4G 模块有网也切",
         cur.c_str(), WIFI_DEAD_MS / 1000, WIFI_DEAD_SCAN_MS / 1000);
  }
  if (!scanning) {
    if (now - lastScan < (uint32_t)WIFI_DEAD_SCAN_MS) return;
    lastScan = now;
    WiFi.scanNetworks(true, false, false, 120);
    scanning = true;
    return;
  }
  int found = WiFi.scanComplete();
  if (found == WIFI_SCAN_RUNNING) return;
  scanning = false;
  checks++;
  // 候选：预存（不是当前这组）→ 记住的（不是当前这组，最近用过的优先），取第一个扫得到的
  String pick, pass;
  auto seen = [&](const String& s) { for (int i = 0; i < found; i++) if (WiFi.SSID(i) == s) return true; return false; };
  if (WIFI_SSID[0] && cur != WIFI_SSID && seen(WIFI_SSID)) { pick = WIFI_SSID; pass = WIFI_PASSWORD; }
  for (int i = 0, n = wifiSavedCount(); pick.isEmpty() && i < n; i++) {
    String s = wifiSavedSsid(i);
    if (!s.isEmpty() && s != cur && seen(s)) { pick = s; pass = wifiSavedPass(i); }
  }
  WiFi.scanDelete();
  if (pick.isEmpty()) {
    if (now - lastSaid >= 60000) { lastSaid = now; LOGI(LM_NET, "WiFi \"%s\" 仍连不上服务器，周围没有别的已知 WiFi（已扫 %lu 次），继续重试服务器", cur.c_str(), (unsigned long)checks); }
    return;
  }
  LOGI(LM_NET, "WiFi \"%s\" 没网，换 \"%s\"", cur.c_str(), pick.c_str());
  ws.disconnect(); wsConnected = false;
  bool ok = tryConnect(pick, pass, 1);
  if (ok && pick != WIFI_SSID) wifiRemember(pick, pass);
  if (!ok) { LOGI(LM_NET, "\"%s\" 没连上，回到 \"%s\"", pick.c_str(), cur.c_str()); connectWiFi(); }   // 再失败留给"WiFi 掉线"路径
  if (WiFi.status() == WL_CONNECTED) ws.begin(WS_HOST, WS_PORT, WS_PATH);
  deadSince = 0; announced = false; checks = 0;   // 换了网重新计时：新的也不通，30 秒后再找
}

// 扫描结果里有没有我们认识的 WiFi（预存或记住的）。scanComplete() >= 0 时调用
static bool knownWifiInScan(int found, String& which) {
  for (int i = 0; i < found; i++) {
    String s = WiFi.SSID(i);
    if (s.isEmpty()) continue;
    if (WIFI_SSID[0] && s == WIFI_SSID) { which = s; return true; }
    for (int k = 0, n = wifiSavedCount(); k < n; k++) if (s == wifiSavedSsid(k)) { which = s; return true; }
  }
  return false;
}

// 没网时开热点配网，但不死等（v28.1）：
//   - 热点一直开着，手机随时能连上配 WiFi；
//   - 4G 模块一有回应立刻走 4G（App 指定只 WiFi 时不看模块）；
//   - 每 NONET_WIFI_SCAN_MS 后台扫一次，扫到预存 / 记住的 WiFi 就关热点去连，连不上再把热点开回来；
//   - 连续 NONET_RESTART_MIN 分钟什么都没有，重启一次自愈。
// 返回 = 已经有网（走 WiFi 配好/连上，或已 useCellLink），由调用方决定后续；4G 情况这里已经 useCellLink 并返回 true
static bool cellTookOver = false;   // startPortal 里因为模块回应而切了 4G（调用方据此跳过 useWifiLink）
static void startPortal() {
  String apName = String("XinSheng-") + DEVICE_ID;
  LOGI(LM_NET, "没网：开热点 \"%s\"（手机连上后浏览器打开 192.168.4.1 配 WiFi）；同时每 %d 秒扫一次预存/记住的 WiFi%s，%d 分钟都没有则重启",
       apName.c_str(), NONET_WIFI_SCAN_MS / 1000, wifiOnly() ? "" : "、并盯着 4G 模块", NONET_RESTART_MIN);
  portalMode = true;
  cellTookOver = false;
  uint32_t tStart = millis();
  while (true) {
    WiFiManager wm;
    wm.setConfigPortalBlocking(false);
    wm.setConfigPortalTimeout(0);
    wm.setTitle("心声设备配网");
    wm.setConnectTimeout(20);
    wm.startConfigPortal(apName.c_str());
    uint32_t lastScan = millis() - NONET_WIFI_SCAN_MS + 3000;   // 热点起来 3 秒后先扫一次
    bool scanning = false;
    String hit;
    enum { W_NONE, W_PORTAL_OK, W_KNOWN, W_CELL, W_RESTART } why = W_NONE;
    while (why == W_NONE) {
      if (wm.process() && WiFi.status() == WL_CONNECTED) { why = W_PORTAL_OK; break; }   // 手机在网页里配好了
      CellLink::loop(); BleLink::loop();
      if (!wifiOnly() && CellLink::present()) { why = W_CELL; break; }
      uint32_t now = millis();
      if (!scanning && now - lastScan >= (uint32_t)NONET_WIFI_SCAN_MS) { wifiCountryCN(); WiFi.scanNetworks(true, false, false, 300); scanning = true; lastScan = now; }
      if (scanning) {
        int found = WiFi.scanComplete();
        if (found >= 0) { scanning = false; if (knownWifiInScan(found, hit)) why = W_KNOWN; WiFi.scanDelete(); }
        else if (found == WIFI_SCAN_FAILED) scanning = false;
      }
      if (now - tStart > (uint32_t)NONET_RESTART_MIN * 60000UL) why = W_RESTART;
      ledSet(now / 1000 % 2);
      delay(20);
    }
    if (why == W_PORTAL_OK) {
      portalMode = false;
      if (WiFi.SSID() != WIFI_SSID) wifiRemember(WiFi.SSID(), WiFi.psk());   // 预存的不占名额
      LOGI(LM_NET, "配网成功，已保存 \"%s\"，IP %s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      voiceRequest(VOICE_WIFI);
      return;
    }
    wm.stopConfigPortal();
    if (why == W_CELL) {
      portalMode = false;
      LOGI(LM_NET, "没网等待中 4G 模块回应了，关热点走 4G");
      WiFi.softAPdisconnect(true);
      useCellLink();
      cellTookOver = true;
      return;
    }
    if (why == W_RESTART) { LOGE(LM_NET, "没网 %d 分钟（热点无人配、扫不到已知 WiFi、模块无回应），重启自愈", NONET_RESTART_MIN); delay(500); ESP.restart(); }
    // W_KNOWN：扫到认识的 WiFi，关热点去连
    LOGI(LM_NET, "没网等待中扫到已知 WiFi \"%s\"，关热点去连", hit.c_str());
    WiFi.softAPdisconnect(true);
    if (connectWiFi()) { portalMode = false; return; }
    LOGI(LM_NET, "没连上，重新开热点继续等");
  }
}

// ---------------- 网络链路选择（WiFi / 4G）----------------
#if ENABLE_CELL
// 对讲模式下串口一直开着（含 wifi 策略）：走 WiFi 时模块不连服务器，但还要靠它做电话卡互斥 / 电话超时休眠
static bool cellEnabled() { return true; }
#else
static bool cellEnabled() { return false; }
#endif

// 等 4G 模块回应（开机时它比板子慢：上电到 Lua 跑起来约 5~10 秒）
static bool waitCellPresent(uint32_t maxMs) {
  if (!cellEnabled()) return false;
  ledUse(PIN_LED_BLUE);
  uint32_t t0 = millis();
  if (!CellLink::present()) LOGI(LM_NET, "等 4G 模块回应（最多 %lu 秒）...", (unsigned long)(maxMs / 1000));
  while (!CellLink::present() && millis() - t0 < maxMs) { CellLink::loop(); ledSet(millis() / 250 % 2); delay(20); }
  return CellLink::present();
}

// 切到 WiFi 链路：起自己的 WebSocket；模块那条 WebSocket 叫它断开，免得服务器上同一设备两条连接
static void useWifiLink() {
  if (via == VIA_CELL && CellLink::wsUp()) onServerDisconnected();
  if (cellEnabled()) CellLink::setServerEnabled(false);   // 模块在或不在都记下来：它上线时随配置一起收到"别连服务器"
  via = VIA_WIFI;
  ledUse(PIN_LED_RED);
  wsConnected = false;
  ws.begin(WS_HOST, WS_PORT, WS_PATH);
  ws.onEvent(onWsEvent);
  ws.setReconnectInterval(3000);
  ws.enableHeartbeat(20000, 5000, 2);
  LOGI(LM_NET, "服务器链路：WiFi（红灯）%s", wifiOnly() ? "，App 已手动指定只用 WiFi" : "，4G 模块一有网就切回 4G");
}

// 切到 4G 链路：关掉 WiFi（省内存、省电），让模块去连服务器
static bool cellVoiceDone = false;   // 本次走 4G 链路是否已说过"4G 已连接"（模块报有网时说；loop 里检查）
static void useCellLink() {
  if (via == VIA_WIFI) { ws.disconnect(); if (wsConnected) onServerDisconnected(); wsConnected = false; }
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
  via = VIA_CELL;
  cellVoiceDone = false;
  ledUse(PIN_LED_BLUE);
  CellLink::setServerEnabled(true);
  LOGI(LM_NET, "服务器链路：4G 模块（蓝灯），WiFi 已关；模块掉了/一直没网才退回 WiFi");
  if (CellLink::wsUp()) onServerConnected();   // 模块早就连着服务器了（比如 WiFi 掉线切过来）：直接注册
}

// 开机选链路（v24：4G 优先）：先等模块，有就 4G；没有（或 App 指定只 WiFi）连 WiFi；WiFi 也不行再看一眼模块；都没有开配网热点
static void bringUpNetwork() {
  if (!wifiOnly() && waitCellPresent(CELL_BOOT_WAIT_MS)) { LOGI(LM_NET, "有 4G 模块，4G 优先"); useCellLink(); return; }
  if (wifiOnly()) LOGI(LM_NET, "App 已手动切到 WiFi：不走 4G（App 点\"切换 4G\"恢复 4G 优先）");
  else            LOGI(LM_NET, "没等到 4G 模块，改连 WiFi");
  ledUse(PIN_LED_RED);
  if (connectWiFi()) { useWifiLink(); return; }
  if (!wifiOnly() && waitCellPresent(5000)) { LOGI(LM_NET, "WiFi 连不上，4G 模块回应了，走 4G"); useCellLink(); return; }
  startPortal();          // 边开热点边等：配好 / 扫到已知 WiFi 连上 → 返回后走 WiFi；模块回应 → 里面已切 4G
  if (!cellTookOver) useWifiLink();
}

// ---------------- ADPCM 自检：与 App 端参考实现(tools/adpcm-ref.js)的指纹比对 ----------------
// 440Hz/幅度 8000 的正弦从索引 0 起编，参考实现结果：251 字节校验和 26600，
// 首帧最大误差 7618（起步阶段固有的追踪滞后），第 40 采样之后最大误差 404。
static void adpcmSelfTest() {
  int16_t src[ADPCM_SAMPLES_PER_FRAME], dst[ADPCM_SAMPLES_PER_FRAME];   // 栈上约 2KB，只在开机跑一次
  uint8_t pkt[ADPCM_PACKET_BYTES];
  for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) src[i] = (int16_t)(8000.0 * sin(2 * PI * 440.0 * i / 8000.0));
  AdpcmCodec enc, dec;
  enc.reset();
  enc.encodeFrame(src, pkt);
  bool ok = dec.decodeFrame(pkt, sizeof(pkt), dst);
  long maxErr = 0, tailErr = 0;
  unsigned sum = 0;
  for (int i = 0; i < ADPCM_SAMPLES_PER_FRAME; i++) {
    long e = labs((long)src[i] - dst[i]);
    if (e > maxErr) maxErr = e;
    if (i >= 40 && e > tailErr) tailErr = e;
  }
  for (int i = 0; i < ADPCM_PACKET_BYTES; i++) sum = (sum + pkt[i]) & 0xFFFF;
  bool match = ok && sum == 26600 && maxErr == 7618 && tailErr == 404;
  if (match) LOGI(LM_AUDIO, "自检 ADPCM OK，与 App 端逐位一致（校验和 %u，误差 %ld/%ld）", sum, maxErr, tailErr);
  else       LOGE(LM_AUDIO, "自检 ADPCM 异常，与 App 端不一致（校验和 %u，误差 %ld/%ld；参考 26600，7618/404）", sum, maxErr, tailErr);
}

static void logHeap(const char* tag) {
  LOGI(LM_SYS, "内存 %s：空闲 %u，内部空闲 %u，最大连续块 %u", tag,
       (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)ESP.getMaxAllocHeap());
}

// ---------------- 蓝牙音箱模式（与对讲模式互斥；不起 WiFi / 服务器 / 音频任务）----------------
#if ENABLE_BT_SPEAKER
static bool btPaOn = false;   // 音箱模式功放当前状态（切音频路径重建音频板后要重新设一次）

// 音箱模式的音频板有两条路径，按需重建（内存不够同时开大缓冲的收+发，见 config.h 注释）：
//   放歌路径 call=false：只出声（TX_MODE），BT_SPEAKER_I2S_BUF_SIZE×COUNT 大缓冲防卡顿，采样率跟手机 44.1k/48k
//   通话路径 call=true ：收发都开（RXTX_MODE），BT_HFP_I2S_BUF_SIZE×COUNT 小缓冲压延迟，采样率 8k/16k 跟电话
// 由 BtSpeaker::loop() 在主任务里调用；调用前它已经保证没人在读写音频板。
static void btAudioPath(bool call, uint32_t rate) {
  kit.end();
  auto cfg = kit.defaultConfig(call ? RXTX_MODE : TX_MODE);
  cfg.sample_rate     = rate;
  cfg.channels        = 2;
  cfg.bits_per_sample = 16;
  cfg.sd_active       = false;
  cfg.output_device   = DAC_OUTPUT_ALL;
  if (call) cfg.input_device = (MIC_INPUT_LINE == 1) ? ADC_INPUT_LINE1 : ADC_INPUT_LINE2;
  cfg.buffer_size     = call ? BT_HFP_I2S_BUF_SIZE  : BT_SPEAKER_I2S_BUF_SIZE;
  cfg.buffer_count    = call ? BT_HFP_I2S_BUF_COUNT : BT_SPEAKER_I2S_BUF_COUNT;
  if (!kit.begin(cfg)) LOGE(LM_AUDIO, "ES8388 重建失败（%s路径 %lu Hz）", call ? "通话" : "放歌", (unsigned long)rate);
  kit.setVolume(SPEAKER_VOLUME);
  if (call) kit.setInputVolume(1.0f);
  kit.setPAPower(btPaOn);
}

#if ENABLE_CELL
// 音箱模式下电话卡来电：板子不参与（没有 App 通话要互斥），模块自己接，只记日志
static void onCellCallBtMode(CellLink::CallState state, const char* num) {
  if (state == CellLink::CALL_RINGING)     LOGI(LM_NET, "电话卡来电 %s（音箱模式，模块自己接，板子不参与）", num[0] ? num : "未知号码");
  else if (state == CellLink::CALL_ACTIVE) LOGI(LM_NET, "电话卡通话中 %s（音箱模式）", num);
  else                                     LOGI(LM_NET, "电话卡通话结束（音箱模式）");
}
#endif

static void setupBtSpeaker() {
  Log::setRemote(false);   // 断网状态，日志只留串口，不往上送队列里堆（队列也不建，省 2.5KB）
  LOGI(LM_BT, "蓝牙音箱模式：WiFi 不开、不连服务器、4G 模块休眠（只留电话）；手机在系统蓝牙里连 \"%s%s\" 放歌/接电话；长按 KEY2 回对讲",
       BT_SPEAKER_NAME_PREFIX, DEVICE_ID);
#if ENABLE_CELL
  // 4G 模块休眠：开小缓冲串口，只为告诉模块"别连服务器"（它上线/重启都会随配置收到 ws:false），并收它的状态帧记日志。放在蓝牙起来之前分配，免得和协议栈抢内存
  {
    CellLink::Callbacks ccb = {}; ccb.onCall = onCellCallBtMode;
    CellLink::begin(Serial2, CELL_UART_RX, CELL_UART_TX, CELL_UART_BAUD, ccb, CELL_BT_UART_RX_BUF, CELL_BT_UART_TX_BUF);
    String url = String("ws://") + WS_HOST + ":" + WS_PORT + WS_PATH;
    CellLink::configure(url.c_str(), DEVICE_ID);
    CellLink::setServerEnabled(false);
  }
#endif
  AudioToolsLogger.begin(Serial, AudioToolsLogLevel::Warning);
  // 开机走放歌路径：只出声。接电话时 BtSpeaker 会通过 btAudioPath 切成收发都开，挂断再切回
  auto cfg = kit.defaultConfig(TX_MODE);
  cfg.sample_rate     = 44100;          // A2DP 常见 44.1k，来流是 48k 时库会自动改
  cfg.channels        = 2;
  cfg.bits_per_sample = 16;
  cfg.sd_active       = false;
  cfg.output_device   = DAC_OUTPUT_ALL;
  cfg.buffer_size     = BT_SPEAKER_I2S_BUF_SIZE;
  cfg.buffer_count    = BT_SPEAKER_I2S_BUF_COUNT;
  if (!kit.begin(cfg)) LOGE(LM_AUDIO, "ES8388 初始化失败，检查板子版本/接线");
  kit.setVolume(SPEAKER_VOLUME);
  kit.setPAPower(false);   // 手机连上再开功放
  logHeap("音频就绪（音箱模式）");
  String name = String(BT_SPEAKER_NAME_PREFIX) + DEVICE_ID;
  int vol = prefs.getInt("btvol", BT_SPEAKER_VOLUME_DEFAULT);   // 上次手机调的音量，开机沿用
  if (!BtSpeaker::begin(name.c_str(), kit, (uint8_t)vol, btAudioPath)) LOGE(LM_BT, "蓝牙音箱启动失败");
  logHeap("蓝牙音箱启动后");
}

static void loopBtSpeaker() {
  BtSpeaker::loop();
  modeKeyLoop();
  CellLink::loop();   // 收模块状态帧、保活；模块重启后自动重发"别连服务器"
  battLoop();         // 音箱模式也采电池（没服务器传不到 App，但串口日志能看）
  uint32_t now = millis();

  // 手机调过音量：停 2 秒没再动就存盘（连续滑动不会每一步都写闪存）
  static int pendingVol = -1; static uint32_t volChangedAt = 0;
  int v;
  if (BtSpeaker::takeVolumeChange(v)) { pendingVol = v; volChangedAt = now; }
  if (pendingVol >= 0 && now - volChangedAt > 2000) {
    if (prefs.getInt("btvol", -1) != pendingVol) { prefs.putInt("btvol", pendingVol); LOGI(LM_BT, "音量 %d/127 已记住，下次开机沿用", pendingVol); }
    pendingVol = -1;
  }

  // 功放：有手机连着才开（没连时关掉，省电也没有底噪）
  bool wantPa = BtSpeaker::connected() && PA_ENABLE;
  if (wantPa != btPaOn) { btPaOn = wantPa; kit.setPAPower(btPaOn); LOGD(LM_BT, "功放 %s", btPaOn ? "开" : "关"); }

#if VOICE_PROMPTS
  // 手机刚连上：放"蓝牙已连接"。放歌路径暂时关上（手机这时若已开始推歌，这 1 秒多的歌丢掉），放完恢复；正在通话则不放
  if (BtSpeaker::takeConnected() && BtSpeaker::holdMusic(true)) {
    LOGI(LM_BT, "语音提示：%s", VOICE_BT.text);
    if (!btPaOn) kit.setPAPower(PA_ENABLE);
    Voice::play(kit, BtSpeaker::musicRate(), VOICE_BT, voiceGain(BtSpeaker::volume() / 127.0f * BT_VOICE_GAIN));
    if (!btPaOn) kit.setPAPower(false);
    BtSpeaker::holdMusic(false);
  }
#endif

  // 长时间没有手机连接：自动切到对讲（v23 起默认关：BT_SPEAKER_IDLE_RETURN_MIN 0，模式由按键决定并记忆）
  if (BT_SPEAKER_IDLE_RETURN_MIN > 0 && BtSpeaker::idleSinceMs() > (uint32_t)BT_SPEAKER_IDLE_RETURN_MIN * 60000UL)
    switchMode(MODE_INTERCOM, "音箱模式下长时间无手机连接");

  // LED：等待连接 = 双闪；已连接 = 常亮；来电/通话中 = 快闪
  if (BtSpeaker::ringing() || BtSpeaker::inCall()) ledSet(now / 120 % 2);
  else if (BtSpeaker::connected()) ledSet(true);
  else { uint32_t t = now % 1200; ledSet(t < 100 || (t >= 250 && t < 350)); }

  static uint32_t lastStat = 0;
  if (now - lastStat >= 30000) { lastStat = now; BtSpeaker::logStats("音箱统计"); }
  delay(5);
}
#endif

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.printf("========== 心声 设备端固件 %s ==========\n", FW_VERSION);
  Serial.printf("设备号 %s  服务器 %s:%d  音频 %s  回声抑制 %s  BLE直连 %s\n", DEVICE_ID, WS_HOST, WS_PORT,
                ECHO_AUDIO ? "回声测试" : "真实音频", ENABLE_ECHO_SUPPRESS ? "开" : "关", ENABLE_BLE ? "开" : "关");
  Log::begin();
  LOGI(LM_SYS, "日志级别 %s，上送服务器 %s；重启原因 %d，SDK %s", Log::levelsJson().c_str(), Log::remote() ? "开" : "关",
       (int)esp_reset_reason(), ESP.getSdkVersion());

  pinMode(PIN_LED_RED, OUTPUT);
  pinMode(PIN_LED_BLUE, OUTPUT);
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_MODE_KEY, INPUT_PULLUP);
  ledAllOff();

  prefs.begin("xinsheng", false);
  micGain = prefs.getFloat("mic", MIC_GAIN);
  speakerGain = prefs.getInt("spk", SPEAKER_VOLUME_DEFAULT) / 100.0f * SPEAKER_MAX_GAIN;
  wifiMigrateLegacy();   // v27 及以前的单组 ssid/pass 并入列表
  wifiLogSaved();
  // 工作模式：读 NVS，没存过（第一次开机 / 恢复出厂后）用 MODE_DEFAULT
  {
    String saved = prefs.getString("wmode", "");
    if (saved.isEmpty() || !parseMode(saved.c_str(), workMode)) {
      parseMode(MODE_DEFAULT, workMode);
      LOGI(LM_SYS, "第一次开机（没有记住的模式），按默认 %s 启动", MODE_LABELS[workMode]);
    } else LOGI(LM_SYS, "沿用上次记住的模式：%s", MODE_LABELS[workMode]);
#if !ENABLE_BT_SPEAKER
    if (workMode == MODE_BTSPK) { LOGE(LM_SYS, "固件未编入蓝牙音箱功能，改为对讲"); workMode = MODE_INTERCOM; prefs.putString("wmode", MODE_NAMES[workMode]); }
#endif
    btSpeakerMode = (workMode == MODE_BTSPK);
  }
  netMode = prefs.getString("net", "auto");
  if (netMode != "wifi") netMode = "auto";   // 旧固件存过 4g/auto 都算 4G 优先
  ledUse(btSpeakerMode ? PIN_LED_GREEN : PIN_LED_BLUE);
  ledSet(true);   // 一上电就亮：音箱绿、对讲先蓝（等 4G 模块），后面连网时再按闪法走
  LOGI(LM_SYS, "工作模式：%s（模式键 KEY2/GPIO%d 长按 %d 秒切到 %s）", MODE_LABELS[workMode], PIN_MODE_KEY, MODE_KEY_HOLD_MS / 1000, MODE_LABELS[nextMode(workMode)]);
#if BATT_ENABLE
  // 电池 ADC（v27）：两种模式都采，所以放在模式分叉之前
  analogSetPinAttenuation(BATT_PIN, ADC_11db);   // 量程到 ~3.1V；分压后引脚最高 2.5V 左右
  LOGI(LM_SYS, "电池检测：GPIO%d 分压 %.1fk/%.1fk，上拉按 %.1fk 估（k=%.2f）%s", BATT_PIN, BATT_DIV_K, BATT_DIV_K, BATT_PULLUP_K, battK(),
       (BATT_CAL_VBAT_MV > 0 && BATT_CAL_PIN_MV > 0) ? "，已按校准点" : "，未校准");
#endif
#if ENABLE_BT_SPEAKER
  if (btSpeakerMode) { setupBtSpeaker(); return; }
#endif

  LOGI(LM_NET, "网络策略：%s", wifiOnly() ? "只用 WiFi（App 手动指定，点\"切换 4G\"恢复）" : "4G 优先（有 4G 模块走 4G，没有才 WiFi；App 可切换）");
  adpcmSelfTest();

  // 音频：8kHz / 16bit，I2S 走立体声，软件里再合成单声道
  AudioToolsLogger.begin(Serial, AudioToolsLogLevel::Warning);
  auto cfg = kit.defaultConfig(RXTX_MODE);
  cfg.sample_rate     = 8000;
  cfg.channels        = 2;
  cfg.bits_per_sample = 16;
  cfg.sd_active       = false;
  cfg.input_device    = (MIC_INPUT_LINE == 1) ? ADC_INPUT_LINE1 : ADC_INPUT_LINE2;
  cfg.output_device   = DAC_OUTPUT_ALL;
  cfg.buffer_size     = I2S_BUF_SIZE;
  cfg.buffer_count    = I2S_BUF_COUNT;
  if (!kit.begin(cfg)) LOGE(LM_AUDIO, "ES8388 初始化失败，检查板子版本/接线");
  else                 LOGI(LM_AUDIO, "ES8388 就绪，麦克风 LINE%d，咪头 %d%%（%.1f 倍），喇叭 %d%%", MIC_INPUT_LINE,
                            (int)(micGain * 100), 1.0f + micGain * (MIC_BASE_GAIN_MAX - 1.0f), prefs.getInt("spk", SPEAKER_VOLUME_DEFAULT));
  kit.setVolume(SPEAKER_VOLUME);
  kit.setInputVolume(1.0f);
  kit.setPAPower(false);

  txQueue = xQueueCreate(JITTER_MAX, ADPCM_PACKET_BYTES);
  rxQueue = xQueueCreate(JITTER_MAX, ADPCM_PCM_FRAME_BYTES);
  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 5, nullptr, 1);
  logHeap("音频就绪");

#if ENABLE_CELL
  if (cellEnabled()) {
    CellLink::Callbacks ccb; ccb.onText = onCellText; ccb.onBinary = onCellBinary; ccb.onServerLink = onCellServerLink; ccb.onCall = onCellCall;
#if CELL_AUDIO_BRIDGE && CELL_BRIDGE_FAR_SRC == 1
    ccb.onPcm = onCellPcm;
    farRing = (int16_t*)malloc(FAR_RING * sizeof(int16_t));
    if (!farRing) LOGE(LM_AUDIO, "电话卡对方声音缓冲分配失败（%u 字节），电话卡通话会没声音", (unsigned)(FAR_RING * sizeof(int16_t)));
#endif
    CellLink::begin(Serial2, CELL_UART_RX, CELL_UART_TX, CELL_UART_BAUD, ccb);
    String url = String("ws://") + WS_HOST + ":" + WS_PORT + WS_PATH;
    CellLink::configure(url.c_str(), DEVICE_ID);   // 模块上线后自动收到：连哪个服务器
    if (wifiOnly()) LOGI(LM_NET, "只用 WiFi：4G 串口只用来做电话卡互斥/盯电话状态，模块不连服务器");
  }
#endif

  // 顺序：先网络再蓝牙。网络是主业务，必须先拿到内存；蓝牙内存不够就只关蓝牙，不能拖垮整板（v17 教训）
  bringUpNetwork();
  logHeap("网络就绪");

#if ENABLE_BLE
  {
    unsigned freeNow = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (freeNow < BLE_MIN_FREE_HEAP) {
      LOGE(LM_BLE, "内存只剩 %u 字节（门槛 %u），本次启动不开蓝牙，网络通话不受影响", freeNow, (unsigned)BLE_MIN_FREE_HEAP);
    } else {
      String bleName = String(BLE_NAME_PREFIX) + DEVICE_ID;
      BleLink::Callbacks cbs;
      cbs.onLink  = onBleLink;
      cbs.onCtrl  = onBleCtrl;
      cbs.onAudio = onBleAudio;
      if (!BleLink::begin(bleName.c_str(), cbs)) LOGE(LM_BLE, "蓝牙初始化失败，本次启动无蓝牙（网络通话不受影响）");
      logHeap("蓝牙启动后");
    }
  }
#else
  LOGI(LM_BLE, "蓝牙已在 config.h 关闭（ENABLE_BLE 0）");
#endif

  logHeap("启动完成");
}

void loop() {
#if ENABLE_BT_SPEAKER
  if (btSpeakerMode) { loopBtSpeaker(); return; }
#endif
  modeKeyLoop();

#if ENABLE_CELL && CELL_CALL_SLEEP_AFTER_MS > 0
  // 模块通话超过 CELL_CALL_SLEEP_AFTER_MS → 板子休眠，直到模块挂断（onCellCall 里重启）
  if (cellSleeping) { cellSleepLoop(); return; }
  if (cellCallActiveSince && CellLink::status().call == CellLink::CALL_ACTIVE &&
      millis() - cellCallActiveSince >= (uint32_t)CELL_CALL_SLEEP_AFTER_MS) { enterCellSleep(); return; }
#endif

  // WiFi 掉线：4G 优先策略且模块在 → 切 4G；否则重连 WiFi（会阻塞较久）。蓝牙通话中不动网络，等挂断再处理
  if (via == VIA_WIFI && WiFi.status() != WL_CONNECTED && callSrc != SRC_BLE) {
    LOGI(LM_NET, "WiFi 掉线（状态 %d）", (int)WiFi.status());
    if (callSrc == SRC_WS) stopCall();
    if (!wifiOnly() && CellLink::present()) {
      LOGI(LM_NET, "4G 模块在，改走 4G");
      useCellLink();
    } else {
      LOGI(LM_NET, "重连 WiFi...");
      ws.disconnect(); wsConnected = false;
      if (!connectWiFi()) {
        if (!wifiOnly() && waitCellPresent(5000)) useCellLink();
        else { startPortal(); }
      }
      if (via == VIA_WIFI) { ws.begin(WS_HOST, WS_PORT, WS_PATH); }
    }
  }

  // WiFi 连着但连不上服务器（v28.6）：当作没网，找别的已知 WiFi
  wifiDeadWatch();

  // 走 WiFi 期间（4G 优先策略）：模块一上线且拿到网络，空闲时立刻切到 4G（不是只 present——模块在但没卡/没信号就别切，免得来回跳）
  if (via == VIA_WIFI && !wifiOnly() && CellLink::netReady() && !inCall && !portalMode) {
    LOGI(LM_NET, "4G 模块已上线且有网络，4G 优先，切到 4G");
    useCellLink();
  }
  // 走 4G 链路且模块报有网：说一次"4G 已连接"（开机等到模块时它可能还没注册上网，所以放在这儿盯）
  if (via == VIA_CELL && !cellVoiceDone && CellLink::netReady()) { cellVoiceDone = true; voiceRequest(VOICE_CELL); }
  // 走 4G 但模块掉了（断电/接线松），或模块在却一直没网络（CELL_NET_FALLBACK_MS）：每 30 秒试一次 WiFi
  static uint32_t cellNoNetSince = 0;
  if (via == VIA_CELL && CellLink::present() && !CellLink::netReady()) { if (!cellNoNetSince) cellNoNetSince = millis(); }
  else cellNoNetSince = 0;
  bool cellLost  = via == VIA_CELL && !CellLink::present();
  bool cellNoNet = via == VIA_CELL && CELL_NET_FALLBACK_MS > 0 && cellNoNetSince && millis() - cellNoNetSince > (uint32_t)CELL_NET_FALLBACK_MS;
  if ((cellLost || cellNoNet) && !inCall) {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 30000) {
      lastTry = millis();
      LOGI(LM_NET, cellLost ? "4G 模块无回应，试 WiFi..." : "4G 模块在但一直没网络（没卡/没信号？），试 WiFi...");
      if (connectWiFi()) useWifiLink();
      else { WiFi.disconnect(true, true); WiFi.mode(WIFI_OFF); ledUse(PIN_LED_BLUE); }   // 没连上就把射频关掉，别白占内存
    }
  }

  srvLoop();
  BleLink::loop();

  // 手机订阅好通知后推一次设备信息，App 收到即视为链路就绪
  if (bleInfoPending && BleLink::ready()) {
    bleInfoPending = false;
    LOGI(LM_BLE, "链路就绪，MTU %d，推送 device_info", BleLink::mtu());
    JsonDocument doc; fillDeviceInfo(doc); sendJsonTo(CH_BLE, doc);
  }

  // 把音频任务编好的包发出去：网络通话走 WebSocket，蓝牙通话走 BLE
  static uint8_t pkt[ADPCM_PACKET_BYTES];
  while (inCall && xQueueReceive(txQueue, pkt, 0) == pdTRUE) {
    if (callSrc == SRC_WS) { if (!serverUp()) continue; srvSendBIN(pkt, ADPCM_PACKET_BYTES); }
    else if (callSrc == SRC_BLE) BleLink::sendAudio(pkt, ADPCM_PACKET_BYTES);
    else continue;
    audioTx++;
    if (audioTx == 1) LOGI(LM_AUDIO, "已发送首帧（%s）", stateName());
  }

  uint32_t now = millis();

  // 蓝牙通话中定期打一行收发统计（调试级），卡顿/单向没声时靠这个定位
  static uint32_t lastBleStats = 0;
  if (callSrc == SRC_BLE && now - lastBleStats >= BLE_STATS_INTERVAL_MS) { lastBleStats = now; BleLink::logStats("通话中"); }

#if ENABLE_CELL && CELL_AUDIO_BRIDGE
  // 电话卡桥接：每 5 秒一行电平统计，凭它调 CELL_BRIDGE_TX_SCALE / CELL_BRIDGE_AUX_PGA / 模块 SPK_VOL、MIC_VOL
  //   对方(AUX)：平均/峰值/削顶数 —— 峰值常 >30000 或削顶>0 = 模块送来太大（模块 SPK_VOL 调小）；对方说话时峰值 <3000 = 太小（AUX_PGA 调大）
  //   麦克风：原始平均/峰值 —— 你说话时峰值应 5000~25000
  //   送模块：缩放后平均/峰值 —— 说话时峰值目标 2000~4000；对方听不清且这里已到位 → 改模块 MIC_VOL；这里偏小 → 调大 TX_SCALE
  static uint32_t lastBridgeStats = 0;
  if (callSrc == SRC_CELL && inCall && now - lastBridgeStats >= 5000) {
    lastBridgeStats = now;
    uint32_t n = bstat.frames ? bstat.frames : 1;
    // 行要短于 LOG_LINE_MAX(200 字节)，所以用缩写：削=削顶样本数 说=判定说话帧数 抑=被回声抑制帧数 噪=底噪估计
    LOGI(LM_AUDIO, "桥接 %lu帧|对方 均%lu 峰%lu 削%lu 说%lu 噪%.0f|麦 均%lu 峰%lu 说%lu 抑%lu 噪%.0f AGC%.2f|送模块 均%lu 峰%lu"
#if CELL_BRIDGE_FAR_SRC == 1
         "|串口PCM %dHz 缓冲%u 欠%lu 溢%lu"
#endif
         , (unsigned long)bstat.frames, (unsigned long)(bstat.farSum / n), (unsigned long)bstat.farPeak, (unsigned long)bstat.farClip,
         (unsigned long)bstat.farSpeechFrames, (double)bstat.farNoise,
         (unsigned long)(bstat.micSum / n), (unsigned long)bstat.micPeak, (unsigned long)bstat.micSpeechFrames, (unsigned long)bstat.micSuppFrames,
         (double)bstat.micNoise, (double)bstat.agc, (unsigned long)(bstat.txSum / n), (unsigned long)bstat.txPeak
#if CELL_BRIDGE_FAR_SRC == 1
         , cellPcmRate, (unsigned)farAvail(), (unsigned long)farUnder, (unsigned long)farOver
#endif
         );
    bstat.frames = bstat.farSum = bstat.farPeak = bstat.farClip = bstat.micSum = bstat.micPeak = bstat.txSum = bstat.txPeak = 0;
    bstat.farSpeechFrames = bstat.micSpeechFrames = bstat.micSuppFrames = 0;
  }
#endif

  // 日志上送：把队列里的日志行以 device_log 发给服务器（管理后台实时可见）
  if (serverUp()) {
    static char line[LOG_LINE_MAX];
    int sent = 0;
    while (sent < 4 && Log::popRemote(line, sizeof(line))) {   // 每圈最多 4 条，不挤占语音
      JsonDocument doc;
      doc["type"] = "device_log";
      doc["device_id"] = DEVICE_ID;
      doc["text"] = line;
      String out; serializeJson(doc, out); srvSendTXT(out);
      sent++;
    }
  }

  battLoop();   // 电池电压采样（v27）

  // 4G 链路统计（调试级），每 30 秒一行
  static uint32_t lastCellStats = 0;
  if (via == VIA_CELL && now - lastCellStats >= 30000) { lastCellStats = now; CellLink::logStats("4G 统计"); }

  if (serverUp() && now - lastPing >= PING_INTERVAL_MS) {
    lastPing = now;
    JsonDocument doc;
    doc["type"] = "ping";
    doc["device_id"] = DEVICE_ID;
    doc["rssi"] = netSignal();   // WiFi 信号 dBm / 4G 换算 dBm，供 App 显示
    doc["net"] = netName();
    doc["level"] = netLevel();          // 1~4 格（v25）
    doc["net_name"] = netDisplayName(); // WiFi 名 / 运营商（v25）
    doc["net_mode"] = netMode;          // auto（4G 优先）/ wifi（App 手动指定），App 设置页高亮用
    fillBattery(doc);                   // battery 0~100 / batt_mv / charging（v27）
    doc["state"] = stateName();
    doc["heap"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
#if ENABLE_BLE
    doc["ble"] = BleLink::connected() ? (BleLink::ready() ? "ready" : "connected") : "adv";
#endif
    sendJsonTo(CH_WS, doc);
  }

  if (portalMode)         ledSet(now / 1000 % 2);
  else if (inCall)        ledSet(now / 120 % 2);
  else if (!serverUp())   ledSet(now / 500 % 2);
  else                    ledSet(true);
}
