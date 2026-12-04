#include "log.h"
#include "config.h"
#include <stdarg.h>

namespace {
constexpr int REMOTE_CAP = 16;    // 待上送队列条数，满了丢新来的（不阻塞）。队列占 16×LOG_LINE_MAX = 3.2KB

// 截断后把结尾不完整的 UTF-8 字符去掉。半个汉字上送服务器会被 ws 库判为非法 UTF-8 文本帧（1007），
// 服务器没兜住直接崩过一次（2026-09-11 17:12，"4G 模块串口已开…等模块上�"）
int trimUtf8(char* s, int n) {
  int p = n - 1;
  while (p >= 0 && ((uint8_t)s[p] & 0xC0) == 0x80) p--;   // 退到最后一个非续字节
  if (p < 0) return 0;
  uint8_t b = (uint8_t)s[p];
  int need = (b < 0x80) ? 1 : (b >= 0xF0) ? 4 : (b >= 0xE0) ? 3 : (b >= 0xC0) ? 2 : 1;
  return (p + need > n) ? p : n;   // 最后那个字符没凑齐 → 连它一起砍掉
}

const char* NAMES[LM_COUNT] = { "系统", "网络", "服务器", "音频", "蓝牙", "指令", "音箱" };
const char* KEYS[LM_COUNT]  = { "sys", "net", "ws", "audio", "ble", "cmd", "bt" };
uint8_t levels[LM_COUNT]    = { LOG_LEVEL_SYS, LOG_LEVEL_NET, LOG_LEVEL_WS, LOG_LEVEL_AUDIO, LOG_LEVEL_BLE, LOG_LEVEL_CMD, LOG_LEVEL_BT };

volatile bool  remoteOn = LOG_REMOTE_DEFAULT;
QueueHandle_t  remoteQ  = nullptr;
}  // namespace

namespace Log {

void begin() {
  if (remoteOn && !remoteQ) remoteQ = xQueueCreate(REMOTE_CAP, LOG_LINE_MAX);
}

void printf(LogModule m, LogLevel lvl, const char* fmt, ...) {
  if (m >= LM_COUNT || lvl == LOG_OFF || levels[m] < lvl) return;
  char line[LOG_LINE_MAX];
  uint32_t ms = millis();
  int n = snprintf(line, sizeof(line), "[%4lu.%03lu][%s]%s ", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000), NAMES[m],
                   lvl == LOG_ERR ? "[错误]" : (lvl == LOG_DEBUG ? "[调试]" : ""));
  va_list ap;
  va_start(ap, fmt);
  if (n < (int)sizeof(line)) n += vsnprintf(line + n, sizeof(line) - n, fmt, ap);
  va_end(ap);
  if (n >= (int)sizeof(line) - 1) n = trimUtf8(line, sizeof(line) - 2);   // 留 1 字节给下面的换行
  line[n] = 0;
  // 上送：只送 INFO 和错误，调试级只留串口，避免占带宽（先入队再补换行，队列里存的是不带换行的）
  if (remoteOn && remoteQ && lvl <= LOG_INFO) xQueueSend(remoteQ, line, 0);
  // 串口：一次 write 整行，Serial 内部有锁，多任务同时打印也不会把一行拆开
  line[n++] = '\n';
  Serial.write((const uint8_t*)line, n);
}

bool setLevel(const char* key, int level) {
  if (!key || level < LOG_OFF || level > LOG_DEBUG) return false;
  if (!strcmp(key, "all")) { for (int i = 0; i < LM_COUNT; i++) levels[i] = level; return true; }
  for (int i = 0; i < LM_COUNT; i++) if (!strcmp(key, KEYS[i])) { levels[i] = level; return true; }
  return false;
}
int  level(LogModule m) { return m < LM_COUNT ? levels[m] : 0; }
// 上送队列（16×160 = 2.5KB）只在上送开着时存在：音箱模式断网、开机就关，省下这块内存
void setRemote(bool on) {
  if (on && !remoteQ) remoteQ = xQueueCreate(REMOTE_CAP, LOG_LINE_MAX);
  remoteOn = on;
  if (!on && remoteQ) { QueueHandle_t q = remoteQ; remoteQ = nullptr; vTaskDelay(1); vQueueDelete(q); }
}
bool remote()           { return remoteOn; }
bool popRemote(char* buf, size_t cap) {
  if (!remoteQ || cap < LOG_LINE_MAX) return false;
  return xQueueReceive(remoteQ, buf, 0) == pdTRUE;
}
const char* moduleName(LogModule m) { return m < LM_COUNT ? NAMES[m] : "?"; }
const char* moduleKey(LogModule m)  { return m < LM_COUNT ? KEYS[m] : "?"; }
String levelsJson() {
  String s = "{";
  for (int i = 0; i < LM_COUNT; i++) { if (i) s += ","; s += "\""; s += KEYS[i]; s += "\":"; s += levels[i]; }
  s += "}";
  return s;
}

}  // namespace Log
