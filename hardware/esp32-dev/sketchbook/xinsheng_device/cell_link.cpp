// 4G 链路实现：串口帧收发 + 模块状态跟踪。协议见 cell_link.h
#include "cell_link.h"
#include "config.h"
#include "log.h"
#if ENABLE_CELL
#include <ArduinoJson.h>

namespace {
enum : uint8_t { T_TEXT = 0x01, T_BIN = 0x02, T_PCM = 0x03, T_STATUS = 0x10, T_CONFIG = 0x11, T_CTRL = 0x12, T_PING = 0x7E, T_PONG = 0x7F };
constexpr uint8_t  SOF     = 0xA5;
constexpr size_t   MAX_PL  = 1500;

HardwareSerial*   uart = nullptr;
CellLink::Callbacks cb  = {};
CellLink::Status  st    = {};
String            cfgUrl, cfgDev;
bool              cfgSentToThisBoot = false;   // 模块每次上线（重启）都要重发一次配置
bool              announced = false;           // 已打过"4G 模块已上线"（第一帧若是 pong，present 先置 1，靠这个保证状态帧到时仍打一次）
uint32_t          lastPingMs = 0, lastCfgMs = 0;
uint32_t          moduleUp   = 0;              // 模块上报的开机毫秒数，变小 = 模块重启过

// ---- 收帧状态机 ----
uint8_t  rxBuf[MAX_PL];
size_t   rxLen = 0, rxNeed = 0;
uint8_t  rxType = 0, rxChk = 0, rxHdrChk = 0;   // rxHdrChk：只含 type+len 的异或，PCM 帧用它校验（模块端不算 payload）
enum RxState : uint8_t { RS_SOF, RS_TYPE, RS_LEN0, RS_LEN1, RS_PAYLOAD, RS_CHK } rs = RS_SOF;

bool sendFrame(uint8_t type, const uint8_t* p, size_t len) {
  if (!uart || len > MAX_PL) return false;
  uint8_t hdr[4] = { SOF, type, (uint8_t)(len & 0xFF), (uint8_t)(len >> 8) };
  uint8_t chk = hdr[1] ^ hdr[2] ^ hdr[3];
  for (size_t i = 0; i < len; i++) chk ^= p[i];
  // 串口发送缓冲不够就丢（不阻塞主循环；语音丢一帧比卡住整板好）
  if ((size_t)uart->availableForWrite() < len + 5) { st.drops++; return false; }
  uart->write(hdr, 4);
  if (len) uart->write(p, len);
  uart->write(chk);
  st.txFrames++;
  return true;
}

bool serverEnabled = true;   // 板子希望模块连着服务器吗（走 WiFi 时为 false）

void sendConfig() {
  if (cfgUrl.isEmpty()) return;
  JsonDocument d; d["url"] = cfgUrl; d["dev"] = cfgDev; d["ws"] = serverEnabled;
  String s; serializeJson(d, s);
  sendFrame(T_CONFIG, (const uint8_t*)s.c_str(), s.length());
  lastCfgMs = millis();
  LOGD(LM_NET, "4G：下发配置 %s", s.c_str());
}

void onStatusFrame(const uint8_t* p, size_t len) {
  JsonDocument d;
  if (deserializeJson(d, p, len)) { st.badFrames++; return; }
  bool net = d["net"] | false, ws = d["ws"] | false;
  st.csq = d["csq"] | 99;
  strlcpy(st.iccid, d["iccid"] | "", sizeof(st.iccid));
  strlcpy(st.imei,  d["imei"]  | "", sizeof(st.imei));
  strlcpy(st.ver,   d["ver"]   | "", sizeof(st.ver));
  uint32_t up = d["up"] | 0UL;
  bool cfgd = d["cfg"] | false;
  bool wasPresent = st.present;
  if (!announced) { announced = true; LOGI(LM_NET, "4G 模块已上线（Lua %s，IMEI %s，SIM %s）", st.ver, st.imei, st.iccid[0] ? st.iccid : "无卡?"); }
  if (up < moduleUp || !wasPresent) cfgSentToThisBoot = false;   // 模块重启了：配置要重发
  moduleUp = up;
  if (net != st.netReady) LOGI(LM_NET, net ? "4G 网络已就绪（信号 %d/31）" : "4G 网络断开", st.csq);
  st.netReady = net;
  if (ws != st.wsUp) {
    st.wsUp = ws;
    LOGI(LM_NET, ws ? "4G：模块已连上服务器" : "4G：模块与服务器断开");
    if (cb.onServerLink) cb.onServerLink(ws);
  }
  if (!cfgd && !cfgUrl.isEmpty()) cfgSentToThisBoot = false;   // 模块说自己还没配置 → 重发
  if (!cfgSentToThisBoot) { sendConfig(); cfgSentToThisBoot = true; }

  // 电话卡（v21b）：call 字段 idle/ringing/active，变化时回调板子仲裁
  bool cc = d["cc"] | false, aud = d["aud"] | false;
  if (cc != st.ccReady)  { st.ccReady = cc;  LOGI(LM_NET, cc ? "4G：电话功能已就绪（电话卡可接电话）" : "4G：电话功能未就绪"); }
  if (aud != st.audioOk) { st.audioOk = aud; if (!aud && cc) LOGE(LM_NET, "4G：模块音频未就绪，电话接了会没声音（查 exaudio 库 / 功放板接线）"); }
  int q = d["q"] | 0;
  if (q != st.quality) { st.quality = q; if (q) LOGI(LM_NET, "4G：通话质量 %d（%s）", q, q == 2 ? "16k 高音质" : q == 1 ? "8k 低音质" : "?"); }
  const char* cs = d["call"] | "idle";
  CellLink::CallState ncall = !strcmp(cs, "ringing") ? CellLink::CALL_RINGING : !strcmp(cs, "active") ? CellLink::CALL_ACTIVE : CellLink::CALL_IDLE;
  strlcpy(st.callNum, d["num"] | "", sizeof(st.callNum));
  if (ncall != st.call) {
    st.call = ncall;
    if (cb.onCall) cb.onCall(ncall, st.callNum);
  }
}

bool sendCtrl(const char* cmd, int spk = -1, int mic = -1) {
  JsonDocument d; d["cmd"] = cmd;
  if (spk >= 0) d["spk"] = spk;
  if (mic >= 0) d["mic"] = mic;
  String s; serializeJson(d, s);
  return sendFrame(T_CTRL, (const uint8_t*)s.c_str(), s.length());
}

void dispatch(uint8_t type, uint8_t* p, size_t len) {
  st.rxFrames++;
  st.lastRxMs = millis();
  bool wasPresent = st.present;
  st.present = true;
  switch (type) {
    case T_TEXT:   if (cb.onText)   cb.onText(p, len);   break;
    case T_BIN:    if (cb.onBinary) cb.onBinary(p, len); break;
    case T_PCM:    st.pcmFrames++; if (cb.onPcm && len >= 2) cb.onPcm((const int16_t*)p, len / 2); break;   // rxBuf 起始对齐，直接按 int16 读
    case T_STATUS: onStatusFrame(p, len); break;
    case T_PING:   sendFrame(T_PONG, p, len); break;
    case T_PONG:   break;
    default:       st.badFrames++; LOGD(LM_NET, "4G：未知帧类型 0x%02X", type); break;
  }
  if (!wasPresent && type != T_STATUS) LOGI(LM_NET, "4G 模块有回应");
}

void feed(uint8_t b) {
  switch (rs) {
    case RS_SOF:  if (b == SOF) rs = RS_TYPE; break;
    case RS_TYPE: rxType = b; rxChk = b; rs = RS_LEN0; break;
    case RS_LEN0: rxNeed = b; rxChk ^= b; rs = RS_LEN1; break;
    case RS_LEN1:
      rxNeed |= (size_t)b << 8; rxChk ^= b; rxLen = 0; rxHdrChk = rxChk;
      if (rxNeed > MAX_PL) { st.badFrames++; rs = RS_SOF; }
      else rs = rxNeed ? RS_PAYLOAD : RS_CHK;
      break;
    case RS_PAYLOAD:
      rxBuf[rxLen++] = b; rxChk ^= b;
      if (rxLen >= rxNeed) rs = RS_CHK;
      break;
    case RS_CHK: {
      uint8_t want = (rxType == T_PCM) ? rxHdrChk : rxChk;
      if (b == want) dispatch(rxType, rxBuf, rxLen);
      else { st.badFrames++; LOGD(LM_NET, "4G：帧校验错（类型 0x%02X 长 %u）", rxType, (unsigned)rxLen); }
      rs = RS_SOF;
      break;
    }
  }
}
}  // namespace

namespace CellLink {

bool begin(HardwareSerial& port, int rxPin, int txPin, uint32_t baud, const Callbacks& cbs) {
  return begin(port, rxPin, txPin, baud, cbs, CELL_UART_RX_BUF, CELL_UART_TX_BUF);
}
bool begin(HardwareSerial& port, int rxPin, int txPin, uint32_t baud, const Callbacks& cbs, size_t rxBuf, size_t txBuf) {
  uart = &port; cb = cbs;
  uart->setRxBufferSize(rxBuf);
  uart->setTxBufferSize(txBuf);   // 必须在 begin 前。不设则 availableForWrite 只有 128 字节硬件 FIFO，sendFrame 会把语音帧全丢掉
  uart->begin(baud, SERIAL_8N1, rxPin, txPin);
  st = {}; st.csq = 99;
  LOGI(LM_NET, "4G 模块串口已开（RX GPIO%d ← 模块 PIN18/TXD，TX GPIO%d → 模块 PIN17/RXD，%lu bps，发送缓冲 %d），等模块上线...", rxPin, txPin, (unsigned long)baud, (int)uart->availableForWrite());
  return true;
}

void configure(const char* wsUrl, const char* deviceId) {
  cfgUrl = wsUrl; cfgDev = deviceId;
  cfgSentToThisBoot = false;
  if (st.present) { sendConfig(); cfgSentToThisBoot = true; }
}

void setServerEnabled(bool on) {
  if (serverEnabled == on) return;
  serverEnabled = on;
  JsonDocument d; d["cmd"] = on ? "ws_on" : "ws_off";
  String s; serializeJson(d, s);
  sendFrame(T_CTRL, (const uint8_t*)s.c_str(), s.length());
  LOGI(LM_NET, "4G：叫模块%s服务器", on ? "去连" : "断开");
}

void loop() {
  if (!uart) return;
  int n = 0;
  while (uart->available() && n < 8192) { feed((uint8_t)uart->read()); n++; }   // 一圈最多吃 8KB，别饿着别的事（通话下行 PCM 32KB/s，主循环 50ms 一圈也够）
  uint32_t now = millis();
  if (st.present && now - st.lastRxMs > CELL_PRESENT_TIMEOUT_MS) {
    st.present = false; announced = false;
    LOGE(LM_NET, "4G 模块 %lu 秒没有回应（断线/没上电/接线错），视为不在", (unsigned long)(CELL_PRESENT_TIMEOUT_MS / 1000));
    if (st.wsUp) { st.wsUp = false; if (cb.onServerLink) cb.onServerLink(false); }
    st.netReady = false; st.ccReady = false;
    if (st.call != CALL_IDLE) { st.call = CALL_IDLE; if (cb.onCall) cb.onCall(CALL_IDLE, ""); }   // 模块没了，电话也算结束（CellLink 命名空间内，枚举可直接用）
  }
  // 模块状态和我们想要的不一致（该连服务器没连 / 该断没断），过 15 秒就把配置重发一遍，防止某个控制帧在串口上丢了
  if (st.present && !cfgUrl.isEmpty() && now - lastCfgMs > 15000 &&
      ((serverEnabled && st.netReady && !st.wsUp) || (!serverEnabled && st.wsUp))) sendConfig();
  if (now - lastPingMs >= CELL_PING_MS) {   // 定期 ping：模块没上线时靠它探测，上线后靠它保活
    lastPingMs = now;
    uint32_t up = now; sendFrame(T_PING, (uint8_t*)&up, 4);
  }
}

bool sendText(const char* s, size_t len)          { return sendFrame(T_TEXT, (const uint8_t*)s, len); }
bool sendBinary(const uint8_t* p, size_t len)      { return sendFrame(T_BIN, p, len); }
bool present()  { return st.present; }
bool netReady() { return st.present && st.netReady; }
bool wsUp()     { return st.present && st.wsUp; }
bool callAccept()                  { return sendCtrl("cc_accept"); }
bool callHangup()                  { return sendCtrl("cc_hangup"); }
bool callSetVolume(int spk, int mic) { return sendCtrl("cc_vol", spk, mic); }
const Status& status() { return st; }

void logStats(const char* tag) {
  LOGI(LM_NET, "%s：4G 模块%s 网络%s 服务器%s 信号%d 收%lu帧 发%lu帧 坏%lu 丢%lu PCM%lu 电话%s%s", tag,
       st.present ? "在" : "不在", st.netReady ? "就绪" : "未就绪", st.wsUp ? "已连" : "未连", st.csq,
       (unsigned long)st.rxFrames, (unsigned long)st.txFrames, (unsigned long)st.badFrames, (unsigned long)st.drops, (unsigned long)st.pcmFrames,
       st.ccReady ? "就绪" : "未就绪", st.call == CALL_ACTIVE ? "(通话中)" : st.call == CALL_RINGING ? "(响铃)" : "");
}

}  // namespace CellLink

#else  // ENABLE_CELL == 0：空实现
namespace CellLink {
static Status st = {};
bool begin(HardwareSerial&, int, int, uint32_t, const Callbacks&) { return false; }
bool begin(HardwareSerial&, int, int, uint32_t, const Callbacks&, size_t, size_t) { return false; }
void loop() {}
void configure(const char*, const char*) {}
void setServerEnabled(bool) {}
bool sendText(const char*, size_t) { return false; }
bool sendBinary(const uint8_t*, size_t) { return false; }
bool present()  { return false; }
bool netReady() { return false; }
bool wsUp()     { return false; }
bool callAccept() { return false; }
bool callHangup() { return false; }
bool callSetVolume(int, int) { return false; }
const Status& status() { return st; }
void logStats(const char*) {}
}
#endif
