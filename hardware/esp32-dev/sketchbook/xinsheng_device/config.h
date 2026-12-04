#pragma once

// ====== 基本配置 ======
#define FW_VERSION     "v28.9"              // 固件版本，串口启动日志和注册报文都会带上
#define DEVICE_ID      "123456"          // 6 位设备号，App 里输入这个号码呼叫

// ====== 日志（0 关 / 1 只错误 / 2 正常 / 3 调试）。运行时可用指令改：{"type":"set_log","module":"ble","level":3} ======
#define LOG_LEVEL_SYS    2
#define LOG_LEVEL_NET    2
#define LOG_LEVEL_WS     2
#define LOG_LEVEL_AUDIO  2
#define LOG_LEVEL_BLE    3     // 蓝牙联调阶段默认调试级：连接/MTU/订阅/分包统计全打
#define LOG_LEVEL_CMD    2
#define LOG_LEVEL_BT     3     // 蓝牙音箱模式（联调阶段调试级：曲目名/音量都打）
#define LOG_REMOTE_DEFAULT 1   // 1 = 正常级以上的日志同时上送服务器（管理后台可看），排查完可改 0 或用指令关
#define BLE_STATS_INTERVAL_MS 10000   // 蓝牙通话中每隔多久打一次收发统计（调试级）

// ====== 工作模式（v24 起两选一）：对讲（联网，灯色 = 当前网络：蓝 = 4G / 红 = WiFi）/ 蓝牙音箱（绿灯）======
// 切换：板上 KEY2 长按 MODE_KEY_HOLD_MS 毫秒，对讲 ↔ 蓝牙来回切；松手前目标颜色的灯快闪三下（切对讲闪蓝），然后重启进新模式。
// 模式存在 NVS 里，断电/重启沿用上次的；第一次开机（从没存过）用 MODE_DEFAULT。在线时也可下发 {"type":"set_mode","mode":"intercom|bt_speaker"}。
// 对讲模式下网络自动、4G 永远优先（客户 2026-09-14 16:37）：开机先等 4G 模块，有就走 4G（WiFi 不开）；没有才连 WiFi；
//   走 WiFi 期间模块一上线且有网就切到 4G；走 4G 期间模块掉了 / 一直没网才退回 WiFi。按键不管网络。
// 蓝牙音箱模式：WiFi 不开、服务器不连；4G 串口只用来叫模块"别连服务器"（模块休眠，只留电话卡功能）。
#define ENABLE_BT_SPEAKER 1              // 0 = 编译时去掉蓝牙音箱功能（省 flash；此时蓝牙模式会退回对讲）
#define PIN_MODE_KEY      13             // 模式键 GPIO：13 = 板上 KEY2（36 = KEY1，但 GPIO36 无内部上拉，不稳时再换）。拨码开关第 1 位 ON、第 2/4 位 OFF 键才有效
#define MODE_KEY_HOLD_MS  5000           // 长按多久算切换（客户 2026-09-14 要求 5 秒）
#define MODE_DEFAULT      "bt_speaker"   // 第一次开机的模式：intercom / bt_speaker（客户 2026-09-14：默认蓝牙）
#define BT_SPEAKER_NAME_PREFIX "XS-"     // 蓝牙音箱名前缀，后接设备号（手机蓝牙列表里看到的名字）
#define BT_SPEAKER_IDLE_RETURN_MIN 0     // 音箱模式下连续多少分钟没有手机连接就自动切到对讲；0 = 不自动（v23 起模式由按键决定并记忆，默认关）
#define BT_SPEAKER_VOLUME_DEFAULT 40     // 第一次进音箱模式的音量（0~127，中等偏小）；之后跟着手机调的存盘沿用
// 语音提示（v26，客户 2026-09-14 18:01）：板子喇叭播"WiFi 已连接 / 4G 已连接 / 蓝牙已连接"。
// 语音是电脑上合成好烧进固件的（voice_prompts.h，tools/voice/make_voice.py 生成，每句约 5.5KB），不是板上实时合成；要改句子重跑脚本出新固件。
// 触发点：WiFi 拿到 IP；走 4G 链路且模块报有网（每次切到 4G 链路说一次）；手机蓝牙连上板子。通话中不插播。
#define VOICE_PROMPTS     1              // 0 = 编译时去掉语音提示
#define VOICE_MIN_GAIN    0.8f           // 提示音最小软件增益：App 把喇叭音量调得很小时，提示音至少这么响（对讲模式按喇叭音量走，音箱模式按手机音量走）
#define VOICE_MAX_GAIN    3.0f           // 提示音最大软件增益（喇叭音量拉满时 SPEAKER_MAX_GAIN 是 6，提示音不用那么响，防破音）
#define VOICE_TAIL_MS     120            // 放完后再送多少毫秒静音把 I2S 缓冲冲干净，再关功放（太短会吃掉尾音）
// 电池电量（v27，客户 2026-09-15）：板子 BAT+/BAT- 接 3.7V 锂电池，但板上没有电压检测电路，要外加两颗电阻：
//   BAT+ ──[R 4.7kΩ]──┬── KEY1 按键的 GPIO36 脚 ──[R 4.7kΩ]── GND      （两颗一样大，KEY1 之后别按：按下读 0%）
// GPIO36 板上自带上拉电阻到 3.3V，会把读数抬高，换算时按 BATT_PULLUP_K 扣掉。上拉值原理图看不清（按 10k 估），
// 不准就做一次校准：电池不插 USB 时用万用表量 BAT+ 电压，串口日志里看"电池检测：引脚 xxxx mV"，两个数填进 BATT_CAL_*，重编。
#define BATT_ENABLE        1             // 0 = 不读电池（老板子没焊电阻也没关系：读数不合理会自动当"没接电池"，App 不显示）
#define BATT_PIN           36            // ADC1 通道（WiFi 开着时 ADC2 不能用；34/35/39 已被 SD 检测/音频/耳机检测占用）
#define BATT_DIV_K         4.7f          // 分压两颗电阻的阻值 kΩ（上下一样）。太大会被板上上拉吃掉量程，太小费电（4.7k 约 0.45mA）
#define BATT_PULLUP_K      10.0f         // GPIO36 板上上拉电阻估值 kΩ；BATT_CAL_* 非 0 时忽略这个，按校准点反推
#define BATT_CAL_VBAT_MV   0             // 校准：万用表量到的电池电压 mV（如 3980）；0 = 不校准
#define BATT_CAL_PIN_MV    0             // 校准：同一时刻日志里的"引脚 mV"（如 2270）；0 = 不校准
#define BATT_SAMPLE_MS     2000          // 多久采一次（16 次 ADC 取平均），心跳带的是最近 8 次采样的平均
#define BATT_FULL_MV       4200          // 100% 电压
#define BATT_EMPTY_MV      3400          // 0% 电压（再低板子随时会掉电）
#define BATT_ABSENT_MV     2500          // 算出来低于这个 = 没接电池 / 电阻没焊；高于 4600 也当没焊（引脚只剩上拉的 3.3V）
#define BATT_CHARGE_RISE_MV 40           // 5 分钟内电压升了这么多 → 报"充电中"（没有充电芯片状态线，只能这样估）
#define BT_VOICE_GAIN     2.0f           // 音箱模式提示音增益 = 手机音量(0~1) × 这个值，再夹在 VOICE_MIN/MAX_GAIN 之间（放歌是库按手机音量缩的，提示音要自己缩）
// 音箱模式内存很紧（蓝牙协议栈吃 ~95KB），I2S 缓冲收发各占一份、每块 = 帧数×4 字节，所以分两套：
//   放歌路径（平时）：只开输出，512 帧×6 块 = 12KB（AudioTools 默认值，A2DP 官方例程用的就是这个）
//   通话路径（接通后才切）：收发都开，256 帧×4 块×2 方向 = 8KB，缓冲小通话延迟才低（16k 时约 64ms）
// v20 用 1024×8 收发常开 = 64KB，把蓝牙协议栈的内存挤没了直接崩；v20.1 用 512×6 收发常开 = 24KB，剩 20KB 开不了免提（见交接文档）
#define BT_SPEAKER_I2S_BUF_SIZE  512
#define BT_SPEAKER_I2S_BUF_COUNT 6
#define BT_HFP_I2S_BUF_SIZE      256
#define BT_HFP_I2S_BUF_COUNT     4
// 音箱模式接电话（HFP 免提，v20 起）：来电在手机上接或短按模式键接；对方声音走喇叭，板子麦克风送给对方
#define BT_HFP_SPK_GAIN   2.0f           // 通话喇叭软件增益（手机通话音量拉满时的倍数；小就调大，破音就调小）
#define BT_HFP_MIC_GAIN   3.0f           // 通话麦克风软件增益（对方听不清就调大，对方说破音/回声重就调小）
#define BT_HFP_MIC_RB_BYTES 3200         // 麦克风缓冲字节数（16k 单声道 = 100ms，8k = 200ms；满了丢最旧的）
#define BT_HFP_AUTO_ANSWER_MS 3000       // 来电响铃多久后板子自动接听（相当于自动短按 KEY2，声音直接走板子）；0 = 不自动，只能手机上接或短按 KEY2
#define BT_HFP_PULL_AUDIO     1          // 1 = 在手机上接听后声音被留在手机听筒时，板子接通 1.5 秒后主动把通话声音要到板子上来（每次通话只做一次，之后客户仍可在手机上切回听筒）
#define BT_HFP_INIT_DELAY_MS 1500        // 蓝牙起来后过多久再开免提（让放歌部分先把内存占好，再开电话部分）
#define BT_HFP_MIN_FREE_BLOCK 22000      // 开免提前最大连续空闲内存低于此值就不开（只放歌不接电话，宁可少功能不要崩）

// ====== 蓝牙直连（手机 App 走 BLE 与板子双向对讲，协议见 cocoAudio/docs/BLE直连对接说明.md）======
#define ENABLE_BLE      0                // 1 = 开机即广播 XS-<设备号>，App 可蓝牙直连；0 = 关闭（客户 2026-09-09 确认暂不需要 App 走蓝牙对讲，关掉省 23KB 内存）
#define BLE_NAME_PREFIX "XS-"            // 广播名前缀，后面接设备号
#define BLE_MIN_FREE_HEAP 70000          // WiFi 连上后内部空闲内存低于此值就不开蓝牙（保 WiFi 通话，防止 v17 那种内存不足重启）

// 内置预存 WiFi（客户 2026-09-15 要求，v28）：烧在固件里、清 NVS 也不丢，每次连 WiFi **最先试它**；留空 "" = 没有预存。
// 之后 App 配网 / 热点配网连上的 WiFi 另外记在 NVS 里，最多 WIFI_SAVED_MAX 组（最近用过的排前面，满了挤掉最久没用的），排在预存之后依次试。
// 连之前先扫一遍周围，只试扫得到的（每组最多 3×15 秒，不扫会等很久）；一个都扫不到时只试预存（隐藏 SSID 兜底）。
// 连不上时设备会开热点 XinSheng-<设备号>，手机连上后网页里配置 WiFi
#define WIFI_SSID      "HUAWEI"
#define WIFI_PASSWORD  "123456168"
#define WIFI_SAVED_MAX 5

#define WS_HOST        "47.112.149.119"
#define WS_PORT        40000
#define WS_PATH        "/"

// ====== 4G 模块（v21 起，合宙 Air780EHV 核心板，模块里跑 esp32-dev/air780ehv/main.lua）======
// 接线（都是 3.3V 电平，直接杜邦线）：板子 GPIO23(KEY4 排针) → 模块 PIN17(UART1_RXD)；板子 GPIO18(KEY5 排针) ← 模块 PIN18(UART1_TXD)；两板 GND 相连。
// 模块自己用 USB-C 供电（峰值电流大，别从音频板取电）。注意 KEY4/KEY5 两个按键被借用作串口了，别按。
#define ENABLE_CELL            1        // 0 = 编译时去掉 4G 功能
#define CELL_UART_RX           18       // 板子收（接模块 TXD）
#define CELL_UART_TX           23       // 板子发（接模块 RXD）
#define CELL_UART_BAUD         921600   // v21d 起 921600：电话卡通话下行 PCM 最高 32KB/s（16k×16bit）走串口。改了这里模块 main.lua 里的 BAUD 也要一起改（v21a~c 是 230400）
#define CELL_UART_RX_BUF       8192     // 串口接收缓冲：通话下行 PCM 32KB/s 时 8KB = 250ms 余量；主循环偶尔忙（连 WiFi）时不丢帧
#define CELL_UART_TX_BUF       4096     // 串口发送缓冲。v21a 没设（=0）时只有 128 字节硬件 FIFO，256 字节语音帧永远放不下被丢，长/连发日志也丢（2026-09-11 真机）
#define CELL_PING_MS           2000     // 多久 ping 模块一次（探测在不在 + 保活）
#define CELL_PRESENT_TIMEOUT_MS 8000    // 多久没收到模块任何帧就认为它不在
#define CELL_BOOT_WAIT_MS      12000    // 开机等 4G 模块回应多久（模块单独供电一般早就起来了，串口 2 秒内有回应；模块和板子同时上电要 5~10 秒）。等不到才去连 WiFi
#define CELL_NET_FALLBACK_MS   60000    // 走 4G 时模块在、但一直没拿到网络（没卡/没信号）超过这么久，退回 WiFi；之后模块一有网又切回 4G。0 = 不退
#define CELL_BT_UART_RX_BUF    1024     // 蓝牙音箱模式下 4G 串口只收模块状态帧（约 200 字节/5 秒），缓冲开小省内存（音箱模式内存紧）
#define CELL_BT_UART_TX_BUF    512
// 电话卡接电话（v21b/c/d）：来电由模块 VoLTE 接听。声音走哪：
//   CELL_AUDIO_BRIDGE 1 = 走板子（客户定稿）：我方 = 板载麦克风 → 处理 → 耳机口右声道 → 模块 PIN3 MIC+（地 → PIN4 MIC-）；
//                         对方 = 见 CELL_BRIDGE_FAR_SRC → 处理 → 耳机口左声道（客户戴耳机私密接听，功放不开）。
//   CELL_AUDIO_BRIDGE 0 = 走模块自己的喇叭/麦克风（AirAUDIO_1000 功放板），板子音频不动（v21b 行为）。
//   客户最终决定（2026-09-13 20:00）：电话声音全在模块上进出（PIN5 SPK+ 接耳机，PIN3/PIN4 接麦克风，客户自己飞线），板子不碰音频。
//   → CELL_AUDIO_BRIDGE 0（v21f）。要回到板子参与音频改 1。
#define CELL_AUDIO_BRIDGE      0
// 板子和电话卡通话的关系：
//   CELL_CALL_ARBITRATE 1 = 互斥（客户 2026-09-14 16:37 定：App 打电话和拨号打电话互斥）：板子空闲时来电话叫模块接、并向服务器报忙（App 打进来得到"忙"）；
//                           板子正在 App 对讲时来电话叫模块拒接。板子 3 秒不表态模块自己接（main.lua AUTO_ANSWER_MS）。声音仍全在模块上（CELL_AUDIO_BRIDGE 0）。
//                       0 = v22 形态：板子完全不管电话，App 对讲和电话可同时进行。
#define CELL_CALL_ARBITRATE    1
//   模块通话持续超过这么久（毫秒），板子进休眠：挂掉 App 通话、关 WiFi、断服务器、CPU 降到 80MHz，只留串口盯模块状态。
//   模块挂断 → 板子重启，按开机流程重新联网（4G 优先）。0 = 不休眠。仲裁开关两种取值下都有效（v24 起）。
#define CELL_CALL_SLEEP_AFTER_MS  300000
// 对方声音从哪来（仅 CELL_AUDIO_BRIDGE 1 时有意义）：
//   2 = 模块直推（v21e，客户定稿 2026-09-13 19:50 真机通）：模块 PIN5 SPK+ 对 GND 直接接耳机，板子不放对方声音（耳机口左声道静音），
//       板子只管麦克风 → 耳机口右声道 → 模块 PIN3。模块 main.lua 的 PCM_TO_UART 关掉省串口。
//   1 = 串口数字（v21d）：模块 cc.record 下行 PCM → 串口 0x03 帧 → 板子 → 耳机口左声道。数据链路真机通，但客户耳机口没听到声（未查清），改直推。
//   0 = 模拟（v21c）：模块 PIN5 SPK+ → 板子 LINEIN 左声道 → ES8388 左路 ADC。多占一个孔，客户不要。
#define CELL_BRIDGE_FAR_SRC    2
#define CELL_FAR_PREBUF        1280     // 串口 PCM 抖动缓冲：攒够这么多 8k 样本（160ms）再开始放
#define CELL_FAR_TRIM_AT       3200     // 缓冲超过这么多（400ms）就丢一帧追时钟（两边时钟不同步会慢慢累积）
#define CELL_BRIDGE_TX_SCALE   0.10f    // 板子麦克风 → 模块 MIC 口的电平缩放。耳机口满幅约 1V，模块麦克风口只要几十毫伏。对方说听不清调大（0.2），失真/爆音调小（0.05）
#define CELL_BRIDGE_AUX_PGA    5        // AUX IN（模块送来的对方声音）前级增益 0~8（每档 3dB）。v21c 真机 0 dB 时峰值只有 800~2400、底噪 10，太弱 → 5（+15dB）
#define CELL_BRIDGE_MIC_PGA    4        // 桥接时板载麦克风前级 0~8（每档 3dB）。v21c 真机 +24dB 时原始峰值多次顶到 32767、AGC 卡在最小值 → 4（+12dB）给 AGC 留余地
#define CELL_BRIDGE_SPEAKER    0        // 电话卡通话时开不开板子喇叭功放。0 = 不开（私密接听：对方声音只从 EARPHONES 孔出，客户戴耳机听，2026-09-13 客户要求）；1 = 喇叭也出声
                                        // EARPHONES 孔同时承担"右声道送模块麦克风信号"，所以要接一个 3.5mm 一分二：一路插头②去模块，一路插立体声耳机（左耳 = 对方）

// ====== 音频 ======
// 1 = 收到 App 语音原样回传（第一阶段链路测试）；0 = 真实麦克风/喇叭
#define ECHO_AUDIO     0

// 板载麦克风接在 ES8388 的哪路输入：Audio Kit V2.2 = 2，V2.3 = 1。没声音就换另一个试
#define MIC_INPUT_LINE 2

// 硬件音量（ES8388 芯片内部）
#define SPEAKER_VOLUME 1.0f    // 喇叭/耳机 DAC 音量 0.0 ~ 1.0（1.0 = 最大）
#define MIC_GAIN       1.0f    // 麦克风 PGA 增益 0.0 ~ 1.0（1.0 = 24dB 最大；App 的 set_volume 会覆盖并保存）
#define PA_ENABLE      1       // 1 = 通话时打开功放（接喇叭）；0 = 只用耳机口

// ---- 麦克风处理链：噪声门 -> 基础增益(App 咪头音量滑块) -> 小范围自动匀化(AGC) ----
#define MIC_BASE_GAIN_MAX     8.0f  // 咪头音量 100% 对应的放大倍数（0% = 1 倍）
#define MIC_LEVEL_TARGET      3500  // AGC 匀化目标（平均振幅，满幅 32767）
#define MIC_AGC_MIN           0.5f  // AGC 只在 0.5 ~ 1.5 倍之间微调，响度主要由滑块决定
#define MIC_AGC_MAX           1.5f
// 软限幅：超过拐点的部分压缩，避免大声时硬削顶产生刺耳破音
#define LIMITER_KNEE          20000
#define LIMITER_RATIO         0.25f
// 麦克风电话带宽滤波（8kHz 采样）：一阶高通 ~150Hz、一阶低通 ~3.4kHz
#define HPF_COEF              0.889f  // exp(-2*pi*150/8000)
#define LPF_COEF              0.930f  // 1 - exp(-2*pi*3400/8000)
#define MIC_AGC_SMOOTH        0.2f
// 噪声门：没人说话时把底噪压掉，避免"呲呲"声。判定为语音：电平 > 底噪 * 倍数 + 偏移
#define GATE_SPEECH_RATIO     2.5f
#define GATE_SPEECH_OFFSET    40
#define GATE_ATTEN            0.0f  // 门关闭时保留的比例（0 = 完全静音；增益已帧内平滑，不会有咔哒）
// 远端(手机传来的)噪声门，同样逻辑，压掉手机麦克风的底噪
#define FAR_GATE_ATTEN        0.0f
// 远端连续安静这么多帧(60ms/帧)后把 ES8388 DAC 硬件静音，切掉喇叭里的模拟本底"沙沙"；有声立刻解除
#define DAC_MUTE_AFTER_FRAMES 8
// 喇叭音量：App 可通过 set_speaker_volume 指令（0~100）实时调，映射到 0 ~ SPEAKER_MAX_GAIN
#define SPEAKER_MAX_GAIN      6.0f // 喇叭音量 100% 对应的软件增益
#define SPEAKER_VOLUME_DEFAULT 50  // 默认喇叭音量百分比

#define JITTER_PREBUFFER 1     // 预缓冲帧数（每帧 60ms），越大越稳但延迟越高
#define JITTER_MAX       8     // 抖动缓冲上限，超过丢最旧的
#define JITTER_TRIM_AT   3     // 缓冲堆到这么多帧时悄悄丢 1 帧，防止时钟偏差让延迟越来越大

// I2S DMA 缓冲：越小延迟越低，太小会有杂音/断续。总延迟 ≈ 两者乘积换算的时长
#define I2S_BUF_SIZE   256     // 每块字节数
#define I2S_BUF_COUNT  4       // 块数

// ====== 回声抑制（外放喇叭必需，否则啸叫/回声）======
// 半双工做法：手机那头说话时压掉板子麦克风，切断"喇叭→麦克风"回声环。
// 用耳机时可关掉（改 0）。要电话式全双工同时讲，需另做硬件回声消除(AEC)。
#define ENABLE_ECHO_SUPPRESS 1
#define ECHO_FAR_THRESHOLD   400   // 远端语音判定阈值(平均振幅)，环境吵可调大
#define ECHO_HANGOVER_MS     300   // 远端停顿后继续静麦的时间(ms)，回声拖尾长就调大
#define ECHO_MIC_ATTEN       0.0f  // 抑制时麦克风保留比例(0=全静音，0.1=留一点)
#define ECHO_BREAKIN_RATIO   6     // 本地声音超过远端这么多倍时允许插话打断（越大越不容易被回路误触发）

// ====== 板载资源（ESP32-Audio-Kit V2.2）======
// 三色状态灯（v23 起）：蓝 = 对讲模式走 4G、红 = 对讲模式走 WiFi、绿 = 蓝牙音箱。同一时刻只亮一种颜色，闪法沿用原来的
//（慢闪 = 连网中 / 1 秒闪 = 配网热点 / 常亮 = 在线或手机已连 / 快闪 = 通话中 / 双闪 = 音箱等手机连）。
// 对讲模式下颜色跟着实际用的网络走：等模块/走 4G 时蓝，连 WiFi/走 WiFi 时红；切换网络颜色跟着变。
// 接线：用一颗"共阳" RGB LED（或三颗普通 LED 正极并到一起）：公共正极接板子 3.3V，红/蓝/绿三个负极各串 1kΩ 电阻接到下面三个 GPIO。
//   三个 GPIO 都在右下角那排竖排针 IO21 IO22 IO19 IO23 IO18 IO5 GND 上：红 → IO22，蓝 → IO19，绿 → IO5。
//   IO22 / IO19 就是板载 D4 / D5 两颗灯的脚，所以不外接灯时 D4 亮 = WiFi 模式、D5 亮 = 4G 模式，蓝牙模式板载没灯（要接外灯到 IO5 才看得到）。
//   IO23 / IO18 是 4G 串口线，别接错；IO5 同时是 KEY6 按键，接了灯以后 KEY6 别按。
#define PIN_LED_RED    22      // 红：对讲模式走 WiFi（= 板载 D4）
#define PIN_LED_BLUE   19      // 蓝：对讲模式走 4G（= 板载 D5；v22 以前是 pairing_gpio 的输出脚，v23 起该指令停用）
#define PIN_LED_GREEN  5       // 绿：蓝牙音箱模式（KEY6 排针）
#define LED_ACTIVE_LOW 1       // 1 = 低电平亮（共阳接 3.3V，和板载 D4/D5 一样）；如果灯是接到 GND 的（共阴），改 0——但那样板载 D4/D5 会反着亮

#define PING_INTERVAL_MS   15000
#define WIFI_CONNECT_TIMEOUT_MS 15000   // 单次连接等待
#define WIFI_CONNECT_RETRIES    3       // 连不上重试次数，全部失败才开配网热点
#define WIFI_RETRY_GAP_MS       4000    // 两次重试之间的间隔
// "WiFi 无用"（v28.6）：走 WiFi、WiFi 显示已连，但连不上服务器超过 WIFI_DEAD_MS → 当作没网，每 WIFI_DEAD_SCAN_MS 扫一次别的已知 WiFi
// （预存优先、再记住的），扫到就换；网络正常时不查、不切。0 = 关
#define WIFI_DEAD_MS            30000   // 连着 WiFi 但多久连不上服务器算"没网"
#define WIFI_DEAD_SCAN_MS       10000   // 没网期间多久扫一次（一次扫描 1.5~2 秒，别小于 10 秒）
#define WIFI_PRESET_BLIND_HIDDEN 1      // 开机预存没扫到、但周围有隐藏网络时，报名字盲连一次（多等最多 15 秒）。iPhone 热点整个停掉时这招无效；1 开 0 关
// 没网时（WiFi 连不上、4G 模块也没回应）板子开配网热点边等边查（v28.1，替代原来"热点死等 300 秒再重启"）：
#define NONET_WIFI_SCAN_MS   10000  // 每隔多久后台扫一次周围 WiFi，扫到预存/记住的就关热点去连。一次扫描本身 2~3 秒，低于 10 秒配网页面会卡
#define NONET_RESTART_MIN    30     // 连续这么多分钟热点无人配、扫不到已知 WiFi、模块无回应 → 重启一次自愈。0 不建议
                                    // （4G 模块不用等周期：串口一有回应立刻走 4G）
