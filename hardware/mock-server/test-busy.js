// 复现：A 正在与设备通话时，B 呼叫同一设备 -> 应收到 busy，A 不受影响；A 挂断后 B 再拨 -> 成功
const WebSocket = require('ws');
const URL = process.env.WS || 'ws://47.112.149.119:40000';
const DEV = '900003';
const t = () => new Date().toLocaleTimeString();
const open = (ws) => new Promise(r => ws.on('open', r));
const wait = (ms) => new Promise(r => setTimeout(r, ms));
const nextMsg = (ws, type, timeout = 3000) => new Promise((resolve, reject) => {
  const timer = setTimeout(() => reject(new Error(`等待 ${type} 超时`)), timeout);
  const h = (d, bin) => { if (bin) return; const m = JSON.parse(d.toString()); if (m.type === type) { clearTimeout(timer); ws.off('message', h); resolve(m); } };
  ws.on('message', h);
});

(async () => {
  let fail = 0;
  const dev = new WebSocket(URL), A = new WebSocket(URL), B = new WebSocket(URL);
  await Promise.all([open(dev), open(A), open(B)]);
  dev.send(JSON.stringify({ type: 'connect_device', device_id: DEV, fw: 'test' }));
  dev.on('message', (d, bin) => { if (!bin && JSON.parse(d.toString()).type === 'incoming_call') dev.send(JSON.stringify({ type: 'call_accept' })); });
  A.send(JSON.stringify({ type: 'connect_app', platform: 'test-A' }));
  B.send(JSON.stringify({ type: 'connect_app', platform: 'test-B' }));
  await wait(300);

  A.send(JSON.stringify({ type: 'call_request', device_id: DEV }));
  await nextMsg(A, 'call_connected');
  console.log(`[${t()}] A 呼叫 -> 已接通`);

  let aEnded = false; A.on('message', (d, bin) => { if (!bin && JSON.parse(d.toString()).type === 'call_ended') aEnded = true; });
  B.send(JSON.stringify({ type: 'call_request', device_id: DEV }));
  try {
    const r = await nextMsg(B, 'call_result');
    console.log(`[${t()}] B 呼叫 -> ${r.success ? '接通(错误!)' : '被拒: ' + r.error}`);
    if (r.success) fail++;
  } catch (e) { console.log(`[${t()}] B 呼叫 -> ${e.message}（错误：应收到 busy）`); fail++; }
  await wait(500);
  console.log(`[${t()}] A 是否被误挂断: ${aEnded ? '是（错误!）' : '否'}`); if (aEnded) fail++;

  A.send(JSON.stringify({ type: 'call_end' }));
  await wait(400);
  B.send(JSON.stringify({ type: 'call_request', device_id: DEV }));
  try { await nextMsg(B, 'call_connected'); console.log(`[${t()}] A 挂断后 B 再拨 -> 已接通`); }
  catch (e) { console.log(`[${t()}] A 挂断后 B 再拨 -> ${e.message}（错误）`); fail++; }
  B.send(JSON.stringify({ type: 'call_end' }));
  await wait(200);
  console.log(fail ? `结果：${fail} 项失败` : '结果：全部通过');
  process.exit(fail ? 1 : 0);
})().catch(e => { console.error('测试异常:', e.message); process.exit(1); });
