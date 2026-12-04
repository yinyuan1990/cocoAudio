#pragma once
// 手机 App 与板子的 BLE 直连传输层：一条 ctrl(JSON) + 两条语音(audio_in/audio_out)。
// 协议见 cocoAudio/docs/BLE直连对接说明.md。所有回调都在调用 BleLink::loop() 的任务里触发，
// 蓝牙协议栈线程只往队列里塞数据，不直接碰音频/WS。
#include <Arduino.h>
#include <functional>

namespace BleLink {

struct Callbacks {
  std::function<void(bool connected)>                 onLink;   // 手机连上 / 断开
  std::function<void(const char* json)>               onCtrl;   // 收到一条完整 JSON（不含结尾 \n）
  std::function<void(const uint8_t* pkt, size_t len)> onAudio;  // 收到一帧完整语音包（251 字节）
};

// 运行统计（排查蓝牙问题用；连接断开时清零一部分，累计项不清）
struct Stats {
  uint32_t connects, disconnects;      // 累计连接/断开次数
  uint32_t ctrlRx, ctrlTx;             // 信令条数
  uint32_t audioRxFrames, audioRxChunks, audioRxBad;   // 收语音：完整帧 / 分片 / 拼装失败（乱序、丢片、长度不对）
  uint32_t audioTxFrames, audioTxChunks, audioTxSkipped; // 发语音：帧 / 分片 / 因手机未订阅而丢弃
  uint32_t evtDropped;                 // 主循环没跟上、事件队列满丢掉的条数
  uint32_t notifyFail;                 // 协议栈拒收的通知次数（发送太快、缓冲满）
  uint16_t mtu;
  bool     ctrlSubscribed, audioSubscribed;
};

bool begin(const char* name, const Callbacks& cb);   // 初始化协议栈并开始广播
void loop();                                         // 派发队列中的事件，需在主循环里频繁调用
bool connected();
bool ready();                                        // 已连接且手机已订阅 ctrl 通知
int  mtu();
void sendCtrl(const char* json);                     // 自动补 \n 并分包
void sendAudio(const uint8_t* pkt, size_t len);      // 自动分包（1 字节头）
const Stats& stats();
void logStats(const char* tag);                      // 把统计打一行日志（蓝牙模块，调试级）

}  // namespace BleLink
