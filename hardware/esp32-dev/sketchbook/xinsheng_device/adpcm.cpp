#include "adpcm.h"

static const int8_t INDEX_TABLE[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
static const int16_t STEP_TABLE[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

void AdpcmCodec::encodeFrame(const int16_t* samples, uint8_t* out) {
  out[0] = 'A'; out[1] = 'D'; out[2] = 'P'; out[3] = 'C';
  out[4] = 1;
  out[5] = 0xE0;  // 480 低字节
  out[6] = 0x01;  // 480 高字节

  const int offset = 7;
  int16_t s = samples[0];
  int index = carryIndex_;
  out[offset]     = (uint8_t)(s & 0xFF);
  out[offset + 1] = (uint8_t)((s >> 8) & 0xFF);
  out[offset + 2] = (uint8_t)index;
  out[offset + 3] = 0;

  int step = STEP_TABLE[index];
  int bytePos = offset + 4;
  int buffer = 0, bufferBits = 0;
  int prev = s;

  for (int n = 1; n < ADPCM_SAMPLES_PER_FRAME; n++) {
    int diff = samples[n] - prev;
    int sign = 0;
    if (diff < 0) { sign = 8; diff = -diff; }
    int code = 0;
    int vpdiff = step >> 3;
    if (diff >= step) { code = 4; diff -= step; vpdiff += step; }
    int half = step >> 1;
    if (diff >= half) { code |= 2; diff -= half; vpdiff += half; }
    int quarter = step >> 2;
    if (diff >= quarter) { code |= 1; vpdiff += quarter; }
    prev = clamp16(sign ? prev - vpdiff : prev + vpdiff);
    index += INDEX_TABLE[code | sign];
    if (index < 0) index = 0;
    if (index > 88) index = 88;
    step = STEP_TABLE[index];
    buffer |= (code | sign) << bufferBits;
    bufferBits += 4;
    if (bufferBits >= 8) {
      out[bytePos++] = (uint8_t)(buffer & 0xFF);
      bufferBits -= 8;
      buffer >>= 8;
    }
  }
  if (bufferBits > 0) out[bytePos] = (uint8_t)(buffer & 0xFF);
  carryIndex_ = index;
}

bool AdpcmCodec::decodeFrame(const uint8_t* data, size_t len, int16_t* pcm) {
  if (len < ADPCM_PACKET_BYTES || !isPacket(data, len)) return false;
  int samples = data[5] | (data[6] << 8);
  if (samples != ADPCM_SAMPLES_PER_FRAME) return false;

  const int offset = 7;
  int valpred = (int16_t)(data[offset] | (data[offset + 1] << 8));
  int index = (int8_t)data[offset + 2];
  if (index < 0) index = 0;
  if (index > 88) index = 88;
  pcm[0] = (int16_t)valpred;

  int step = STEP_TABLE[index];
  int bytePos = offset + 4;
  int buffer = 0, bufferBits = 0;

  for (int n = 1; n < ADPCM_SAMPLES_PER_FRAME; n++) {
    if (bufferBits < 4) {
      buffer |= data[bytePos++] << bufferBits;
      bufferBits += 8;
    }
    int code = buffer & 0x0F;
    buffer >>= 4;
    bufferBits -= 4;
    index += INDEX_TABLE[code];
    if (index < 0) index = 0;
    if (index > 88) index = 88;
    int vpdiff = step >> 3;
    if (code & 4) vpdiff += step;
    if (code & 2) vpdiff += step >> 1;
    if (code & 1) vpdiff += step >> 2;
    step = STEP_TABLE[index];
    valpred = clamp16((code & 8) ? valpred - vpdiff : valpred + vpdiff);
    pcm[n] = (int16_t)valpred;
  }
  return true;
}
