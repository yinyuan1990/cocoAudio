// 复现"设备重连后旧连接才关闭"的场景，验证服务器不再把新连接误判为下线
const WebSocket = require('ws');
const http = require('http');
const URL = process.env.WS || 'ws://47.112.149.119:40000';
const DEV = '900002';
const t = () => new Date().toLocaleTimeString();

function stats() {
  return new Promise(resolve => {
    const body = JSON.stringify({ user: 'admin', pass: 'xinsheng2026' });
    const req = http.request('http://47.112.149.119:40000/api/login', { method: 'POST', headers: { 'Content-Type': 'application/json' } }, res => {
      let d = ''; res.on('data', c => d += c); res.on('end', () => {
        const token = JSON.parse(d).token;
        http.get('http://47.112.149.119:40000/api/stats', { headers: { 'x-token': token } }, r2 => {
          let s = ''; r2.on('data', c => s += c); r2.on('end', () => resolve(JSON.parse(s)));
        });
      });
    });
    req.end(body);
  });
}

(async () => {
  const a = new WebSocket(URL);
  await new Promise(r => a.on('open', r));
  a.send(JSON.stringify({ type: 'connect_device', device_id: DEV, fw: 'test' }));
  console.log(`[${t()}] 旧连接 A 注册`);
  await new Promise(r => setTimeout(r, 500));

  const b = new WebSocket(URL);
  await new Promise(r => b.on('open', r));
  b.send(JSON.stringify({ type: 'connect_device', device_id: DEV, fw: 'test' }));
  console.log(`[${t()}] 新连接 B 注册（模拟重连）`);
  await new Promise(r => setTimeout(r, 800));

  let s = await stats();
  console.log(`[${t()}] B 注册后在线: ${s.devices.some(d => d.device_id === DEV)}  (A 应已被服务器踢掉: ${a.readyState !== 1})`);

  // 无论 A 是否已被踢，再确保 A 的关闭事件被处理
  try { a.close(); } catch {}
  await new Promise(r => setTimeout(r, 800));
  s = await stats();
  const stillOnline = s.devices.some(d => d.device_id === DEV);
  console.log(`[${t()}] A 关闭后 ${DEV} 仍在线: ${stillOnline}  => ${stillOnline ? '修复生效' : '仍有 bug'}`);
  b.close();
  process.exit(stillOnline ? 0 : 1);
})();
