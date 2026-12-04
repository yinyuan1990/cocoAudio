#pragma once
// 蓝牙音箱模式：手机系统蓝牙连上板子 —— A2DP 放歌（v19）+ HFP 免提接电话（v20）
// 手机来电：板子喇叭响铃（手机推的铃声）→ 手机上接听或短按板上模式键接听 → 对方声音从板子出、板子麦克风的声音送给对方
//
// 音频板的两种"路径"（v20.2 起，由主程序通过 AudioPathFn 切换，内存紧张所以不能一直收发都开）：
//   放歌路径：只出声（TX），大缓冲，采样率跟手机（44.1k/48k）
//   通话路径：收发都开（RXTX），小缓冲，采样率 8k/16k 跟电话
#include <Arduino.h>
#include "AudioTools.h"

namespace BtSpeaker {
struct Stats {
  uint32_t connects, disconnects;   // 手机连接 / 断开次数
  uint32_t playStarts, playStops;   // 开始播放 / 停止播放次数
  uint32_t sampleRate;              // 当前流采样率（44100 / 48000 …）
  char     title[64];               // 手机推来的曲目名（有就显示，方便确认"在放哪首"）
  uint32_t calls;                   // 通过板子接过的电话次数（语音链路建立次数）
  uint32_t hfRxBytes, hfTxBytes;    // 通话中收到 / 发出的 PCM 字节数
  uint32_t hfMicDrop;               // 麦克风数据来不及送、被丢的次数
};
// 主程序实现：把音频板切到"通话路径"(call=true, rate=8000/16000) 或"放歌路径"(call=false, rate=44100/48000)
typedef void (*AudioPathFn)(bool call, uint32_t rate);

bool     begin(const char* name, audio_tools::AudioStream& io, uint8_t initialVolume, AudioPathFn setPath);   // 启动协议栈并可被发现；initialVolume 0~127
void     loop();                       // 主循环里调用：派发日志、维护功放开关、切音频路径
bool     connected();                  // 手机已连上（A2DP 或 HFP 任一）
bool     playing();                    // 手机正在推音频（放歌）
uint32_t idleSinceMs();                // 距上次"有手机连着"过了多久（用于无人连接自动回对讲）
int      volume();                     // 当前音量 0~127
bool     takeVolumeChange(int& v);     // 手机改过音量则返回 true 并给出新值（每次改动只返回一次），供主程序存盘

// ---- 电话（HFP）----
bool     ringing();                    // 手机正在来电（还没接）
bool     inCall();                     // 通话中（语音走板子）
bool     keyShortPress();              // 模式键短按：来电则接听、通话中则挂断；返回是否被电话功能消费掉

// ---- 提示音（v26）----
bool     takeConnected();              // 手机刚连上则返回 true（每次连接只返回一次），主程序据此放"蓝牙已连接"
uint32_t musicRate();                  // 放歌路径当前采样率（44100/48000），提示音按它重采样
bool     holdMusic(bool hold);         // true = 暂时关掉放歌路径让主程序写提示音；false = 恢复。正在通话则返回 false（别放）
const Stats& stats();
void     logStats(const char* tag);
}  // namespace BtSpeaker
