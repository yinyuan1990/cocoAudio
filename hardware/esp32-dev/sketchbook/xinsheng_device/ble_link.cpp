// BLE 直连传输层实现（NimBLE-Arduino 2.x）
// v17 用 arduino 自带的 Bluedroid 协议栈，开机吃掉 ~91KB 内存，WiFi 起不来直接死循环重启。
// NimBLE 只做 BLE，内存约为 Bluedroid 的一半以内；本板实际没有 PSRAM，必须省着用。
#include "ble_link.h"
#include "config.h"
#include "adpcm.h"
#include "log.h"

#if !ENABLE_BLE
// 关闭 BLE 直连时给出空实现，不链接 NimBLE（省 flash 和静态内存）
namespace BleLink {
static Stats st = {};
bool begin(const char*, const Callbacks&) { return false; }
void loop() {}
bool connected() { return false; }
bool ready()     { return false; }
int  mtu()       { return 0; }
const Stats& stats() { return st; }
void logStats(const char*) {}
void sendCtrl(const char*) {}
void sendAudio(const uint8_t*, size_t) {}
}  // namespace BleLink
#else

#include <NimBLEDevice.h>

namespace {

// UUID 与 docs/BLE直连对接说明.md 一致
const char* UUID_SERVICE   = "58530000-5853-4341-4c4c-000000000001";
const char* UUID_CTRL      = "58530000-5853-4341-4c4c-000000000002";
const char* UUID_AUDIO_IN  = "58530000-5853-4341-4c4c-000000000003";
const char* UUID_AUDIO_OUT = "58530000-5853-4341-4c4c-000000000004";

constexpr int      CTRL_MAX    = 512;   // 单条 JSON 上限
constexpr int      EVT_QUEUE   = 8;
constexpr uint16_t MTU_DEFAULT = 23;
constexpr uint16_t MTU_WANT    = 517;

// 协议栈线程 -> 主循环 的事件
enum EvtKind : uint8_t { EVT_LINK_UP, EVT_LINK_DOWN, EVT_MTU, EVT_SUB_CTRL, EVT_SUB_AUDIO, EVT_CTRL, EVT_AUDIO };
struct Evt {
  uint8_t  kind;
  uint16_t len;      // 数据长度；EVT_MTU/EVT_SUB_* 时借用为数值
  uint8_t  data[CTRL_MAX + 1];
};

BleLink::Callbacks     cbs;
BleLink::Stats         st = {};
QueueHandle_t          evtQueue   = nullptr;
NimBLEServer*          server     = nullptr;
NimBLECharacteristic*  chCtrl     = nullptr;
NimBLECharacteristic*  chAudioIn  = nullptr;
NimBLECharacteristic*  chAudioOut = nullptr;
volatile bool          isConnected = false;
volatile uint16_t      curMtu   = MTU_DEFAULT;
uint8_t                txSeq    = 0;

// 接收拼装缓冲（只在协议栈线程里用）
char     ctrlBuf[CTRL_MAX + 1]; int ctrlLen = 0;
uint8_t  audioBuf[ADPCM_PACKET_BYTES]; int audioLen = 0; int audioSeq = -1; int audioIdx = -1;

void pushEvt(uint8_t kind, const void* data, size_t len) {
  if (!evtQueue) return;
  static Evt e;   // 协议栈线程串行回调，静态即可
  e.kind = kind; e.len = len > CTRL_MAX ? CTRL_MAX : len;
  if (data && e.len) memcpy(e.data, data, e.len);
  e.data[e.len] = 0;
  if (xQueueSend(evtQueue, &e, 0) != pdTRUE) st.evtDropped++;   // 满了就丢，主循环没跟上时不阻塞协议栈
}
void pushNum(uint8_t kind, uint16_t v) {
  if (!evtQueue) return;
  static Evt e; e.kind = kind; e.len = v; e.data[0] = 0;
  if (xQueueSend(evtQueue, &e, 0) != pdTRUE) st.evtDropped++;
}

void resetRx() { ctrlLen = 0; audioLen = 0; audioSeq = -1; audioIdx = -1; }

class ServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* s, NimBLEConnInfo& ci) override {
    isConnected = true; curMtu = MTU_DEFAULT; resetRx();
    st.connects++; st.mtu = MTU_DEFAULT; st.ctrlSubscribed = st.audioSubscribed = false;
    // 请求较短的连接间隔（15~30ms），保证每 60ms 一帧的语音不排队
    s->updateConnParams(ci.getConnHandle(), 12, 24, 0, 400);
    pushEvt(EVT_LINK_UP, nullptr, 0);
  }
  void onDisconnect(NimBLEServer* s, NimBLEConnInfo& ci, int reason) override {
    isConnected = false; resetRx();
    st.disconnects++; st.ctrlSubscribed = st.audioSubscribed = false;
    pushNum(EVT_LINK_DOWN, (uint16_t)reason);
    // advertiseOnDisconnect(true) 已让协议栈自动恢复广播
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo& ci) override {
    curMtu = mtu; st.mtu = mtu;
    pushNum(EVT_MTU, mtu);
  }
};

// NimBLE 自动生成 CCCD，订阅/退订通过特征回调 onSubscribe 拿到
class CtrlCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& ci) override {
    NimBLEAttValue v = c->getValue();
    const uint8_t* d = v.data(); size_t n = v.length();
    for (size_t i = 0; i < n; i++) {
      char ch = (char)d[i];
      if (ch == '\n') {
        if (ctrlLen > 0) { ctrlBuf[ctrlLen] = 0; st.ctrlRx++; pushEvt(EVT_CTRL, ctrlBuf, ctrlLen); }
        ctrlLen = 0;
      } else if (ctrlLen < CTRL_MAX) {
        ctrlBuf[ctrlLen++] = ch;
      } else {
        ctrlLen = 0;   // 超长，丢弃这条
      }
    }
  }
  void onSubscribe(NimBLECharacteristic* c, NimBLEConnInfo& ci, uint16_t subValue) override {
    st.ctrlSubscribed = (subValue & 0x01) != 0;
    pushNum(EVT_SUB_CTRL, st.ctrlSubscribed ? 1 : 0);
  }
};

class AudioInCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& ci) override {
    NimBLEAttValue v = c->getValue();
    const uint8_t* d = v.data(); size_t n = v.length();
    st.audioRxChunks++;
    if (n < 2) { st.audioRxBad++; return; }
    uint8_t hdr = d[0];
    int seq = hdr >> 3, last = (hdr >> 2) & 1, idx = hdr & 3;
    if (idx == 0) { audioLen = 0; audioSeq = seq; audioIdx = 0; }
    else if (seq != audioSeq || idx != audioIdx + 1) { audioSeq = -1; st.audioRxBad++; return; }   // 乱序/丢片，整帧作废
    else audioIdx = idx;
    size_t payload = n - 1;
    if (audioLen + payload > ADPCM_PACKET_BYTES) { audioSeq = -1; st.audioRxBad++; return; }
    memcpy(audioBuf + audioLen, d + 1, payload);
    audioLen += payload;
    if (last) {
      if (audioLen == ADPCM_PACKET_BYTES) { st.audioRxFrames++; pushEvt(EVT_AUDIO, audioBuf, audioLen); }
      else st.audioRxBad++;
      audioSeq = -1; audioLen = 0;
    }
  }
};

class AudioOutCb : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* c, NimBLEConnInfo& ci, uint16_t subValue) override {
    st.audioSubscribed = (subValue & 0x01) != 0;
    pushNum(EVT_SUB_AUDIO, st.audioSubscribed ? 1 : 0);
  }
};

inline int payloadMax() { int m = (int)curMtu - 3; return m < 20 ? 20 : m; }

ServerCb   serverCb;
CtrlCb     ctrlCb;
AudioInCb  audioInCb;
AudioOutCb audioOutCb;

}  // namespace

namespace BleLink {

bool begin(const char* name, const Callbacks& cb) {
  cbs = cb;
  if (!evtQueue) evtQueue = xQueueCreate(EVT_QUEUE, sizeof(Evt));

  // NimBLEDevice::init 内部已把经典蓝牙那份控制器内存还给系统，只保留 BLE
  if (!NimBLEDevice::init(name)) { LOGE(LM_BLE, "协议栈初始化失败（NimBLEDevice::init 返回 false，多半是内存不够）"); return false; }
  NimBLEDevice::setMTU(MTU_WANT);
  NimBLEDevice::setPower(7);   // dBm，协议栈会取最近的档位

  server = NimBLEDevice::createServer();
  server->setCallbacks(&serverCb, false);
  server->advertiseOnDisconnect(true);
  NimBLEService* svc = server->createService(UUID_SERVICE);

  chCtrl = svc->createCharacteristic(UUID_CTRL,
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY, CTRL_MAX);
  chCtrl->setCallbacks(&ctrlCb);

  chAudioIn = svc->createCharacteristic(UUID_AUDIO_IN, NIMBLE_PROPERTY::WRITE_NR, ADPCM_PACKET_BYTES + 4);
  chAudioIn->setCallbacks(&audioInCb);

  chAudioOut = svc->createCharacteristic(UUID_AUDIO_OUT, NIMBLE_PROPERTY::NOTIFY, ADPCM_PACKET_BYTES + 4);
  chAudioOut->setCallbacks(&audioOutCb);

  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->enableScanResponse(true);     // 先开扫描响应，名字才会放进去（广播包留给 128 位服务 UUID）
  adv->addServiceUUID(UUID_SERVICE);
  adv->setName(name);
  adv->setPreferredParams(0x06, 0x12);
  if (!NimBLEDevice::startAdvertising()) { LOGE(LM_BLE, "开始广播失败"); return false; }
  LOGI(LM_BLE, "已广播 \"%s\"，服务 %s，手机 App 可直连", name, UUID_SERVICE);
  LOGD(LM_BLE, "MAC %s，请求 MTU %u，发射功率 +7dBm，协议栈 NimBLE", NimBLEDevice::getAddress().toString().c_str(), MTU_WANT);
  return true;
}

void loop() {
  if (!evtQueue) return;
  static Evt e;
  while (xQueueReceive(evtQueue, &e, 0) == pdTRUE) {
    switch (e.kind) {
      case EVT_LINK_UP:
        LOGI(LM_BLE, "手机已连接（第 %lu 次），等待 MTU 协商与订阅", (unsigned long)st.connects);
        if (cbs.onLink) cbs.onLink(true);
        break;
      case EVT_LINK_DOWN:
        LOGI(LM_BLE, "手机已断开（原因 0x%02x），恢复广播", e.len);
        logStats("断开时统计");
        if (cbs.onLink) cbs.onLink(false);
        break;
      case EVT_MTU:
        LOGD(LM_BLE, "MTU 协商为 %u（单包载荷 %d 字节，语音帧需拆 %d 片）", e.len, (int)e.len - 3,
             (ADPCM_PACKET_BYTES + ((int)e.len - 4) - 1) / ((int)e.len - 4));
        break;
      case EVT_SUB_CTRL:
        LOGD(LM_BLE, "手机%s ctrl 通知", e.len ? "已订阅" : "退订了");
        break;
      case EVT_SUB_AUDIO:
        LOGD(LM_BLE, "手机%s audio_out 通知", e.len ? "已订阅" : "退订了");
        break;
      case EVT_CTRL:
        if (cbs.onCtrl) cbs.onCtrl((const char*)e.data);
        break;
      case EVT_AUDIO:
        if (cbs.onAudio) cbs.onAudio(e.data, e.len);
        break;
    }
  }
}

bool connected() { return isConnected; }
bool ready()     { return isConnected && st.ctrlSubscribed; }
int  mtu()       { return curMtu; }
const Stats& stats() { return st; }

void logStats(const char* tag) {
  LOGD(LM_BLE, "%s：MTU %u 订阅[ctrl %d audio %d] 信令收%lu/发%lu 语音收 %lu帧/%lu片/坏%lu 发 %lu帧/%lu片/未订阅丢%lu 通知失败%lu 事件丢%lu 连接%lu/断开%lu",
       tag, st.mtu, st.ctrlSubscribed, st.audioSubscribed,
       (unsigned long)st.ctrlRx, (unsigned long)st.ctrlTx,
       (unsigned long)st.audioRxFrames, (unsigned long)st.audioRxChunks, (unsigned long)st.audioRxBad,
       (unsigned long)st.audioTxFrames, (unsigned long)st.audioTxChunks, (unsigned long)st.audioTxSkipped,
       (unsigned long)st.notifyFail, (unsigned long)st.evtDropped, (unsigned long)st.connects, (unsigned long)st.disconnects);
}

void sendCtrl(const char* json) {
  if (!ready() || !chCtrl) { LOGD(LM_BLE, "信令未发出（未连接或手机未订阅 ctrl）：%s", json); return; }
  size_t total = strlen(json);
  static uint8_t buf[CTRL_MAX + 1];
  int chunk = payloadMax();
  size_t off = 0;
  bool sentNewline = false;
  int pieces = 0;
  while (off < total || !sentNewline) {
    int n = 0;
    while (off < total && n < chunk) buf[n++] = (uint8_t)json[off++];
    if (off >= total && n < chunk) { buf[n++] = '\n'; sentNewline = true; }
    if (!chCtrl->notify(buf, n)) st.notifyFail++;
    pieces++;
  }
  st.ctrlTx++;
  if (pieces > 1) LOGD(LM_BLE, "信令 %u 字节拆 %d 包发出", (unsigned)total, pieces);
}

void sendAudio(const uint8_t* pkt, size_t len) {
  if (!isConnected || !chAudioOut || !st.audioSubscribed) { st.audioTxSkipped++; return; }
  static uint8_t buf[CTRL_MAX + 1];
  int chunk = payloadMax() - 1;
  uint8_t seq = txSeq++ & 0x1F;
  size_t off = 0; int idx = 0;
  while (off < len) {
    size_t n = len - off; if ((int)n > chunk) n = chunk;
    bool last = (off + n) >= len;
    buf[0] = (uint8_t)((seq << 3) | (last ? 0x04 : 0) | (idx & 3));
    memcpy(buf + 1, pkt + off, n);
    if (!chAudioOut->notify(buf, n + 1)) st.notifyFail++;
    st.audioTxChunks++;
    off += n; idx++;
  }
  st.audioTxFrames++;
}

}  // namespace BleLink

#endif  // ENABLE_BLE
