-- 心声 4G 模块程序（合宙 Air780EHV，LuatOS）
-- 作用一（v21a）：给 ESP32 音频板当"4G 网卡"。模块自己连 4G、自己连服务器的 WebSocket，然后做透明桥：
--   ESP32 从串口发来的每一帧 → 原样作为一条 WebSocket 消息发给服务器
--   服务器发下来的每条 WebSocket 消息 → 原样从串口发给 ESP32
-- 所以 ESP32 那边的信令/语音协议一个字不用改。ESP32 侧对应实现见 sketchbook/xinsheng_device/cell_link.cpp
-- 作用二（v21b）：电话卡接电话（VoLTE）。来电立刻通过状态帧告诉 ESP32，由 ESP32 仲裁（空闲→接、忙→拒）；
--   ESP32 AUTO_ANSWER_MS 内没回话（没接线/没上电）就自己接（客户要求：谁打都接）。
--   通话声音（v21d，客户定稿）：对方声音 = 通话录音下行 PCM（cc.record）→ 串口 0x03 帧 → ESP32 → 耳机口左声道；
--   我方声音 = ESP32 板载麦克风 → 耳机口右声道（模拟）→ 模块 MIC+（PIN3）/MIC-（PIN4）。模块 SPK± 不接。
--   （v21c 曾用模块 SPK+ → 板子 LINEIN 的模拟方式送对方声音，客户嫌占两个孔，改为串口。ESP32 config.h CELL_BRIDGE_FAR_SRC 0 可切回。）
--
-- 串口帧格式（两个方向一样）：A5 | type(1) | len(2 小端) | payload(len) | chk(1)   chk = type ^ len低 ^ len高 ^ payload 逐字节异或
--   type：0x01 文本消息  0x02 二进制消息  0x03 通话下行 PCM（模块→ESP32，16bit 小端单声道，8k 或 16k 由网络定；**chk 只算头 3 字节不算 payload**，省 Lua 算力）
--         0x10 模块状态(JSON, 模块→ESP32)  0x11 配置(JSON, ESP32→模块: url/dev/ws)
--         0x12 控制(JSON, ESP32→模块: cmd=status/reboot/ws_on/ws_off/cc_accept/cc_hangup/cc_vol)  0x7E ping  0x7F pong
--   状态 JSON：{net,ws,cfg,csq,iccid,imei,ver,up, call(idle/ringing/active),num,cc(电话功能就绪),aud(音频就绪),q(通话质量/采样率信息)}
--
-- 接线：模块 UART1（PIN17 RXD / PIN18 TXD，3.3V）↔ ESP32 GPIO23(TX) / GPIO18(RX)，GND 共地。波特率两边一致（BAUD，921600：下行 PCM 32KB/s 要这个速度）。
--   电话音频：模块 PIN3 MIC+ ← ESP32 耳机口右声道，PIN4 MIC- ← 耳机口地。PIN5/6 SPK± 不接（对方声音走串口）。
-- 下载：用合宙 LuaTools 把本文件和底层固件一起烧进模块（步骤见 esp32-dev/air780ehv/README.md）

PROJECT = "xinsheng_4g"
VERSION = "1.3.0"

_G.sys = require("sys")
pcall(require, "sysplus")

-- ===== 可调参数 =====
local UART_ID   = 1
local BAUD      = 921600           -- 与 ESP32 config.h 的 CELL_UART_BAUD 一致（v1.2.0 起 921600：通话下行 PCM 最高 32KB/s）
local DEF_URL   = "ws://47.112.149.119:40000/"   -- 默认服务器；ESP32 上电后会通过配置帧下发覆盖
local STATUS_MS = 5000             -- 多久主动上报一次状态
local MAX_PL    = 1500
-- 电话卡接电话（v21b）
local CALL_ENABLE    = true        -- false = 不管来电（也不初始化音频）
local AUTO_ANSWER_MS = 3000        -- 来电后 ESP32 这么久没说接/拒，模块自己接（谁打都接）。0 = 只听 ESP32 的
local SPK_VOL, MIC_VOL = 100, 65   -- 模块喇叭/麦克风音量 0~100（ESP32 可用 cc_vol 改）。1.2.2 喇叭拉满：客户要测 SPK+ 直出最大声
-- 1.2.2：exaudio 的 audio_mode="new" 需要底层带 audio_v2 库，当前 V2050 底层没有（日志"固件未启用audio_v2库"），
-- 导致 1.1.0~1.2.1 音频初始化一直失败、音量设置全部无效。改用老框架（不传 audio_mode）。要换回新框架把这个改 true。
local AUDIO_MODE_NEW = false
local PCM_TO_UART    = false       -- 通话时把对方声音（下行 PCM）从串口发给 ESP32（v21d）。false = 不发（v21e 定稿：对方声音走模块 SPK+ 直推耳机）
local PCM_CHUNK      = 1280        -- 录音双缓冲每块字节数，必须是 640 的倍数。1280 = 16k 时 40ms / 8k 时 80ms 一块

-- ===== 帧类型 =====
local T_TEXT, T_BIN, T_PCM, T_STATUS, T_CONFIG, T_CTRL, T_PING, T_PONG = 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x7E, 0x7F

-- ===== 运行状态 =====
local cfg = { url = DEF_URL, dev = "", ws = true }   -- ws=false：ESP32 走 WiFi 时叫我们别连服务器
local configured = false     -- 收到过 ESP32 的配置帧
local netUp, wsUp = false, false
local wsc = nil
local wsUrlRunning = nil
local stat = { rx = 0, tx = 0, bad = 0, drop = 0, wsRx = 0, wsTx = 0, pcm = 0, pcmDrop = 0 }
-- 电话状态：idle / ringing / active。decided = ESP32 已对本次来电表态（接或拒）
local call = { state = "idle", num = "", ccReady = false, audioOk = false, decided = false, recording = false, quality = 0 }
local exaudio = nil

-- 看门狗：Lua 卡死 9 秒自动重启
if wdt then wdt.init(9000); sys.timerLoopStart(wdt.feed, 3000) end

-- ===== 串口发帧 =====
local function xor8(t, len, payload)
  local x = t ~ (len & 0xFF) ~ ((len >> 8) & 0xFF)
  for i = 1, #payload do x = x ~ payload:byte(i) end
  return x
end

local function sendFrame(t, payload)
  payload = payload or ""
  if #payload > MAX_PL then stat.drop = stat.drop + 1; return false end
  local f = string.pack("<BBI2", 0xA5, t, #payload) .. payload .. string.char(xor8(t, #payload, payload))
  uart.write(UART_ID, f)
  stat.tx = stat.tx + 1
  return true
end

-- 下行 PCM 帧：payload 大（1280 字节）且每 40ms 一块，Lua 逐字节异或太费，所以 chk 只算头 3 字节。ESP32 那边对 0x03 同样只校验头。
local function sendPcm(s)
  local len = #s
  if len == 0 or len > MAX_PL then stat.pcmDrop = stat.pcmDrop + 1; return end
  local chk = T_PCM ~ (len & 0xFF) ~ ((len >> 8) & 0xFF)
  uart.write(UART_ID, string.pack("<BBI2", 0xA5, T_PCM, len) .. s .. string.char(chk))
  stat.pcm = stat.pcm + 1
end

local function sendStatus()
  local s = {
    net = netUp, ws = wsUp, cfg = configured,
    csq = mobile.csq() or 99,
    iccid = mobile.iccid(0) or "",
    imei = mobile.imei() or "",
    ver = VERSION,
    up = mcu.ticks(),
    call = call.state, num = call.num, cc = call.ccReady, aud = call.audioOk, q = call.quality,
  }
  sendFrame(T_STATUS, json.encode(s))
end

-- ===== WebSocket 到服务器 =====
local wsFrag = ""   -- 分片消息拼接（服务器一般发小消息，不会分片；兜底）

local function stopWs(why)
  if wsc then
    log.info("ws", "关闭", why)
    pcall(function() wsc:close() end)
    wsc = nil
  end
  wsUrlRunning = nil
  if wsUp then wsUp = false; sendStatus() end
end

local function startWs()
  if not netUp or not cfg.ws or not cfg.url or cfg.url == "" then return end
  if wsc and wsUrlRunning == cfg.url then return end
  stopWs("换地址/重建")
  log.info("ws", "连接", cfg.url)
  wsc = websocket.create(nil, cfg.url, 30)
  if not wsc then log.error("ws", "创建失败"); return end
  wsUrlRunning = cfg.url
  wsc:autoreconn(true, 3000)
  wsc:on(function(_, event, data, fin, optcode)
    if event == "conack" then
      log.info("ws", "已连上服务器")
      wsUp = true; sendStatus()
    elseif event == "recv" then
      -- data 是一条（或一片）服务器消息。optcode 1 文本 2 二进制；fin 0 还有后续分片
      if fin == 0 then
        wsFrag = wsFrag .. (data or "")
        return
      end
      local msg = (#wsFrag > 0) and (wsFrag .. (data or "")) or (data or "")
      wsFrag = ""
      stat.wsRx = stat.wsRx + 1
      sendFrame((optcode == 2) and T_BIN or T_TEXT, msg)
    elseif event == "disconnect" then
      if wsUp then log.info("ws", "与服务器断开，自动重连") end
      wsUp = false; sendStatus()
    end
  end)
  wsc:connect()
end

-- ===== 电话卡接电话（VoLTE，v21b）=====
-- 状态机由底层 CC_IND 事件驱动：INCOMINGCALL（每响一声重复一次）→ 我们接/拒 → CONNECTED/SPEECH_START → DISCONNECTED
local function setCall(state)
  if call.state == state then return end
  call.state = state
  if state == "idle" then call.num = ""; call.decided = false end
  sendStatus()   -- 状态一变立刻告诉 ESP32，不等 5 秒周期
end

function callAccept(why)
  if not cc then return end
  if call.state ~= "ringing" then log.info("cc", "没有来电，忽略接听", why); return end
  call.decided = true
  log.info("cc", "接听", call.num, why)
  cc.accept(0)
end

function callHangup(why)
  if not cc then return end
  if call.state == "idle" then return end
  call.decided = true
  log.info("cc", call.state == "ringing" and "拒接" or "挂断", call.num, why)
  cc.hangUp(0)
end

function callSetVolume(spk, mic)
  if type(spk) == "number" then SPK_VOL = spk end
  if type(mic) == "number" then MIC_VOL = mic end
  if exaudio and call.audioOk then
    pcall(exaudio.vol, SPK_VOL)
    pcall(exaudio.mic_vol, MIC_VOL)
  end
  pcall(audio.vol, 0, SPK_VOL); pcall(audio.micVol, 0, MIC_VOL)   -- 基础库也设一遍（exaudio 起不来时靠它）
  log.info("cc", "音量 喇叭", SPK_VOL, "麦克风", MIC_VOL)
end

-- 通话录音双缓冲（cc.record 要求容量是 640 的倍数）。上行两块我们不用、只清空；下行两块满一块就发一块给 ESP32。
-- 【1.2.0 踩坑】文档参数说明写"CONNECTED 后再开录音"，照做一块数据都不出（真机 2026-09-13 18:40）。
-- 官方完整示例是开机 cc.init 之前就 cc.record(true)，之后一直开着不关——照示例做。接通时若发现没开成再补一次。
local recUp1, recUp2, recDn1, recDn2 = nil, nil, nil, nil
local function updateQuality()
  -- cc.quality()：0 没在通话，1 = 8k，2 = 16k。变了就告诉 ESP32（它按这个决定要不要抽样）
  local q = cc.quality and cc.quality() or 0
  if type(q) ~= "number" then q = 0 end
  if q ~= call.quality then call.quality = q; sendStatus() end
end
local function recSetup()
  if not PCM_TO_UART or not cc then return end
  recUp1 = zbuff.create(PCM_CHUNK, 0, zbuff.HEAP_AUTO); recUp2 = zbuff.create(PCM_CHUNK, 0, zbuff.HEAP_AUTO)
  recDn1 = zbuff.create(PCM_CHUNK, 0, zbuff.HEAP_AUTO); recDn2 = zbuff.create(PCM_CHUNK, 0, zbuff.HEAP_AUTO)
  cc.on("record", function(is_dl, point)
    local b
    if is_dl then b = (point == 0) and recDn1 or recDn2 else b = (point == 0) and recUp1 or recUp2 end
    if not b then return end
    local n = b:used()
    if is_dl and n > 0 then
      sendPcm(b:toStr(0, n))
      if stat.pcm == 1 then log.info("cc", "第一块下行 PCM 到了", n, "字节，质量", cc.quality and cc.quality()) end
      if call.quality == 0 then updateQuality() end
    end
    if n > 0 then b:del(0, n) end   -- 清空，等下一轮填（文档要求应用及时清缓冲）
  end)
end
local function recEnable(why)
  if call.recording or not PCM_TO_UART or not cc or not recDn1 then return end
  local ok = cc.record(true, recUp1, recUp2, recDn1, recDn2)
  call.recording = ok and true or false
  log.info("cc", "开通话录音（下行 PCM 发串口）", why, "结果", ok)
end

local function autoAnswer()
  if call.state == "ringing" and not call.decided then
    log.info("cc", "ESP32", AUTO_ANSWER_MS, "ms 内没表态，模块自己接听")
    callAccept("超时自动")
  end
end

-- 模块内置 ES8311 codec + AirAUDIO_1000 功放板。exaudio 是 LuatOS 扩展库（LuaTools 勾"添加默认 lib"才有）。
-- VoLTE 通话必须用新音频框架（audio_mode = "new"），合宙 exaudio 文档明确写了。
local function audioInit()
  local ok, lib = pcall(require, "exaudio")
  if not ok or type(lib) ~= "table" then
    log.error("cc", "没有 exaudio 扩展库，电话卡通话会没声音。LuaTools 下载脚本时勾上“添加默认 lib”", tostring(lib))
    return false
  end
  exaudio = lib
  local cfgAudio = {
    model = "es8311", i2c_id = 0,
    pa_ctrl = gpio.AUDIOPA_EN or 22,   -- 功放使能：PIN19 / GPIO22 → AirAUDIO_1000 的 PA_EN（配件板上的拨动开关拨到 OFF 让软件控制）
    dac_ctrl = 20,                     -- 780EHV 内置 codec 电源控制固定 GPIO20
    dac_delay = 3, pa_delay = 100, dac_time_delay = 100,
    bits_per_sample = 16, pa_on_level = 1,
  }
  if AUDIO_MODE_NEW then cfgAudio.audio_mode = "new" end
  local r, err = pcall(exaudio.setup, cfgAudio)
  if not r or not err then
    log.error("cc", "音频初始化失败", tostring(err), "—— 音量设置可能不生效，下面用基础 audio 库再试一次")
    -- 兜底：基础 audio 库的音量接口（VoLTE 用的多媒体通道 0）。exaudio 起不来时至少把音量调上去
    local v1 = pcall(audio.vol, 0, SPK_VOL)
    local v2 = pcall(audio.micVol, 0, MIC_VOL)
    log.info("cc", "基础库设音量 喇叭", SPK_VOL, v1, "麦克风", MIC_VOL, v2)
    return false
  end
  pcall(exaudio.vol, SPK_VOL)
  pcall(exaudio.mic_vol, MIC_VOL)
  pcall(audio.vol, 0, SPK_VOL)
  log.info("cc", "音频就绪 喇叭", SPK_VOL, "麦克风", MIC_VOL)
  return true
end

if CALL_ENABLE then
  if not cc then
    log.error("cc", "底层固件没有 cc 库（不支持 VoLTE），电话卡接电话不可用。请刷带 VOLTE 的 .soc")
  else
    sys.subscribe("CC_IND", function(s)
      log.info("cc", "事件", s)
      if s == "READY" then
        call.ccReady = true
        sys.publish("CC_READY")
        sendStatus()
      elseif s == "INCOMINGCALL" then
        if call.state ~= "ringing" then
          call.num = cc.lastNum() or ""
          call.decided = false
          log.info("cc", "来电", call.num)
          setCall("ringing")
          if AUTO_ANSWER_MS > 0 then sys.timerStart(autoAnswer, AUTO_ANSWER_MS) end
        end
      elseif s == "CONNECTED" or s == "SPEECH_START" or s == "AUDIO_START" then
        sys.timerStop(autoAnswer)
        local q = cc.quality and cc.quality() or 0
        call.quality = (type(q) == "number") and q or 0
        setCall("active")
        if not call.recording then recEnable("接通时补开") end   -- 开机那次没成功（比如那时 cc 还没 READY）就在这补
        log.info("cc", "接通，质量", call.quality, "(1=8k 2=16k)，录音", call.recording)
      elseif s == "DISCONNECTED" or s == "HANGUP_CALL_DONE" or s == "MAKE_CALL_FAILED" then
        sys.timerStop(autoAnswer)
        if call.state ~= "idle" then log.info("cc", "通话结束", call.num, "本次共发下行 PCM", stat.pcm, "块，丢", stat.pcmDrop) end
        call.quality = 0
        setCall("idle")
        pcall(function() audio.pm(0, audio.STANDBY) end)   -- 挂断后 codec 待机，省电、也避免底噪
      end
    end)
    sys.taskInit(function()
      call.audioOk = audioInit()
      local t0 = mcu.ticks()
      while not call.ccReady and mcu.ticks() - t0 < 60000 do sys.wait(200) end   -- READY 可能在本任务跑起来之前就到了，所以看标志不 waitUntil
      if call.ccReady then
        recSetup()
        recEnable("开机（照官方示例，cc.init 之前开）")
        cc.init(0)
        log.info("cc", "电话功能已初始化，等来电")
      else
        log.error("cc", "60 秒没等到电话功能就绪（卡没注册 VoLTE？卡不支持语音？）")
      end
      sendStatus()
    end)
  end
end

-- ===== 处理 ESP32 发来的帧 =====
local function onFrame(t, payload)
  stat.rx = stat.rx + 1
  if t == T_TEXT or t == T_BIN then
    if wsc and wsUp then
      -- 注意：LuatOS 源码里 wsc:send(data, opt) 实际只有两个参数，opt == 1 发二进制帧，其他一律文本帧（FIN 固定 1）。
      -- 官方文档写的 send(data, fin, opt) 三参数形式是错的：按它写成 send(data, 1, opt) 会把所有消息都发成二进制，
      -- 服务器把 JSON 信令当语音数据丢掉，设备永远注册不上（2026-09-11 真机踩坑）。
      local ok
      if t == T_BIN then ok = wsc:send(payload, 1) else ok = wsc:send(payload) end
      if ok then stat.wsTx = stat.wsTx + 1 else stat.drop = stat.drop + 1 end
    else
      stat.drop = stat.drop + 1
    end
  elseif t == T_PING then
    sendFrame(T_PONG, payload)
  elseif t == T_PONG then
    -- 忽略
  elseif t == T_CONFIG then
    local c = json.decode(payload)
    if type(c) == "table" then
      if c.url and c.url ~= "" then cfg.url = c.url end
      if c.dev then cfg.dev = c.dev end
      if c.ws ~= nil then cfg.ws = c.ws and true or false end
      configured = true
      log.info("cfg", "收到配置", cfg.url, cfg.dev, cfg.ws)
      if cfg.ws then startWs() else stopWs("ESP32 走 WiFi") end
      sendStatus()
    else
      stat.bad = stat.bad + 1
    end
  elseif t == T_CTRL then
    local c = json.decode(payload)
    local cmd = type(c) == "table" and c.cmd or ""
    log.info("ctrl", cmd)
    if cmd == "status" then sendStatus()
    elseif cmd == "ws_on" then cfg.ws = true; startWs()
    elseif cmd == "ws_off" then cfg.ws = false; stopWs("ESP32 要求断开")
    elseif cmd == "reboot" then sys.timerStart(rtos.reboot, 500)
    elseif cmd == "cc_accept" then callAccept("ESP32 说接")
    elseif cmd == "cc_hangup" then callHangup("ESP32 说挂/拒")
    elseif cmd == "cc_vol" then callSetVolume(c.spk, c.mic)
    end
  else
    stat.bad = stat.bad + 1
  end
end

-- ===== 串口收帧状态机（按字节流拼帧，容忍垃圾字节）=====
local rxbuf = ""
local function feed(data)
  rxbuf = rxbuf .. data
  while true do
    local i = rxbuf:find("\xA5", 1, true)
    if not i then rxbuf = ""; return end
    if i > 1 then rxbuf = rxbuf:sub(i) end
    if #rxbuf < 4 then return end
    local t = rxbuf:byte(2)
    local len = rxbuf:byte(3) + rxbuf:byte(4) * 256
    if len > MAX_PL then stat.bad = stat.bad + 1; rxbuf = rxbuf:sub(2)
    else
      if #rxbuf < 5 + len then return end
      local payload = rxbuf:sub(5, 4 + len)
      local chk = rxbuf:byte(5 + len)
      if chk == xor8(t, len, payload) then
        rxbuf = rxbuf:sub(6 + len)
        onFrame(t, payload)
      else
        stat.bad = stat.bad + 1
        rxbuf = rxbuf:sub(2)   -- 校验错：丢掉这个假帧头，继续找下一个
      end
    end
    if #rxbuf > 8192 then rxbuf = ""; stat.bad = stat.bad + 1 end   -- 异常堆积保护
  end
end

uart.setup(UART_ID, BAUD, 8, 1, uart.NONE, uart.LSB, 8192)
uart.on(UART_ID, "receive", function(id, len)
  while true do
    local s = uart.read(id, 1024)
    if not s or #s == 0 then break end
    feed(s)
  end
end)

-- ===== 网络事件 =====
sys.subscribe("IP_READY", function()
  netUp = true
  log.info("net", "4G 已就绪", mobile.csq())
  sendStatus()
  startWs()
end)
sys.subscribe("IP_LOSE", function()
  netUp = false
  log.info("net", "4G 断开")
  sendStatus()
end)

-- 定时上报状态 + 打一行统计
sys.timerLoopStart(function()
  sendStatus()
  log.info("stat", "net", netUp, "ws", wsUp, "csq", mobile.csq(), "rx", stat.rx, "tx", stat.tx, "bad", stat.bad, "drop", stat.drop,
           "wsRx", stat.wsRx, "wsTx", stat.wsTx, "pcm", stat.pcm, "pcmDrop", stat.pcmDrop,
           "call", call.state, "cc", call.ccReady, "aud", call.audioOk, "mem", collectgarbage("count"))
end, STATUS_MS)

sys.taskInit(function()
  log.info("main", PROJECT, VERSION, "IMEI", mobile.imei())
  sendStatus()   -- 一开机就告诉 ESP32"我在"，好让它决定走 WiFi 还是 4G
  sys.wait(100)
  sendStatus()
end)

sys.run()
