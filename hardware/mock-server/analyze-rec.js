/**
 * 抓包分析：从服务器下载最近一次录音，解码为 WAV，并给出噪声诊断。
 * 用法：node analyze-rec.js [device_id]      （默认 123456，取最新一组）
 *       node analyze-rec.js --start 123456 40 （先让服务器开始录 40 秒，随后再运行本脚本分析）
 * 输出目录：mock-server/rec/
 */
const http = require('http');
const fs = require('fs');
const path = require('path');

const HOST = '47.112.149.119', PORT = 40000;
const OUT = path.join(__dirname, 'rec');
fs.mkdirSync(OUT, { recursive: true });

// ---- ADPCM 解码（与 adpcm-ref.js 一致）----
const INDEX_TABLE = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8];
const STEP_TABLE = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767];
const clamp16 = v => v > 32767 ? 32767 : v < -32768 ? -32768 : v;
function decodeFrame(d) {
  const N = 480, pcm = new Int16Array(N), off = 7;
  let valpred = (d[off] | (d[off + 1] << 8)) << 16 >> 16, index = d[off + 2] << 24 >> 24;
  index = Math.max(0, Math.min(88, index)); pcm[0] = valpred;
  let step = STEP_TABLE[index], pos = off + 4, buf = 0, bits = 0;
  for (let n = 1; n < N; n++) {
    if (bits < 4) { buf |= d[pos++] << bits; bits += 8; }
    const code = buf & 0xF; buf >>= 4; bits -= 4;
    index = Math.max(0, Math.min(88, index + INDEX_TABLE[code]));
    let vp = step >> 3; if (code & 4) vp += step; if (code & 2) vp += step >> 1; if (code & 1) vp += step >> 2;
    step = STEP_TABLE[index];
    valpred = clamp16((code & 8) ? valpred - vp : valpred + vp); pcm[n] = valpred;
  }
  return pcm;
}
function wav(pcm, file) {
  const h = Buffer.alloc(44); const bytes = pcm.length * 2;
  h.write('RIFF', 0); h.writeUInt32LE(36 + bytes, 4); h.write('WAVE', 8); h.write('fmt ', 12);
  h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(1, 22); h.writeUInt32LE(8000, 24);
  h.writeUInt32LE(16000, 28); h.writeUInt16LE(2, 32); h.writeUInt16LE(16, 34); h.write('data', 36); h.writeUInt32LE(bytes, 40);
  fs.writeFileSync(file, Buffer.concat([h, Buffer.from(pcm.buffer)]));
}

// ---- HTTP 小工具 ----
function req(method, p, body, token, binary) {
  return new Promise((resolve, reject) => {
    const r = http.request({ host: HOST, port: PORT, path: p, method, headers: { 'Content-Type': 'application/json', ...(token ? { 'x-token': token } : {}) } }, res => {
      const chunks = []; res.on('data', c => chunks.push(c)); res.on('end', () => { const b = Buffer.concat(chunks); resolve(binary ? b : JSON.parse(b.toString() || 'null')); });
    });
    r.on('error', reject); if (body) r.write(JSON.stringify(body)); r.end();
  });
}

// ---- 原地基-2 FFT ----
function fft(re, im) {
  const n = re.length;
  for (let i = 1, j = 0; i < n; i++) { let bit = n >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit; if (i < j) { [re[i], re[j]] = [re[j], re[i]]; [im[i], im[j]] = [im[j], im[i]]; } }
  for (let len = 2; len <= n; len <<= 1) {
    const ang = -2 * Math.PI / len, wr = Math.cos(ang), wi = Math.sin(ang);
    for (let i = 0; i < n; i += len) {
      let cr = 1, ci = 0;
      for (let j = 0; j < len / 2; j++) {
        const ur = re[i + j], ui = im[i + j], vr = re[i + j + len / 2] * cr - im[i + j + len / 2] * ci, vi = re[i + j + len / 2] * ci + im[i + j + len / 2] * cr;
        re[i + j] = ur + vr; im[i + j] = ui + vi; re[i + j + len / 2] = ur - vr; im[i + j + len / 2] = ui - vi;
        const t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
      }
    }
  }
}

// ---- 诊断 ----
function analyze(label, frames, timing) {
  if (!frames.length) { console.log(`\n[${label}] 没有帧`); return; }
  const levels = [], all = [];
  let boundaryJumps = 0, intraDiffSum = 0, intraN = 0, clipped = 0, prevLast = null, dcSum = 0;
  for (const f of frames) {
    const p = decodeFrame(f); all.push(p);
    let s = 0; for (let i = 0; i < p.length; i++) { s += Math.abs(p[i]); dcSum += p[i]; if (Math.abs(p[i]) >= 32700) clipped++; if (i) { intraDiffSum += Math.abs(p[i] - p[i - 1]); intraN++; } }
    levels.push(s / p.length);
    if (prevLast !== null && Math.abs(p[0] - prevLast) > 3000) boundaryJumps++;
    prevLast = p[p.length - 1];
  }
  const sorted = [...levels].sort((a, b) => a - b);
  const pct = q => sorted[Math.min(sorted.length - 1, Math.floor(q * sorted.length))];
  const floor = pct(0.1), median = pct(0.5), loud = pct(0.9);
  const total = all.reduce((n, p) => n + p.length, 0), dc = dcSum / total;
  const pcm = new Int16Array(total); let o = 0; for (const p of all) { pcm.set(p, o); o += p.length; }

  // 高频占比（粗略）：一阶差分能量 / 信号能量，越大越"沙沙"
  let e = 0, de = 0; for (let i = 1; i < pcm.length; i++) { e += pcm[i] * pcm[i]; de += (pcm[i] - pcm[i - 1]) ** 2; }
  const hf = e ? de / e : 0;
  // 帧间隔抖动
  let gaps = ''; if (timing && timing.length > 2) { const d = []; for (let i = 1; i < timing.length; i++) d.push(timing[i] - timing[i - 1]); d.sort((a, b) => a - b); gaps = `帧间隔 中位 ${d[Math.floor(d.length / 2)]}ms  最大 ${d[d.length - 1]}ms  >150ms 的有 ${d.filter(x => x > 150).length} 次`; }

  console.log(`\n[${label}] ${frames.length} 帧 ≈ ${(frames.length * 0.06).toFixed(1)} 秒`);
  console.log(`  电平(平均振幅, 满幅32767)：底噪(10%) ${floor.toFixed(0)}  中位 ${median.toFixed(0)}  说话(90%) ${loud.toFixed(0)}  => 信噪比约 ${(20 * Math.log10((loud + 1) / (floor + 1))).toFixed(1)} dB`);
  console.log(`  直流偏移 ${dc.toFixed(0)}  削顶采样 ${clipped}  帧边界跳变(>3000) ${boundaryJumps} 次  高频占比 ${hf.toFixed(3)}`);
  if (gaps) console.log(`  ${gaps}`);
  // 语音帧的长期平均频谱（只取电平 > 中位*3 的帧），看各频段能量占比："气声/沙沙"表现为 2~4kHz 占比偏高
  const speechFrames = all.filter((p, i) => levels[i] > Math.max(median * 3, 50));
  if (speechFrames.length >= 5) {
    const NFFT = 512, bands = [[0, 300], [300, 1000], [1000, 2000], [2000, 3000], [3000, 4000]], acc = new Float64Array(NFFT / 2);
    const re = new Float64Array(NFFT), im = new Float64Array(NFFT);
    for (const p of speechFrames) {
      for (let i = 0; i < NFFT; i++) { const w = 0.5 - 0.5 * Math.cos(2 * Math.PI * i / NFFT); re[i] = (i < p.length ? p[i] : 0) * w; im[i] = 0; }
      fft(re, im);
      for (let k = 0; k < NFFT / 2; k++) acc[k] += re[k] * re[k] + im[k] * im[k];
    }
    let tot = 0; for (let k = 1; k < NFFT / 2; k++) tot += acc[k];
    const pctBand = bands.map(([lo, hi]) => { let s = 0; for (let k = Math.max(1, Math.round(lo / 8000 * NFFT)); k < Math.round(hi / 8000 * NFFT); k++) s += acc[k]; return (100 * s / tot).toFixed(1); });
    console.log(`  语音频谱能量占比：0-300Hz ${pctBand[0]}%  300-1k ${pctBand[1]}%  1k-2k ${pctBand[2]}%  2k-3k ${pctBand[3]}%  3k-4k ${pctBand[4]}%   （${speechFrames.length} 帧语音；正常人声 2k 以上合计通常 <15%）`);
  }
  const hints = [];
  if (floor > 300) hints.push('底噪偏高：安静时电平仍 >300，是持续"沙沙/呲呲"底噪（增益过大或噪声门没关严）');
  if (boundaryJumps > frames.length * 0.02) hints.push('帧边界跳变多：像"咔哒/劈啪"声，来自丢帧或缓冲下溢，不是底噪');
  if (clipped > 50) hints.push('存在削顶：声音大时破音，增益过大');
  if (Math.abs(dc) > 500) hints.push('直流偏移大：麦克风/ADC 有直流分量，会导致"噗"声和动态范围损失');
  if (hf > 0.8 && floor > 150) hints.push('高频占比高：白噪/电路噪声（呲呲声典型特征）');
  if (!hints.length) hints.push('指标正常');
  hints.forEach(h => console.log(`  ⚠ ${h}`));
  const f = path.join(OUT, `${label}.wav`); wav(pcm, f); console.log(`  已导出 ${f}（可直接用电脑播放听）`);
}

(async () => {
  const dev = process.argv.find(a => /^\d{6}$/.test(a)) || '123456';
  const { token } = await req('POST', '/api/login', { user: 'admin', pass: 'xinsheng2026' });
  if (process.argv.includes('--start')) {
    const sec = Number(process.argv[process.argv.indexOf('--start') + 2]) || 30;
    const r = await req('POST', '/api/record', { device_id: dev, seconds: sec }, token);
    console.log(`服务器已开始录 ${dev} ${r.seconds} 秒。现在用 App 打电话说话，${r.seconds} 秒后再运行：node analyze-rec.js ${dev}`);
    return;
  }
  const list = await req('GET', '/api/record/list', null, token);
  const mine = list.filter(n => n.includes(`-${dev}-`) && n.endsWith('-dev2app.adpcm')).sort();
  if (!mine.length) { console.log('服务器上没有该设备的录音，先运行 --start'); return; }
  const base = mine[mine.length - 1].replace('-dev2app.adpcm', '');
  console.log(`分析录音 ${base}`);
  const d2a = await req('GET', `/api/record/file?name=${base}-dev2app.adpcm`, null, token, true);
  const a2d = await req('GET', `/api/record/file?name=${base}-app2dev.adpcm`, null, token, true);
  let timing = {}; try { timing = JSON.parse((await req('GET', `/api/record/file?name=${base}-timing.json`, null, token, true)).toString()); } catch {}
  const split = b => { const arr = []; for (let i = 0; i + 251 <= b.length; i += 251) arr.push(b.subarray(i, i + 251)); return arr; };
  analyze('板子发给App(板子麦克风)', split(d2a), timing.tsIn);
  analyze('App发给板子(手机麦克风)', split(a2d), timing.tsOut);
})().catch(e => { console.error('出错:', e.message); process.exit(1); });
