#include "lsmdb/utils/logger.h"

#include <chrono>
#include <ctime>
#include <iostream>

namespace lsmdb {
namespace {

const char* LevelName(LogLevel level) {
  switch (level) {
    case LogLevel::kDebug:
      return "DEBUG";
    case LogLevel::kInfo:
      return "INFO";
    case LogLevel::kWarn:
      return "WARN";
    case LogLevel::kError:
      return "ERROR";
  }
  return "UNKNOWN";
}

}  // namespace

Logger& Logger::Instance() {
  static Logger instance;
  return instance;
}

void Logger::SetLevel(LogLevel level) {
  std::lock_guard lock(mutex_);
  level_ = level;
}

void Logger::SetLogFile(const std::string& path) {
  std::lock_guard lock(mutex_);
  if (file_.is_open()) {
    file_.close();
  }
  file_.open(path, std::ios::out | std::ios::app);
}

void Logger::Log(LogLevel level, std::string_view message) {
  std::lock_guard lock(mutex_);
  if (level < level_) {
    return;
  }

  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  localtime_r(&t, &tm);

  char time_buf[32];
  std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm);

  const auto line =
      fmt::format("[{}] [{}] {}", time_buf, LevelName(level), message);

  std::cerr << line << '\n';
  if (file_.is_open()) {
    file_ << line << '\n';
    file_.flush();
  }
}

}  // namespace lsmdb
