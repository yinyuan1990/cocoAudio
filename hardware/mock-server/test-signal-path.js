// 验证服务器 device_signal 转发：模拟设备(900001)发带 rssi 的 ping，模拟 App 应收到 device_signal
const WebSocket = require('ws');
const URL = process.env.WS || 'ws://47.112.149.119:40000';
const DEV = '900001';
const t = () => new Date().toLocaleTimeString();

const app = new WebSocket(URL);
app.on('open', () => { app.send(JSON.stringify({ type: 'connect_app' })); console.log(`[${t()}] App 已连`); });
app.on('message', (d, bin) => {
  if (bin) return;
  const m = JSON.parse(d.toString());
  if (m.type === 'device_signal') {
    console.log(`[${t()}] App 收到 device_signal: ${JSON.stringify(m)}  => 服务器转发正常`);
    clearTimeout(timer);
    setTimeout(() => { app.close(); dev.close(); process.exit(0); }, 300);
  }
});

const dev = new WebSocket(URL);
dev.on('open', () => {
  dev.send(JSON.stringify({ type: 'connect_device', device_id: DEV }));
  console.log(`[${t()}] 模拟设备 ${DEV} 已注册`);
  setTimeout(() => {
    dev.send(JSON.stringify({ type: 'ping', device_id: DEV, rssi: -52 }));
    console.log(`[${t()}] 模拟设备发 ping(rssi=-52)`);
  }, 800);
});
const timer = setTimeout(() => { console.log(`[${t()}] 超时：未收到 device_signal`); process.exit(1); }, 8000);
