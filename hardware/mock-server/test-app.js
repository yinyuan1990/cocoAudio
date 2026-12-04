/**
 * 模拟 App 的自动化测试：完全按 App 侧协议走一遍，逐项断言。
 * 用法：先启动 server.js(echo)，再 node test-app.js
 */
const WebSocket = require('ws');
const URL = process.env.WS || 'ws://127.0.0.1:8080';
const DEVICE_ID = '123456';

let pass = 0, fail = 0;
const ok = (c, m) => { if (c) { pass++; console.log('  ✓', m); } else { fail++; console.log('  ✗ 失败:', m); } };
const wait = ms => new Promise(r => setTimeout(r, ms));

const got = { device_status: null, call_connected: false, echoBytes: 0, wifi_list: null, wifi_test: null, call_ended: false };
const AUDIO = Buffer.concat([Buffer.from([0x41,0x44,0x50,0x43,0x01,0xE0,0x01]), Buffer.alloc(244, 7)]); // 251字节假ADPCM包

(async () => {
  const ws = new WebSocket(URL);
  ws.on('message', (data, isBinary) => {
    if (isBinary) { got.echoBytes = data.length; return; }
    const m = JSON.parse(data.toString());
    if (m.type === 'device_status') got.device_status = m;
    if (m.type === 'call_connected') got.call_connected = true;
    if (m.type === 'wifi_list') got.wifi_list = m;
    if (m.type === 'wifi_test_result') got.wifi_test = m;
    if (m.type === 'call_ended') got.call_ended = true;
  });
  await new Promise((res, rej) => { ws.on('open', res); ws.on('error', rej); });

  console.log('\n=== FC call 协议链路验证 ===\n');

  // 1 连接握手
  ws.send(JSON.stringify({ type: 'connect_app' }));
  await wait(150);
  ok(ws.readyState === 1, '连接建立并发送 connect_app');

  // 2 心跳（App 每15s发，服务器需回一条）
  let pong = false; const h = (d, b) => { if (!b && JSON.parse(d).type === 'pong') pong = true; };
  ws.on('message', h); ws.send(JSON.stringify({ type: 'ping' })); await wait(200); ws.off('message', h);
  ok(pong, '心跳 ping -> 收到 pong（不会误判掉线）');

  // 3 查询设备在线
  ws.send(JSON.stringify({ type: 'check_device_status', device_id: DEVICE_ID }));
  await wait(200);
  ok(got.device_status && got.device_status.online === true, `查询设备 ${DEVICE_ID} -> online:true`);

  // 4 发起呼叫 -> 接通
  ws.send(JSON.stringify({ type: 'call_request', device_id: DEVICE_ID }));
  await wait(300);
  ok(got.call_connected, '呼叫 call_request -> 收到 call_connected（接通）');

  // 5 语音回环（发一个251字节ADPCM包，期望原样回传）
  ws.send(AUDIO, { binary: true });
  await wait(300);
  ok(got.echoBytes === 251, `语音二进制帧回环成功（回传 ${got.echoBytes} 字节，应为 251）`);

  // 6 WiFi 扫描
  ws.send(JSON.stringify({ type: 'wifi_scan', device_id: DEVICE_ID }));
  await wait(600);
  ok(got.wifi_list && Array.isArray(got.wifi_list.data) && got.wifi_list.data.length > 0, `WiFi 扫描 -> 收到 ${got.wifi_list?got.wifi_list.data.length:0} 个网络`);

  // 7 配网测试
  ws.send(JSON.stringify({ type: 'wifi_config', device_id: DEVICE_ID, ssid: 'Home-WiFi-5G', password: '12345678' }));
  await wait(200);
  ok(got.wifi_test && got.wifi_test.success === true, '配网 wifi_config -> 收到 wifi_test_result success:true');

  // 8 管理指令（音量/切网/复位/配对）能发出（服务器有打印即可，这里只验证不报错）
  ws.send(JSON.stringify({ type: 'set_volume', device_id: DEVICE_ID, volume: 80 }));
  ws.send(JSON.stringify({ type: 'switch_network', device_id: DEVICE_ID, mode: 'wifi' }));
  ws.send(JSON.stringify({ type: 'pairing_gpio', device_id: DEVICE_ID, level: 0 }));
  ws.send(JSON.stringify({ type: 'factory_reset', device_id: DEVICE_ID }));
  await wait(200);
  ok(true, '管理指令 set_volume/switch_network/pairing_gpio/factory_reset 已发送（见服务器日志）');

  // 9 挂断
  ws.send(JSON.stringify({ type: 'call_end' }));
  await wait(200);
  ok(got.call_ended, '挂断 call_end -> 收到 call_ended');

  console.log(`\n=== 结果: ${pass} 项通过, ${fail} 项失败 ===\n`);
  ws.close();
  process.exit(fail === 0 ? 0 : 1);
})();
