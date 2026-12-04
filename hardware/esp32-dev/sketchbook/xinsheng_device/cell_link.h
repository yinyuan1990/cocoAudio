#pragma once
// 4G 链路（v21 起）：板子 ←串口→ 合宙 Air780EHV 模块 ←4G→ 服务器
// 模块里跑我们的 Lua 程序（esp32-dev/air780ehv/main.lua），它自己连 4G、自己连服务器的 WebSocket，
// 然后做"透明桥"：板子从串口发给它的每一帧就是一条 WebSocket 消息（文本/二进制），服务器发下来的每条消息原样从串口给板子。
// 所以板子这边的信令、语音协议一个字不用改，只是"发到 WiFi 的 WebSocket"换成"发到串口"。
//
// 串口帧格式（两个方向一样）：
//   A5 | type(1) | len(2 小端) | payload(len) | chk(1)     chk = type ^ len低 ^ len高 ^ payload 逐字节异或
//   type：0x01 文本消息  0x02 二进制消息  0x03 通话下行 PCM（模块→板子，chk 只算头 3 字节）  0x10 模块状态(JSON, 模块→板子)  0x11 配置(JSON, 板子→模块: url/dev)
//         0x12 控制(JSON, 板子→模块: cmd=status/reboot/ws_on/ws_off/cc_accept/cc_hangup/cc_vol)  0x7E ping  0x7F pong
//
// 电话卡接电话（v21b）：模块自己跑 VoLTE，来电时状态帧里 call=ringing 立刻发过来，板子按"先来先占线"决定
//   接（cc_accept）还是拒（cc_hangup）；通话声音走模块自己的喇叭/麦克风（AirAUDIO_1000），不经过板子。
#include <Arduino.h>

namespace CellLink {
enum CallState : uint8_t { CALL_IDLE = 0, CALL_RINGING, CALL_ACTIVE };
struct Callbacks {
  void (*onText)(const uint8_t* payload, size_t len);     // 服务器发来的文本消息（JSON 信令）
  void (*onBinary)(uint8_t* payload, size_t len);         // 服务器发来的二进制消息（ADPCM 语音）
  void (*onServerLink)(bool up);                          // 模块与服务器的 WebSocket 连上 / 断开
  void (*onCall)(CallState state, const char* number);    // 电话卡来电 / 接通 / 结束（状态变化时回调一次）
  void (*onPcm)(const int16_t* samples, size_t n);        // 电话卡通话下行 PCM（对方声音，16bit 单声道，8k/16k 由网络定，v21d）
};
struct Status {
  bool     present;     // 模块在线（最近 CELL_PRESENT_TIMEOUT_MS 内收到过它的帧）
  bool     netReady;    // 4G 已拿到 IP
  bool     wsUp;        // 模块已连上服务器
  int      csq;         // 信号 0~31（99 = 未知）
  char     iccid[24];   // SIM 卡号
  char     imei[20];
  char     ver[16];     // 模块 Lua 程序版本
  CallState call;       // 电话卡通话状态
  char     callNum[24]; // 来电号码
  bool     ccReady;     // 模块电话功能就绪（VoLTE 注册好）
  bool     audioOk;     // 模块音频（ES8311 + 功放板）初始化成功
  int      quality;     // 模块上报的通话质量 cc.quality()：0 没在通话，1 = 8k，2 = 16k
  uint32_t rxFrames, txFrames, badFrames, drops, pcmFrames;
  uint32_t lastRxMs;
};

bool begin(HardwareSerial& port, int rxPin, int txPin, uint32_t baud, const Callbacks& cbs);
bool begin(HardwareSerial& port, int rxPin, int txPin, uint32_t baud, const Callbacks& cbs, size_t rxBuf, size_t txBuf);   // 指定串口缓冲大小（音箱模式用小缓冲省内存）
void loop();                                  // 主循环里调用：收帧、派发、心跳
void configure(const char* wsUrl, const char* deviceId);   // 告诉模块连哪个服务器（每次模块上线都会自动重发）
void setServerEnabled(bool on);               // 让模块连 / 断服务器（板子走 WiFi 时叫它断开，免得服务器上同一设备两条连接）
bool sendText(const char* s, size_t len);     // 经模块发一条 WebSocket 文本消息
bool sendBinary(const uint8_t* p, size_t len);
bool present();                               // 模块在（串口有回应）
bool netReady();                              // 4G 网络就绪
bool wsUp();                                  // 模块 ↔ 服务器 已连
bool callAccept();                            // 接听电话卡来电
bool callHangup();                            // 拒接 / 挂断电话卡通话
bool callSetVolume(int spk, int mic);         // 模块喇叭 / 麦克风音量 0~100（-1 = 不改）
const Status& status();
void logStats(const char* tag);
}  // namespace CellLink
