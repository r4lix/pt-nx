#include "engine/core/log.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

namespace pt {
namespace {

std::mutex g_log_mutex;
FILE* g_log_file = nullptr;
uint64_t g_tick = 0;
const bool g_log_ticks = [] {
    const char* value = std::getenv("PT_LOG_TICKS");
    return value && *value == '1';
}();

const char* LevelTag(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return "debug";
    case LogLevel::Info: return "info";
    case LogLevel::Warn: return "warn";
    case LogLevel::Error: return "error";
    }
    return "?";
}

#ifdef PT_SWITCH
// The SD card takes 3 to 5 ms for a write, now and then hundreds, and stdio's own buffer is 1 KB: the 150 to 250 lines of a loop door were 50 ms
// and more of the game thread. Lines stay in memory until a thread of their own writes them once a second. A warning or an error is written at
// once, with every line before it, by the thread that logs it: the last lines before a crash are on the card.
struct Writer {
    std::mutex file;    // held while writing, taken before g_log_mutex
    std::string lines;  // not written yet; this and the rest under g_log_mutex
    std::condition_variable wake;
    bool running = false;
    std::thread thread;
};

Writer& TheWriter() {
    static Writer* writer = new Writer;  // never destroyed: static objects may log while they are
    return *writer;
}

void WriteLines() {
    Writer& writer = TheWriter();
    std::lock_guard file(writer.file);
    std::string lines;
    FILE* out = nullptr;
    {
        std::lock_guard lock(g_log_mutex);
        lines.swap(writer.lines);
        out = g_log_file;
    }
    if (out && !lines.empty()) {
        std::fwrite(lines.data(), 1, lines.size(), out);
        std::fflush(out);
    }
}

void RunWriter() {
    Writer& writer = TheWriter();
    std::unique_lock lock(g_log_mutex);
    while (writer.running) {
        writer.wake.wait_for(lock, std::chrono::seconds(1));
        lock.unlock();
        WriteLines();
        lock.lock();
    }
}

void StopWriter() {
    Writer& writer = TheWriter();
    {
        std::lock_guard lock(g_log_mutex);
        writer.running = false;
    }
    writer.wake.notify_all();
    writer.thread.join();
    WriteLines();
}
#endif

}

void LogSetFile(const char* path) {
#ifdef PT_SWITCH
    WriteLines();
    Writer& writer = TheWriter();
    std::lock_guard file(writer.file);
#endif
    std::lock_guard lock(g_log_mutex);
    if (g_log_file) {
        std::fclose(g_log_file);
    }
    g_log_file = path ? std::fopen(path, "w") : nullptr;
#ifdef PT_SWITCH
    if (g_log_file) {
        static char buffer[128 * 1024];
        std::setvbuf(g_log_file, buffer, _IOFBF, sizeof(buffer));
        if (!writer.running) {
            writer.running = true;
            try {
                writer.thread = std::thread(RunWriter);
                std::atexit(StopWriter);
            } catch (const std::system_error&) {
                writer.running = false;  // no thread: every line is written as it comes
            }
        }
    }
#endif
}

double LogSeconds() {
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    return duration<double>(steady_clock::now() - start).count();
}

void LogWrite(LogLevel level, std::string_view text) {
    const double seconds = LogSeconds();
    std::unique_lock lock(g_log_mutex);
    char tick[32] = "";
    if (g_log_ticks) {
        std::snprintf(tick, sizeof(tick), "#%llu ", static_cast<unsigned long long>(g_tick));
    }
    std::fprintf(stderr, "[%9.3f] %-5s %s%.*s\n", seconds, LevelTag(level), tick, static_cast<int>(text.size()), text.data());
#ifdef PT_SWITCH
    Writer& writer = TheWriter();
    char head[64];
    std::snprintf(head, sizeof(head), "[%9.3f] %-5s %s", seconds, LevelTag(level), tick);
    writer.lines.append(head).append(text).push_back('\n');
    const bool at_once = !writer.running || level == LogLevel::Warn || level == LogLevel::Error;
    lock.unlock();
    if (at_once) {
        WriteLines();
    }
#else
    if (g_log_file) {
        std::fprintf(g_log_file, "[%9.3f] %-5s %s%.*s\n", seconds, LevelTag(level), tick, static_cast<int>(text.size()), text.data());
        std::fflush(g_log_file);
    }
#endif
}

void LogSetTick(uint64_t tick) {
    std::lock_guard lock(g_log_mutex);
    g_tick = tick;
}

}
