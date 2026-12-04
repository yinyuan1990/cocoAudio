#pragma once
// 分模块日志：每个模块独立级别（config.h 里 LOG_LEVEL_xxx 设默认，运行时可用 set_log 指令改）。
// 每行格式：[秒.毫秒][模块] 内容。除串口外，可选把 INFO 以上日志上送服务器（device_log），
// 客户不开串口我们也能在管理后台看板子在干什么。上送走队列由主循环发出，任何任务里都能安全调用。
#include <Arduino.h>

constexpr int LOG_LINE_MAX = 200;   // 单条日志上限（含标签），超长截断（按 UTF-8 字符边界，不会截出半个汉字）。取日志的缓冲要 >= 这个值

enum LogLevel  : uint8_t { LOG_OFF = 0, LOG_ERR = 1, LOG_INFO = 2, LOG_DEBUG = 3 };
enum LogModule : uint8_t { LM_SYS = 0, LM_NET, LM_WS, LM_AUDIO, LM_BLE, LM_CMD, LM_BT, LM_COUNT };   // LM_BT = 蓝牙音箱模式

namespace Log {
void begin();
void printf(LogModule m, LogLevel lvl, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
bool setLevel(const char* moduleKey, int level);   // moduleKey: sys/net/ws/audio/ble/cmd/bt/all
int  level(LogModule m);
void setRemote(bool on);
bool remote();
bool popRemote(char* buf, size_t cap);             // 主循环：取一条待上送日志，没有返回 false
const char* moduleName(LogModule m);               // 中文标签
const char* moduleKey(LogModule m);                // 英文键（指令用）
String levelsJson();                               // {"sys":2,"ble":3,...}
}  // namespace Log

#define LOGE(m, ...) Log::printf(m, LOG_ERR,   __VA_ARGS__)
#define LOGI(m, ...) Log::printf(m, LOG_INFO,  __VA_ARGS__)
#define LOGD(m, ...) Log::printf(m, LOG_DEBUG, __VA_ARGS__)
