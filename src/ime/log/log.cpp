#include "log/log.h"

#include <windows.h>  // GetLocalTime / SYSTEMTIME（行首时间戳）

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace ime {

FILE* g_log = nullptr;

#ifndef BEAUTYPE_RELEASE
static const int kDefaultLogLevel = kLogDebug;  // 测试构建：全量
#else
static const int kDefaultLogLevel = kLogInfo;   // 发布构建：INFO 起
#endif
static int g_log_level = kDefaultLogLevel;

int GetLogLevel() { return g_log_level; }

void SetLogLevel(int level) {
  if (level >= kLogDebug && level <= kLogError) {
    g_log_level = level;
  }
}

static int LevelFromPrefix(const char* fmt) {
  // ERROR（功能失败）
  if (std::strncmp(fmt, "[FAIL]", 6) == 0) return kLogError;
  if (std::strncmp(fmt, "[tsf] 拉起失败", std::strlen("[tsf] 拉起失败")) == 0) return kLogError;
  // WARN（意外但已处理 / 回退 / 安全事件）
  if (std::strncmp(fmt, "[server] 警告", std::strlen("[server] 警告")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[server] 桌宠组件缺失", std::strlen("[server] 桌宠组件缺失")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[skin] 预览加载失败", std::strlen("[skin] 预览加载失败")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[skin] 预览路径", std::strlen("[skin] 预览路径")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[pet-push] 鉴权失败断开", std::strlen("[pet-push] 鉴权失败断开")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[rime-engine] 部署产物校验失败",
                   std::strlen("[rime-engine] 部署产物校验失败")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[candidate] server 定位 GetTextExt 两路全失败",
                   std::strlen("[candidate] server 定位 GetTextExt 两路全失败")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[tsf] GetResponseData 解析失败",
                   std::strlen("[tsf] GetResponseData 解析失败")) == 0) return kLogWarn;
  if (std::strncmp(fmt, "[tsf] 组合被宿主终止", std::strlen("[tsf] 组合被宿主终止")) == 0) return kLogWarn;
  // DEBUG（每键/每响应噪音与探针，测试全量可见、发布默认关）
  if (std::strncmp(fmt, "[debug]", 7) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[handler] SyncUi", std::strlen("[handler] SyncUi")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[handler] SendResponse", std::strlen("[handler] SendResponse")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[handler] ProcessKey", std::strlen("[handler] ProcessKey")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] 收到按键释放", std::strlen("[tsf] 收到按键释放")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] OnTestKeyDown", std::strlen("[tsf] OnTestKeyDown")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] 按键", std::strlen("[tsf] 按键")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] key→server", std::strlen("[tsf] key→server")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] 服务端未吃键", std::strlen("[tsf] 服务端未吃键")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] commit宽字符字节", std::strlen("[tsf] commit宽字符字节")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] 组合刷新", std::strlen("[tsf] 组合刷新")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] 属性", std::strlen("[tsf] 属性")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[tsf] GUID_PROP_COMPOSING", std::strlen("[tsf] GUID_PROP_COMPOSING")) == 0) return kLogDebug;
  if (std::strncmp(fmt, "[candidate] server GetTextExt", std::strlen("[candidate] server GetTextExt")) == 0) return kLogDebug;
  return kLogInfo;
}

void LogF(const char* fmt, ...) {
  if (g_log == nullptr) {
    return;
  }
  // 分级过滤：发布默认 kLogInfo(1) 起，DEBUG(0) 行不落盘（排障 SetLogLevel(0) 恢复全量）
  if (LevelFromPrefix(fmt) < g_log_level) {
    return;
  }
  static CRITICAL_SECTION g_log_cs;
  static bool g_log_cs_ready = false;
  static bool g_at_line_start = true;
  if (!g_log_cs_ready) {
    InitializeCriticalSection(&g_log_cs);
    g_log_cs_ready = true;
  }
  EnterCriticalSection(&g_log_cs);
  char buf[4096];
  std::va_list args;
  va_start(args, fmt);
  const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n > 0) {
    if (g_at_line_start) {
      SYSTEMTIME st{};
      GetLocalTime(&st);
      char ts[32] = {};
      std::snprintf(ts, sizeof(ts), "[%02d:%02d:%02d.%03d] ", st.wHour,
                    st.wMinute, st.wSecond, st.wMilliseconds);
      std::fputs(ts, g_log);
    }
    std::fputs(buf, g_log);
    g_at_line_start = (buf[n - 1] == '\n');
    std::fflush(g_log);  // 常驻进程日志实时落盘
  }
  LeaveCriticalSection(&g_log_cs);
}

}  // namespace ime
