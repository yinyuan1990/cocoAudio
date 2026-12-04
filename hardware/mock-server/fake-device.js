/**
 * 模拟硬件设备（PC 端），用于 relay 模式下、还没有真 ESP32 时验证两端路由。
 * 行为：连上服务器 -> 注册设备号 -> 收到来电自动接听 -> 把 App 的语音原样回传（回声）。
 *
 * 运行： node fake-device.js 123456
 * （先把 server.js 的 MODE 改成 'relay' 并启动服务器）
 */
const WebSocket = require('ws');

const DEVICE_ID = process.argv[2] || '123456';
const URL = process.env.WS || 'ws://127.0.0.1:8080';

const ws = new WebSocket(URL);
const now = () => new Date().toLocaleTimeString();
const log = (...a) => console.log(`[${now()}][设备${DEVICE_ID}]`, ...a);

ws.on('open', () => {
  log('已连上服务器，注册中...');
  ws.send(JSON.stringify({ type: 'connect_device', device_id: DEVICE_ID }));
  // 心跳，防止被判离线
  setInterval(() => { if (ws.readyState === 1) ws.send(JSON.stringify({ type: 'ping' })); }, 15000);
});

ws.on('message', (data, isBinary) => {
  if (isBinary) {                       // 收到 App 语音 -> 原样回传（模拟设备喇叭+麦克风回环）
    ws.send(data, { binary: true });
    return;
  }
  let msg; try { msg = JSON.parse(data.toString()); } catch { return; }
  if (msg.type === 'incoming_call') {
    log('收到来电，自动接听');
    ws.send(JSON.stringify({ type: 'call_accept' }));
  } else if (msg.type === 'call_ended') {
    log('通话结束');
  } else {
    log('收到指令:', JSON.stringify(msg));
  }
});

ws.on('close', () => log('与服务器断开'));
ws.on('error', (e) => log('错误:', e.message));
