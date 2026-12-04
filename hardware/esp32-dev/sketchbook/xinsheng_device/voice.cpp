#include "voice.h"
#include "adpcm.h"
#include "config.h"
#include <pgmspace.h>

namespace {
inline int16_t clip16(int v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : (int16_t)v); }

// 把一块立体声 PCM 全部写进音频板（I2S 写满时会阻塞，正常一次写完；防御性地循环）
void writeAll(audio_tools::AudioStream& out, const int16_t* stereo, size_t samples) {
  const uint8_t* p = (const uint8_t*)stereo;
  size_t left = samples * sizeof(int16_t);
  int stall = 0;
  while (left > 0) {
    size_t n = out.write(p, left);
    if (n == 0) { if (++stall > 50) return; vTaskDelay(1); continue; }
    stall = 0; p += n; left -= n;
  }
}
}  // namespace

void Voice::play(audio_tools::AudioStream& out, uint32_t outRate, const VoiceClip& clip, float gain) {
  if (!clip.data || clip.len < ADPCM_PACKET_BYTES || outRate < 8000) return;
  AdpcmCodec dec;
  int16_t pcm[ADPCM_SAMPLES_PER_FRAME];
  uint8_t pkt[ADPCM_PACKET_BYTES];
  // 输出按小块写（480 个立体声采样 = 1920 字节），音箱模式内存紧，别一次分配整帧重采样后的大缓冲
  const size_t CHUNK = 480;
  int16_t* stereo = (int16_t*)malloc(CHUNK * 2 * sizeof(int16_t));
  if (!stereo) return;

  // 线性插值重采样：pos 是源采样位置（Q16 定点），每输出一个采样前进 8000/outRate
  const uint32_t stepQ16 = (uint32_t)(((uint64_t)8000 << 16) / outRate);
  uint32_t posQ16 = 0;
  size_t n = 0;
  for (size_t off = 0; off + ADPCM_PACKET_BYTES <= clip.len; off += ADPCM_PACKET_BYTES) {
    memcpy_P(pkt, clip.data + off, ADPCM_PACKET_BYTES);
    if (!dec.decodeFrame(pkt, ADPCM_PACKET_BYTES, pcm)) break;
    while ((posQ16 >> 16) < ADPCM_SAMPLES_PER_FRAME) {
      uint32_t i = posQ16 >> 16, f = posQ16 & 0xFFFF;
      int a = pcm[i];
      int b = (i + 1 < ADPCM_SAMPLES_PER_FRAME) ? pcm[i + 1] : a;   // 帧尾用保持，跨帧误差可忽略
      int v = a + (int)(((int64_t)(b - a) * f) >> 16);
      int16_t s = clip16((int)(v * gain));
      stereo[2 * n] = stereo[2 * n + 1] = s;
      if (++n == CHUNK) { writeAll(out, stereo, n * 2); n = 0; }
      posQ16 += stepQ16;
    }
    posQ16 -= (uint32_t)ADPCM_SAMPLES_PER_FRAME << 16;
  }
  if (n) { writeAll(out, stereo, n * 2); n = 0; }
  // 尾部静音：把 I2S DMA 缓冲里的尾音推出来再由调用方关功放
  memset(stereo, 0, CHUNK * 2 * sizeof(int16_t));
  uint32_t tailSamples = outRate * VOICE_TAIL_MS / 1000;
  while (tailSamples > 0) {
    size_t k = tailSamples < CHUNK ? tailSamples : CHUNK;
    writeAll(out, stereo, k * 2);
    tailSamples -= k;
  }
  free(stereo);
}
