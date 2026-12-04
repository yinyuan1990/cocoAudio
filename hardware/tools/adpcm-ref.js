// App 端 AdpcmCodec.kt 的逐行 JS 转写，用于给 ESP32 移植做对照
const INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8];
const STEP_TABLE = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
  73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
  449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
  2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
  9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767];
const N = 480;
const clamp16 = v => v > 32767 ? 32767 : v < -32768 ? -32768 : v;
let carryIndex = 0;

function encode(samples) {
  const out = new Uint8Array(251);
  out[0] = 65; out[1] = 68; out[2] = 80; out[3] = 67; out[4] = 1; out[5] = 0xE0; out[6] = 0x01;
  const offset = 7, s = samples[0];
  let index = carryIndex;
  out[offset] = s & 0xFF; out[offset + 1] = (s >> 8) & 0xFF; out[offset + 2] = index; out[offset + 3] = 0;
  let step = STEP_TABLE[index], bytePos = offset + 4, buffer = 0, bufferBits = 0, prev = s;
  for (let n = 1; n < N; n++) {
    let diff = samples[n] - prev, sign = 0;
    if (diff < 0) { sign = 8; diff = -diff; }
    let code = 0, vpdiff = step >> 3;
    if (diff >= step) { code = 4; diff -= step; vpdiff += step; }
    const half = step >> 1;
    if (diff >= half) { code |= 2; diff -= half; vpdiff += half; }
    const quarter = step >> 2;
    if (diff >= quarter) { code |= 1; vpdiff += quarter; }
    prev = clamp16(sign ? prev - vpdiff : prev + vpdiff);
    index += INDEX_TABLE[code | sign];
    if (index < 0) index = 0; if (index > 88) index = 88;
    step = STEP_TABLE[index];
    buffer |= (code | sign) << bufferBits; bufferBits += 4;
    if (bufferBits >= 8) { out[bytePos] = buffer & 0xFF; bufferBits -= 8; buffer >>= 8; bytePos++; }
  }
  if (bufferBits > 0) out[bytePos] = buffer & 0xFF;
  carryIndex = index;
  return out;
}

function decode(data) {
  const offset = 7, pcm = new Int16Array(N);
  let valpred = (data[offset] | (data[offset + 1] << 8)) << 16 >> 16;
  let index = data[offset + 2] << 24 >> 24;
  if (index < 0) index = 0; if (index > 88) index = 88;
  pcm[0] = valpred;
  let step = STEP_TABLE[index], bytePos = offset + 4, buffer = 0, bufferBits = 0;
  for (let n = 1; n < N; n++) {
    if (bufferBits < 4) { buffer |= data[bytePos] << bufferBits; bufferBits += 8; bytePos++; }
    const code = buffer & 0x0F; buffer >>= 4; bufferBits -= 4;
    index += INDEX_TABLE[code];
    if (index < 0) index = 0; if (index > 88) index = 88;
    let vpdiff = step >> 3;
    if (code & 4) vpdiff += step;
    if (code & 2) vpdiff += step >> 1;
    if (code & 1) vpdiff += step >> 2;
    step = STEP_TABLE[index];
    valpred = clamp16((code & 8) ? valpred - vpdiff : valpred + vpdiff);
    pcm[n] = valpred;
  }
  return pcm;
}

// 与固件自检完全相同的信号：440Hz 正弦，幅度 8000，8kHz，1 帧
const src = new Int16Array(N);
for (let i = 0; i < N; i++) src[i] = Math.trunc(8000.0 * Math.sin(2 * Math.PI * 440.0 * i / 8000.0));
carryIndex = 0;
const pkt = encode(src);
const dst = decode(pkt);
let maxErr = 0, maxAt = -1, tailMax = 0;
for (let i = 0; i < N; i++) { const e = Math.abs(src[i] - dst[i]); if (e > maxErr) { maxErr = e; maxAt = i; } if (i >= 40 && e > tailMax) tailMax = e; }
console.log(`参考实现(Kotlin 转写): 第1帧 最大误差 ${maxErr} (在第 ${maxAt} 个采样), 第 40 采样之后最大误差 ${tailMax}`);
const first = Array.from(dst.slice(0, 16)).join(',');
console.log(`前16个解码值: ${first}`);
console.log(`前16个原始值: ${Array.from(src.slice(0, 16)).join(',')}`);
// 连续第二帧（索引已预热）的误差
const pkt2 = encode(src); const dst2 = decode(pkt2);
let m2 = 0; for (let i = 0; i < N; i++) m2 = Math.max(m2, Math.abs(src[i] - dst2[i]));
console.log(`第2帧(索引已预热) 最大误差 ${m2}`);
let sum = 0; for (const b of pkt) sum = (sum + b) & 0xFFFF;
console.log(`第1帧 251 字节校验和(16bit 累加) = ${sum}`);
