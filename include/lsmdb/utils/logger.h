#pragma once

#include <fmt/format.h>

#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace lsmdb {

enum class LogLevel {
  kDebug,
  kInfo,
  kWarn,
  kError,
};

class Logger {
 public:
  static Logger& Instance();

  void SetLevel(LogLevel level);
  void SetLogFile(const std::string& path);

  void Log(LogLevel level, std::string_view message);

  template <typename... Args>
  void Debug(fmt::format_string<Args...> fmt_str, Args&&... args) {
    if (level_ > LogLevel::kDebug) {
      return;
    }
    Log(LogLevel::kDebug, fmt::format(fmt_str, std::forward<Args>(args)...));
  }

 private:
  Logger() = default;

  LogLevel level_{LogLevel::kInfo};
  std::mutex mutex_;
  std::ofstream file_;
};

inline void LogInfo(std::string_view message) {
  Logger::Instance().Log(LogLevel::kInfo, message);
}

inline void LogWarn(std::string_view message) {
  Logger::Instance().Log(LogLevel::kWarn, message);
}

inline void LogError(std::string_view message) {
  Logger::Instance().Log(LogLevel::kError, message);
}

template <typename... Args>
void LogInfo(fmt::format_string<Args...> fmt_str, Args&&... args) {
  Logger::Instance().Log(LogLevel::kInfo,
                         fmt::format(fmt_str, std::forward<Args>(args)...));
}

template <typename... Args>
void LogWarn(fmt::format_string<Args...> fmt_str, Args&&... args) {
  Logger::Instance().Log(LogLevel::kWarn,
                         fmt::format(fmt_str, std::forward<Args>(args)...));
}

template <typename... Args>
void LogError(fmt::format_string<Args...> fmt_str, Args&&... args) {
  Logger::Instance().Log(LogLevel::kError,
                         fmt::format(fmt_str, std::forward<Args>(args)...));
}

}  // namespace lsmdb
