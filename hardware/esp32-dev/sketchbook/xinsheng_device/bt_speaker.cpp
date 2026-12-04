// 蓝牙音箱模式实现（ESP32-A2DP 库 + Bluedroid 经典蓝牙）
//   A2DP：手机放歌 → 库解码成 PCM → 经 GuardedOut 写音频板（v19）
//   HFP ：手机电话 → 协议栈把对方语音解成 PCM（CVSD 8k / mSBC 16k 单声道）回调给我们 → 转双声道写音频板；
//         板子麦克风 → 采集任务 → 环形缓冲 → 协议栈要数据时给它 → 送到对方（v20）
// 内存（v20.2）：音箱模式下蓝牙协议栈吃掉 ~95KB，剩的不多。音频板平时只开输出（放歌路径，大缓冲），
//   电话接通时才切成收发都开（通话路径，小缓冲），挂断再切回。切换由主程序的 setPath 回调完成，只在 loop() 里做。
// 协议栈回调在蓝牙任务里触发，这里只记状态和计数，日志统一在 loop() 里打，避免在协议栈线程里做慢事。
#include "bt_speaker.h"
#include "config.h"
#include "log.h"
#if ENABLE_BT_SPEAKER
#include "BluetoothA2DPSink.h"
#include "esp_hf_client_api.h"
#include "esp_hf_client_legacy_api.h"
#include "freertos/ringbuf.h"
#include "esp_heap_caps.h"

namespace {

BluetoothA2DPSink*        sink = nullptr;
audio_tools::AudioStream* io   = nullptr;   // 音频板：write = 喇叭，readBytes = 麦克风
BtSpeaker::AudioPathFn    setPath = nullptr;
BtSpeaker::Stats          st   = {};

// ---- A2DP 状态 ----
volatile bool     isConnected = false;
volatile bool     isPlaying   = false;
volatile bool     evtConn     = false;   // 连接状态变了，loop 里打日志
volatile bool     connectedEvt = false;  // 手机刚连上（供主程序放"蓝牙已连接"提示音，取走即清）
volatile bool     evtAudio    = false;   // 播放状态变了
volatile bool     evtTitle    = false;   // 曲目名更新
volatile int      curVolume   = 40;      // 当前音量（0~127）：开机取存盘值，之后跟手机
volatile bool     evtVolume   = false;   // 手机改了音量（loop 里打日志 + 通知主程序存盘）
volatile bool     volDirty    = false;   // 有未被主程序取走的音量变化
uint32_t          lastLinkMs  = 0;       // 最近一次"有手机连着"的时刻
volatile uint32_t a2dpRate    = 44100;   // 手机放歌的采样率（库通过 setAudioInfo 告诉我们），通话结束后按它恢复

// ---- 音频路径 ----
enum AudioPath : uint8_t { PATH_MUSIC, PATH_CALL };
volatile AudioPath pathNow  = PATH_MUSIC;   // 音频板当前处于哪条路径（只在 loop 里改）
volatile AudioPath pathWant = PATH_MUSIC;   // 协议栈希望哪条路径（蓝牙任务里改）
volatile bool      musicOpen = true;        // 放歌路径可写（切路径期间关掉，A2DP 库写进来的数据直接丢）

// ---- HFP 状态 ----
volatile bool     hfConnected = false;   // 免提信令链路已建立
volatile bool     hfAudio     = false;   // 语音链路（SCO）已建立且音频板已切到通话路径：对方声音/本地麦克风在走板子
volatile bool     scoUp       = false;   // 协议栈报告语音链路已建立（还没切路径时也为 true）
volatile bool     hfRinging   = false;   // 来电振铃中
volatile bool     hfCallActive= false;   // 有通话（已接通）
volatile int      hfRate      = 8000;    // 语音采样率：CVSD 8000 / mSBC 16000
volatile int      hfSpkVol    = 10;      // 手机推下来的通话音量 0~15
volatile float    hfSpkGain   = 1.0f;    // 通话喇叭增益 = hfSpkVol/15 * BT_HFP_SPK_GAIN
volatile uint32_t farActiveUntil = 0;    // 对方在说话的时段（半双工回声抑制：其间压掉麦克风）

RingbufHandle_t   micRb    = nullptr;    // 麦克风 PCM（单声道 16 位、hfRate）等待协议栈来取
TaskHandle_t      micTask  = nullptr;
uint32_t          hfInitDueMs = 0;       // 到这个时刻再初始化免提（0 = 已处理）
bool              hfReady  = false;      // 免提客户端初始化成功
volatile bool     hfTryConnect = false;  // A2DP 连上后主动去连 HFP（老手机/旧配对记录不主动连免提时兜底）

// HFP 事件 → loop 打日志（不在蓝牙任务里打）
enum HfEvtType : uint8_t { HE_CONN, HE_AUDIO, HE_RING, HE_SETUP, HE_CALL, HE_CLIP, HE_VOL, HE_INIT };
struct HfEvt { uint8_t type; int a; char text[24]; };
QueueHandle_t hfEvtQ = nullptr;
void pushHf(uint8_t type, int a, const char* text = nullptr) {
  if (!hfEvtQ) return;
  HfEvt e = {type, a, {0}};
  if (text) strncpy(e.text, text, sizeof(e.text) - 1);
  xQueueSend(hfEvtQ, &e, 0);
}

inline int16_t clip16(int v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : (int16_t)v); }

// ---------- 给 A2DP 库的输出：放歌路径开着才真正写音频板 ----------
// 库会在启动时调 begin()、采样率变化时调 setAudioInfo()、播放时调 write()。音频板的开关我们自己管，这里 begin/end 不动它。
class GuardedOut : public audio_tools::AudioStream {
 public:
  bool begin() override { return true; }
  void end() override {}
  void setAudioInfo(audio_tools::AudioInfo info) override {
    audio_tools::AudioStream::setAudioInfo(info);
    if (info.sample_rate > 0) a2dpRate = info.sample_rate;
    if (musicOpen && io) io->setAudioInfo(info);   // 通话中不动音频板，回放歌路径时按 a2dpRate 重建
  }
  audio_tools::AudioInfo audioInfo() override {
    audio_tools::AudioInfo i; i.sample_rate = a2dpRate; i.channels = 2; i.bits_per_sample = 16; return i;
  }
  size_t write(const uint8_t* data, size_t len) override {
    if (!musicOpen || !io) return len;   // 路径没开：假装写完，别让库堵住
    return io->write(data, len);
  }
  int availableForWrite() override { return (musicOpen && io) ? io->availableForWrite() : 1024; }
  size_t readBytes(uint8_t*, size_t) override { return 0; }
  int available() override { return 0; }
};
GuardedOut guardedOut;

// ---------- A2DP 回调 ----------
void onConnection(esp_a2d_connection_state_t s, void*) {
  bool now = (s == ESP_A2D_CONNECTION_STATE_CONNECTED);
  if (now == isConnected) return;   // 协议栈启动/回连尝试时会报几次"未连接"，没变化的不理
  if (now) { st.connects++; hfTryConnect = true; } else { st.disconnects++; isPlaying = false; }
  isConnected = now;
  evtConn = true;
}

void onAudio(esp_a2d_audio_state_t s, void*) {
  bool now = (s == ESP_A2D_AUDIO_STATE_STARTED);
  if (now && !isPlaying) st.playStarts++;
  if (!now && isPlaying) st.playStops++;
  isPlaying = now;
  evtAudio = true;
}

void onMetadata(uint8_t id, const uint8_t* text) {
  if (id != ESP_AVRC_MD_ATTR_TITLE || !text) return;
  strncpy(st.title, (const char*)text, sizeof(st.title) - 1);
  st.title[sizeof(st.title) - 1] = 0;
  evtTitle = true;
}

void onVolume(int v) {
  if (v == curVolume) return;
  curVolume = v; evtVolume = true; volDirty = true;
}

// ---------- HFP 语音数据 ----------
// 对方语音（单声道 PCM）→ 双声道 + 音量 → 喇叭。协议栈每 7.5ms 左右给一小块（CVSD 120 字节 / mSBC 240 字节）
void hfIncoming(const uint8_t* buf, uint32_t len) {
  if (!io || !hfAudio) return;
  static int16_t stereo[256];   // 每次最多 128 帧
  const int16_t* mono = (const int16_t*)buf;
  uint32_t n = len / 2;
  float g = hfSpkGain;
  long sum = 0;
  for (uint32_t off = 0; off < n; off += 128) {
    uint32_t cnt = n - off < 128 ? n - off : 128;
    for (uint32_t i = 0; i < cnt; i++) {
      int s = mono[off + i];
      sum += labs(s);
      int16_t o = clip16((int)(s * g));
      stereo[2 * i] = stereo[2 * i + 1] = o;
    }
    if (!hfAudio) return;   // 切路径中，别再写
    io->write((uint8_t*)stereo, cnt * 4);
  }
  st.hfRxBytes += len;
#if ENABLE_ECHO_SUPPRESS
  if (n && sum / (long)n > ECHO_FAR_THRESHOLD) farActiveUntil = millis() + ECHO_HANGOVER_MS;
#endif
  esp_hf_client_outgoing_data_ready();   // 顺带告诉协议栈：可以来取麦克风数据了
}

// 协议栈要送给对方的麦克风数据：从环形缓冲取 len 字节。不够就不给（对方那边是一小段静音）
uint32_t hfOutgoing(uint8_t* buf, uint32_t len) {
  if (!micRb || !hfAudio) return 0;
  uint32_t got = 0;
  for (int pass = 0; pass < 2 && got < len; pass++) {   // 字节环形缓冲绕回时一次只能拿到一段，最多取两段
    size_t sz = 0;
    uint8_t* p = (uint8_t*)xRingbufferReceiveUpTo(micRb, &sz, 0, len - got);
    if (!p) break;
    memcpy(buf + got, p, sz); got += sz;
    vRingbufferReturnItem(micRb, p);
  }
  if (got == 0) return 0;
  if (got < len) memset(buf + got, 0, len - got);
  st.hfTxBytes += len;
  return len;
}

// 麦克风采集任务：通话中持续从音频板读双声道 PCM，混成单声道、加增益、回声抑制，塞进环形缓冲
void micTaskFn(void*) {
  static int16_t stereo[240];   // 120 帧双声道 = 480 字节；单声道 240 字节（16k 时 7.5ms，8k 时 15ms）
  static int16_t mono[120];
  for (;;) {
    if (!hfAudio || !io) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
    size_t need = sizeof(stereo), got = 0;
    while (got < need && hfAudio) {
      size_t n = io->readBytes((uint8_t*)stereo + got, need - got);
      if (n == 0) vTaskDelay(1);
      got += n;
    }
    if (!hfAudio) continue;
    long sum = 0;
    for (int i = 0; i < 120; i++) { int v = ((int)stereo[2 * i] + (int)stereo[2 * i + 1]) / 2; mono[i] = (int16_t)v; sum += labs(v); }
    float g = BT_HFP_MIC_GAIN;
#if ENABLE_ECHO_SUPPRESS
    // 对方在说话时压掉麦克风，切断"喇叭→麦克风"回声；本地声音明显盖过阈值时允许插话
    if (millis() < farActiveUntil && sum / 120 < ECHO_FAR_THRESHOLD * ECHO_BREAKIN_RATIO) g *= ECHO_MIC_ATTEN;
#endif
    for (int i = 0; i < 120; i++) mono[i] = clip16((int)(mono[i] * g));
    if (xRingbufferSend(micRb, mono, sizeof(mono), 0) != pdTRUE) {
      // 满了（协议栈取得慢 / 时钟偏差）：丢最旧的一块再放，把延迟压住
      size_t sz = 0; void* old = xRingbufferReceiveUpTo(micRb, &sz, 0, sizeof(mono));
      if (old) vRingbufferReturnItem(micRb, old);
      if (xRingbufferSend(micRb, mono, sizeof(mono), 0) != pdTRUE) st.hfMicDrop++;
    }
  }
}

void drainMicRb() {
  if (!micRb) return;
  size_t sz = 0; void* p;
  while ((p = xRingbufferReceiveUpTo(micRb, &sz, 0, 1024)) != nullptr) vRingbufferReturnItem(micRb, p);
}

// ---------- HFP 事件回调（蓝牙任务里）----------
void hfCallback(esp_hf_client_cb_event_t event, esp_hf_client_cb_param_t* param) {
  switch (event) {
    case ESP_HF_CLIENT_CONNECTION_STATE_EVT: {
      int s = param->conn_stat.state;
      bool now = (s == ESP_HF_CLIENT_CONNECTION_STATE_CONNECTED || s == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED);
      if (now != hfConnected) { hfConnected = now; pushHf(HE_CONN, now); }
      if (!now) { hfRinging = false; hfCallActive = false; }
      break;
    }
    case ESP_HF_CLIENT_AUDIO_STATE_EVT: {
      int s = param->audio_stat.state;
      if (s == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED || s == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) {
        hfRate = (s == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) ? 16000 : 8000;
        scoUp = true;
        st.calls++;
        pathWant = PATH_CALL;     // 音频板切通话路径 —— 由 loop() 执行，切完才置 hfAudio
        pushHf(HE_AUDIO, hfRate);
      } else if (s == ESP_HF_CLIENT_AUDIO_STATE_DISCONNECTED) {
        if (scoUp) {
          scoUp = false;
          hfAudio = false;        // 立刻停写停读
          pathWant = PATH_MUSIC;  // loop() 里切回放歌路径
          pushHf(HE_AUDIO, 0);
        }
      }
      break;
    }
    case ESP_HF_CLIENT_RING_IND_EVT:
      pushHf(HE_RING, 0);
      break;
    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT: {
      int s = param->call_setup.status;
      hfRinging = (s == ESP_HF_CALL_SETUP_STATUS_INCOMING);
      pushHf(HE_SETUP, s);
      break;
    }
    case ESP_HF_CLIENT_CIND_CALL_EVT:
      hfCallActive = (param->call.status == ESP_HF_CALL_STATUS_CALL_IN_PROGRESS);
      if (hfCallActive) hfRinging = false;
      pushHf(HE_CALL, hfCallActive);
      break;
    case ESP_HF_CLIENT_CLIP_EVT:
      pushHf(HE_CLIP, 0, param->clip.number ? param->clip.number : "");
      break;
    case ESP_HF_CLIENT_VOLUME_CONTROL_EVT:
      if (param->volume_control.type == ESP_HF_VOLUME_CONTROL_TARGET_SPK) {
        int v = param->volume_control.volume; if (v < 0) v = 0; if (v > 15) v = 15;
        hfSpkVol = v; hfSpkGain = (v / 15.0f) * BT_HFP_SPK_GAIN;
        pushHf(HE_VOL, v);
      }
      break;
    case ESP_HF_CLIENT_PROF_STATE_EVT:
      pushHf(HE_INIT, param->prof_stat.state);
      break;
    default: break;
  }
}

// ---------- 音频路径切换（只在 loop 里调）----------
void applyPath(AudioPath want) {
  if (want == pathNow || !setPath) return;
  uint32_t t0 = millis();
  size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  if (want == PATH_CALL) {
    musicOpen = false;                 // A2DP 库再写进来的先丢掉
    vTaskDelay(pdMS_TO_TICKS(60));     // 等蓝牙任务里正在进行的 write 出来
    setPath(true, hfRate);             // 主程序：重建音频板为 RXTX、小缓冲、电话采样率
    drainMicRb();
    farActiveUntil = 0;
    pathNow = PATH_CALL;
    hfAudio = scoUp;                   // 这一刻起对方语音写喇叭、麦克风开始采
    LOGI(LM_BT, "音频板切到通话路径（%d Hz，耗时 %lu ms，内存 %u -> %u）", (int)hfRate, (unsigned long)(millis() - t0),
         (unsigned)before, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  } else {
    hfAudio = false;
    vTaskDelay(pdMS_TO_TICKS(100));    // 等麦克风任务从 readBytes 里出来、对方语音回调写完
    setPath(false, a2dpRate);          // 主程序：重建音频板为 TX、大缓冲、放歌采样率
    pathNow = PATH_MUSIC;
    musicOpen = true;
    LOGI(LM_BT, "音频板切回放歌路径（%lu Hz，耗时 %lu ms，内存 %u -> %u）", (unsigned long)a2dpRate, (unsigned long)(millis() - t0),
         (unsigned)before, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  }
}

// 免提（HFP）初始化：协议栈已由 A2DP 库启动，这里只注册免提客户端 + 麦克风采集
void hfInit() {
  size_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  size_t fre = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  if (blk < BT_HFP_MIN_FREE_BLOCK) {
    LOGE(LM_BT, "内存不够开免提（最大连续块 %u < %u，空闲 %u），本次只能放歌不能接电话", (unsigned)blk, (unsigned)BT_HFP_MIN_FREE_BLOCK, (unsigned)fre);
    return;
  }
  micRb = xRingbufferCreate(BT_HFP_MIC_RB_BYTES, RINGBUF_TYPE_BYTEBUF);
  esp_err_t e1 = esp_hf_client_register_callback(hfCallback);
  esp_err_t e2 = (e1 == ESP_OK) ? esp_hf_client_init() : ESP_FAIL;
  if (e1 != ESP_OK || e2 != ESP_OK || !micRb) {
    LOGE(LM_BT, "免提（接电话）初始化失败 %d/%d，只能放歌", (int)e1, (int)e2);
    if (micRb) { vRingbufferDelete(micRb); micRb = nullptr; }
    return;
  }
  esp_hf_client_register_data_callback(hfIncoming, hfOutgoing);
  hfReady = true;
  xTaskCreatePinnedToCore(micTaskFn, "btmic", 3072, nullptr, 4, &micTask, 1);
  LOGI(LM_BT, "免提已启用：手机来电可从板子接听（开免提前内存 空闲 %u / 最大连续块 %u，现在空闲 %u）", (unsigned)fre, (unsigned)blk,
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

}  // namespace

namespace BtSpeaker {

bool begin(const char* name, audio_tools::AudioStream& output, uint8_t initialVolume, AudioPathFn pathFn) {
  io = &output;
  setPath = pathFn;
  lastLinkMs = millis();
  curVolume = initialVolume > 127 ? 127 : initialVolume;
  hfSpkGain = (hfSpkVol / 15.0f) * BT_HFP_SPK_GAIN;
  sink = new BluetoothA2DPSink(guardedOut);       // 库写到 GuardedOut，由它决定要不要真写音频板
  if (!sink) { LOGE(LM_BT, "分配 A2DP 对象失败"); return false; }
  sink->set_auto_reconnect(true);                 // 上次连过的手机开机自动回连
  sink->set_output_active_by_state(false);        // 暂停时不关 I2S，避免反复重开编解码器产生咔哒声
  sink->set_on_connection_state_changed(onConnection);
  sink->set_on_audio_state_changed(onAudio);
  sink->set_avrc_metadata_attribute_mask(ESP_AVRC_MD_ATTR_TITLE);
  sink->set_avrc_metadata_callback(onMetadata);
  sink->set_on_volumechange(onVolume);
  sink->set_volume(curVolume);                    // 开机就按上次记住的音量，不再默认满音量
  sink->start(name);
  st.sampleRate = 44100;
  hfEvtQ = xQueueCreate(16, sizeof(HfEvt));
  // 免提（HFP）不在这里开：A2DP 库的初始化是在它自己的任务里异步做的，此刻还没做完。
  // v20 在这里立刻开免提+分配麦克风缓冲，把 A2DP 初始化要的一块内存抢走，A2DP 初始化失败后自动回连一触发就空指针崩（LoadProhibited 0x10）。
  // 现在等 BT_HFP_INIT_DELAY_MS 后在 loop() 里开，且开之前先看内存够不够。
  hfInitDueMs = millis() + BT_HFP_INIT_DELAY_MS;

  LOGI(LM_BT, "蓝牙音箱已就绪，名称 \"%s\"，音量 %d/127，手机在系统蓝牙里连接即可放歌；免提（接电话）%d 毫秒后启用", name, (int)curVolume, (int)BT_HFP_INIT_DELAY_MS);
  return true;
}

void loop() {
  if (!sink) return;
  uint32_t now = millis();
  if (hfInitDueMs && (int32_t)(now - hfInitDueMs) >= 0) { hfInitDueMs = 0; hfInit(); }
  applyPath(pathWant);

  if (evtConn) {
    evtConn = false;
    lastLinkMs = now;
    if (isConnected) {
      LOGI(LM_BT, "手机已连接（第 %lu 次），音量按记住的 %d/127 同步给手机", (unsigned long)st.connects, (int)curVolume);
      sink->set_volume(curVolume);   // 重连后把板子记住的音量报给手机，手机音量条与板子一致
      connectedEvt = true;
    } else {
      LOGI(LM_BT, "手机已断开，等待重连");
    }
  }
  if (evtAudio) {
    evtAudio = false;
    st.sampleRate = sink->sample_rate();
    if (isPlaying) LOGI(LM_BT, "开始播放，采样率 %lu", (unsigned long)st.sampleRate);
    else           LOGI(LM_BT, "播放暂停/停止");
  }
  if (evtTitle)  { evtTitle = false; LOGD(LM_BT, "曲目：%s", st.title); }
  if (evtVolume) { evtVolume = false; LOGD(LM_BT, "手机音量 -> %d/127", (int)curVolume); }

  // A2DP 连上 2 秒后手机还没主动连免提：板子主动去连（手机是在 v19 配对的、当时板子还没有免提能力时会这样）
  static uint32_t a2dpUpAt = 0;
  if (hfTryConnect) { hfTryConnect = false; a2dpUpAt = now; }
  if (a2dpUpAt && now - a2dpUpAt > 2000 && (hfReady || !hfInitDueMs)) {   // 免提还没初始化完就再等等
    a2dpUpAt = 0;
    if (isConnected && !hfConnected && hfReady) {
      esp_err_t e = esp_hf_client_connect(*sink->get_current_peer_address());
      LOGI(LM_BT, "手机未主动连免提，板子主动连接 -> %s", e == ESP_OK ? "已发起" : "失败（手机端可能需要忘记设备重新配对）");
    }
  }

  // 来电自动接听：响铃 BT_HFP_AUTO_ANSWER_MS 后板子自己接（等于自动短按 KEY2）。板子接的电话，手机会把声音直接给板子
  static uint32_t ringStartMs = 0; static bool autoAnswered = false;
  if (hfRinging) {
    if (!ringStartMs) { ringStartMs = now; autoAnswered = false; }
    if (BT_HFP_AUTO_ANSWER_MS > 0 && !autoAnswered && now - ringStartMs >= (uint32_t)BT_HFP_AUTO_ANSWER_MS) {
      autoAnswered = true;
      esp_err_t r = esp_hf_client_answer_call();
      LOGI(LM_BT, "来电响铃 %lu 秒无人接，板子自动接听 -> %s", (unsigned long)((now - ringStartMs) / 1000), r == ESP_OK ? "已发出" : "失败");
    }
  } else ringStartMs = 0;

  // 兜底：在手机上接听的电话，有的手机会把声音留在自己听筒（接通后语音链路没到板子）。接通 1.5 秒还没到板子，就主动要过来一次
#if BT_HFP_PULL_AUDIO
  static uint32_t callActiveSince = 0; static bool pulled = false;
  if (hfCallActive) {
    if (!callActiveSince) { callActiveSince = now; pulled = false; }
    if (!scoUp && !pulled && now - callActiveSince >= 1500) {
      pulled = true;
      esp_err_t r = esp_hf_client_connect_audio(*sink->get_current_peer_address());
      LOGI(LM_BT, "接通后声音在手机听筒上，板子主动把通话声音接过来 -> %s（客户仍可在手机上切回听筒）", r == ESP_OK ? "已发出" : "失败");
    }
  } else callActiveSince = 0;
#endif

  HfEvt e;
  while (hfEvtQ && xQueueReceive(hfEvtQ, &e, 0) == pdTRUE) {
    switch (e.type) {
      case HE_INIT:  LOGD(LM_BT, "免提客户端 %s", e.a == ESP_HF_INIT_SUCCESS ? "初始化完成" : "状态变化"); break;
      case HE_CONN:  LOGI(LM_BT, e.a ? "免提已连接：手机来电会从板子响铃，可在板子上接听" : "免提已断开"); if (e.a) lastLinkMs = now; break;
      case HE_AUDIO: if (e.a) LOGI(LM_BT, "通话语音链路已建立（%s %d Hz）：对方声音从喇叭出、板子麦克风送给对方", e.a == 16000 ? "宽带 mSBC" : "窄带 CVSD", e.a);
                     else     LOGI(LM_BT, "通话语音链路已断开");
                     break;
      case HE_RING:  if (BT_HFP_AUTO_ANSWER_MS > 0) LOGI(LM_BT, "来电振铃…（响 %d 秒后自动接听，或短按模式键立刻接）", BT_HFP_AUTO_ANSWER_MS / 1000);
                     else                          LOGI(LM_BT, "来电振铃… 短按模式键或在手机上接听");
                     break;
      case HE_SETUP: if (e.a == ESP_HF_CALL_SETUP_STATUS_INCOMING) LOGI(LM_BT, "有来电");
                     else if (e.a == ESP_HF_CALL_SETUP_STATUS_IDLE) LOGD(LM_BT, "呼叫建立阶段结束");
                     else LOGI(LM_BT, "手机正在拨出电话");
                     break;
      case HE_CALL:  LOGI(LM_BT, e.a ? "通话已接通" : "通话结束"); break;
      case HE_CLIP:  LOGI(LM_BT, "来电号码 %s", e.text); break;
      case HE_VOL:   LOGD(LM_BT, "通话音量 -> %d/15", e.a); break;
    }
  }
  if (isConnected || hfConnected) lastLinkMs = now;
}

bool     connected()   { return isConnected || hfConnected; }
bool     playing()     { return isPlaying; }
uint32_t idleSinceMs() { return (isConnected || hfConnected) ? 0 : millis() - lastLinkMs; }
int      volume()      { return curVolume; }
bool     takeVolumeChange(int& v) { if (!volDirty) return false; volDirty = false; v = curVolume; return true; }
bool     ringing()     { return hfRinging; }
bool     inCall()      { return scoUp || hfCallActive; }
bool     takeConnected() { if (!connectedEvt) return false; connectedEvt = false; return true; }
uint32_t musicRate()   { return a2dpRate; }

// 主程序要往音频板写提示音：暂时把放歌路径关上（A2DP 库这期间写进来的数据丢掉），放完再打开。
// 正在通话路径 / 语音链路上则不给（返回 false，主程序不放）
bool holdMusic(bool hold) {
  if (pathNow != PATH_MUSIC || hfAudio) return false;
  if (hold) { musicOpen = false; vTaskDelay(pdMS_TO_TICKS(60)); }   // 等蓝牙任务里正在进行的 write 出来
  else musicOpen = true;
  return true;
}

bool keyShortPress() {
  if (!hfConnected) return false;
  if (hfRinging)    { LOGI(LM_BT, "短按模式键：接听来电"); esp_hf_client_answer_call(); return true; }
  if (hfCallActive) { LOGI(LM_BT, "短按模式键：挂断");     esp_hf_client_reject_call(); return true; }
  return false;
}

const Stats& stats()   { return st; }

void logStats(const char* tag) {
  LOGD(LM_BT, "%s：连接%lu/断开%lu 播放%lu/停止%lu 采样率%lu 音量%d 曲目\"%s\" | 免提%s 通话%lu次 收%luB 发%luB 麦丢%lu 内存%u", tag,
       (unsigned long)st.connects, (unsigned long)st.disconnects, (unsigned long)st.playStarts, (unsigned long)st.playStops,
       (unsigned long)st.sampleRate, (int)curVolume, st.title,
       !hfReady ? "未启用" : (hfConnected ? "已连" : "未连"), (unsigned long)st.calls, (unsigned long)st.hfRxBytes, (unsigned long)st.hfTxBytes, (unsigned long)st.hfMicDrop,
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

}  // namespace BtSpeaker

#else  // ENABLE_BT_SPEAKER == 0：空实现，主程序不用改
namespace BtSpeaker {
static Stats st = {};
bool     begin(const char*, audio_tools::AudioStream&, uint8_t, AudioPathFn) { return false; }
void     loop() {}
bool     connected()   { return false; }
bool     playing()     { return false; }
uint32_t idleSinceMs() { return 0; }
int      volume()      { return 0; }
bool     takeVolumeChange(int&) { return false; }
bool     ringing()     { return false; }
bool     inCall()      { return false; }
bool     takeConnected() { return false; }
uint32_t musicRate()   { return 44100; }
bool     holdMusic(bool) { return false; }
bool     keyShortPress() { return false; }
const Stats& stats()   { return st; }
void     logStats(const char*) {}
}
#endif
