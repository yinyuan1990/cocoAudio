// 模拟 App：连服务器，监听 device_signal，并下发 set_speaker_volume，验证服务器新逻辑
const WebSocket = require('ws');
const URL = process.env.WS || 'ws://47.112.149.119:40000';
const DEV = process.argv[2] || '123456';
const ws = new WebSocket(URL);
const t = () => new Date().toLocaleTimeString();
let gotSignal = false;

ws.on('open', () => {
  console.log(`[${t()}] 已连服务器，注册为 App`);
  ws.send(JSON.stringify({ type: 'connect_app' }));
  ws.send(JSON.stringify({ type: 'check_device_status', device_id: DEV }));
  setTimeout(() => {
    console.log(`[${t()}] 下发 set_speaker_volume 60 -> ${DEV}`);
    ws.send(JSON.stringify({ type: 'set_speaker_volume', device_id: DEV, volume: 60 }));
  }, 1000);
  setTimeout(() => {
    console.log(`[${t()}] 结束。device_signal ${gotSignal ? '已收到' : '未收到（板子固件需 ≥v4 才会上报信号）'}`);
    ws.close();
  }, 22000);
});
ws.on('message', (d, bin) => {
  if (bin) return;
  const m = JSON.parse(d.toString());
  if (m.type === 'device_signal') gotSignal = true;
  console.log(`[${t()}] 收到 ${JSON.stringify(m)}`);
});
ws.on('error', e => console.log('错误', e.message));
