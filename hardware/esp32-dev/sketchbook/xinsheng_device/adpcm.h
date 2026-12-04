#pragma once
#include <stdint.h>
#include <stddef.h>

// IMA-ADPCM，与 App 端 AdpcmCodec.kt 逐字节一致
#define ADPCM_PACKET_BYTES     251
#define ADPCM_SAMPLES_PER_FRAME 480
#define ADPCM_PCM_FRAME_BYTES  960

class AdpcmCodec {
 public:
  // 通话开始时调用：编码器的步长索引跨帧连续，需复位为 0
  void reset() { carryIndex_ = 0; }

  // 480 个 int16 PCM -> 251 字节包
  void encodeFrame(const int16_t* pcm, uint8_t* out);

  // 251 字节包 -> 480 个 int16 PCM。返回 false 表示不是合法包
  bool decodeFrame(const uint8_t* pkt, size_t len, int16_t* pcm);

  static bool isPacket(const uint8_t* d, size_t len) {
    return len >= 8 && d[0] == 'A' && d[1] == 'D' && d[2] == 'P' && d[3] == 'C';
  }

 private:
  int carryIndex_ = 0;
  static int16_t clamp16(int v) { return v > 32767 ? 32767 : (v < -32768 ? -32768 : v); }
};
