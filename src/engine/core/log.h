#pragma once

#include <cstdint>
#include <format>
#include <string_view>
#include <utility>

namespace pt {

enum class LogLevel { Debug, Info, Warn, Error };

void LogWrite(LogLevel level, std::string_view text);
void LogSetFile(const char* path);  // starts the file anew; nullptr: no file from now on
void LogSetTick(uint64_t tick);
double LogSeconds();  // seconds since the first log line (the time printed in the log)

template <typename... Args>
void LogDebug(std::format_string<Args...> fmt, Args&&... args) {
    LogWrite(LogLevel::Debug, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void LogInfo(std::format_string<Args...> fmt, Args&&... args) {
    LogWrite(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void LogWarn(std::format_string<Args...> fmt, Args&&... args) {
    LogWrite(LogLevel::Warn, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void LogError(std::format_string<Args...> fmt, Args&&... args) {
    LogWrite(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...));
}

}
