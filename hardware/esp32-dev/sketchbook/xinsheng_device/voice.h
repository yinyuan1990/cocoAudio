#pragma once
// 语音提示播放（v26）：把 voice_prompts.h 里预先合成好的 8kHz ADPCM 片段解码 -> 重采样到音频板当前采样率 -> 立体声 -> 写喇叭。
// 阻塞到放完（每句 1.3 秒左右 + VOICE_TAIL_MS 静音）。谁调用谁负责：此刻没有别人在写音频板、功放已开。
#include <Arduino.h>
#include "AudioTools.h"
#include "voice_prompts.h"

namespace Voice {
// outRate：音频板当前采样率（对讲模式 8000；音箱模式 44100/48000 跟手机）。gain：软件增益（1.0 = 原样）
void play(audio_tools::AudioStream& out, uint32_t outRate, const VoiceClip& clip, float gain);
}
