/**
 * 板子日志远程查看 / 日志级别控制（固件 v17+，走服务器 /api）
 *
 *   node devlog.js 123456                 拉最近 200 行板子日志
 *   node devlog.js 123456 --n 500         拉最近 500 行
 *   node devlog.js 123456 --follow        每 2 秒拉一次，只打新增（Ctrl+C 退出）
 *   node devlog.js 123456 --level ble 3   把蓝牙模块日志改为调试级（模块 sys/net/ws/audio/ble/cmd/all，级别 0~3）
 *   node devlog.js 123456 --remote on|off 开/关板子日志上送
 *   node devlog.js 123456 --ble-stats     让板子立刻打一行蓝牙统计
 *   node devlog.js 123456 --state         查设备在线表（网络、状态、内存、蓝牙）
 *   node devlog.js 123456 --mode bt_speaker   远程切到蓝牙音箱模式（固件 v19+；板子会重启断网，回来靠板上键长按或超时自动）
 *   node devlog.js 123456 --mode intercom     （仅当板子在线时有意义，等于"已经是对讲模式"）
 *   node devlog.js 123456 --net auto|wifi|4g  网络模式（固件 v21+；改了板子会重启按新模式联网）
 */
const http = require('http');
const HOST = process.env.HOST || '47.112.149.119', PORT = Number(process.env.PORT) || 40000;
const USER = 'admin', PASS = 'xinsheng2026';

const args = process.argv.slice(2);
const dev = args.find(a => /^\d{6}$/.test(a));
const opt = (k) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : undefined; };
const has = (k) => args.includes(k);
if (!dev && !has('--state')) { console.log('用法见文件头注释；需要 6 位设备号'); process.exit(1); }

function req(method, path, body, token) {
  return new Promise((resolve, reject) => {
    const data = body ? JSON.stringify(body) : null;
    const r = http.request({ host: HOST, port: PORT, method, path, headers: { 'Content-Type': 'application/json', ...(token ? { 'x-token': token } : {}), ...(data ? { 'Content-Length': Buffer.byteLength(data) } : {}) } }, res => {
      let b = ''; res.on('data', c => b += c); res.on('end', () => { try { resolve(JSON.parse(b)); } catch { resolve(b); } });
    });
    r.on('error', reject); if (data) r.write(data); r.end();
  });
}
const fmt = (it) => `${new Date(it.t).toLocaleTimeString('zh-CN', { hour12: false })} ${it.text}`;

(async () => {
  const login = await req('POST', '/api/login', { user: USER, pass: PASS });
  if (!login.ok) { console.error('登录失败', login); process.exit(1); }
  const token = login.token;

  if (has('--state')) {
    const s = await req('GET', '/api/stats', null, token);
    console.log(`模式 ${s.mode}  设备 ${s.deviceCount}  App ${s.appCount}  通话 ${s.activeCalls}`);
    for (const d of s.devices) console.log(`  ${d.device_id}  固件 ${d.fw}  网络 ${d.net}  状态 ${d.state}  内部内存 ${d.heap}  蓝牙 ${d.ble}  ${d.inCall ? '占线' : '空闲'}`);
    if (!dev) return;
  }
  const cmd = async (body) => { const r = await req('POST', '/api/command', { device_id: dev, ...body }, token); console.log(r.ok ? '已下发' : `下发失败: ${r.error}`, JSON.stringify(body)); };
  if (opt('--level')) { const i = args.indexOf('--level'); await cmd({ type: 'set_log', module: args[i + 1], level: Number(args[i + 2]) }); }
  if (opt('--remote')) await cmd({ type: 'set_log', remote: opt('--remote') === 'on' });
  if (has('--ble-stats')) await cmd({ type: 'set_log', ble_stats: true });
  if (opt('--mode')) await cmd({ type: 'set_mode', mode: opt('--mode') });
  if (opt('--net'))  await cmd({ type: 'switch_network', mode: opt('--net') });
  if (opt('--level') || opt('--remote') || has('--ble-stats') || opt('--mode') || opt('--net')) await new Promise(r => setTimeout(r, 1500));

  const n = Number(opt('--n')) || 200;
  let list = await req('GET', `/api/device-log?device_id=${dev}&n=${n}`, null, token);
  if (!Array.isArray(list)) { console.error('拉取失败', list); process.exit(1); }
  if (!list.length) console.log('（服务器上还没有这台设备的日志：固件需 v17+，且日志上送为开）');
  list.forEach(it => console.log(fmt(it)));
  if (!has('--follow')) return;
  let lastSeq = list.length ? list[list.length - 1].seq : 0;
  setInterval(async () => {
    const more = await req('GET', `/api/device-log?device_id=${dev}&n=100`, null, token);
    if (!Array.isArray(more)) return;
    for (const it of more) if (it.seq > lastSeq) { console.log(fmt(it)); lastSeq = it.seq; }
  }, 2000);
})().catch(e => { console.error(e.message); process.exit(1); });
