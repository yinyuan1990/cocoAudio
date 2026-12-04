// 模拟 App：验证服务器是否转发 set_speaker_volume、是否推送 device_signal
const WebSocket = require('ws');
const ws = new WebSocket('ws://47.112.149.119:40000');
const DEV = '123456';
const t0 = Date.now();
const log = (...a) => console.log(`[+${((Date.now() - t0) / 1000).toFixed(1)}s]`, ...a);
let gotSignal = false;

ws.on('open', () => {
  ws.send(JSON.stringify({ type: 'connect_app' }));
  ws.send(JSON.stringify({ type: 'check_device_status', device_id: DEV }));
  setTimeout(() => { log('发送 set_speaker_volume 60'); ws.send(JSON.stringify({ type: 'set_speaker_volume', device_id: DEV, volume: 60 })); }, 1000);
  setTimeout(() => { log('发送 set_speaker_volume 50（恢复默认）'); ws.send(JSON.stringify({ type: 'set_speaker_volume', device_id: DEV, volume: 50 })); }, 3000);
  setTimeout(() => { log(gotSignal ? '✅ 收到设备信号推送' : '⚠ 35 秒内未收到 device_signal（板子固件可能还是 v3 及更早，心跳不带 rssi）'); ws.close(); process.exit(0); }, 35000);
});
ws.on('message', (d, isBin) => {
  if (isBin) return;
  const m = JSON.parse(d.toString());
  if (m.type === 'device_signal') gotSignal = true;
  log('收到', JSON.stringify(m));
});
ws.on('error', e => { log('错误', e.message); process.exit(1); });
