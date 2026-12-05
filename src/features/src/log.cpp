#include "kibo/logger.hpp"
#include <algorithm>
#include <cstdio>
#include <utility>

namespace kibo {
namespace {
constexpr std::size_t max_message = 1024;
constexpr std::uintmax_t max_file = 256 * 1024;
constexpr ULONGLONG duplicate_window = 30000;
constexpr ULONGLONG burst_window = 10000;
constexpr unsigned max_burst = 8;

std::string Message(std::string_view source) {
    auto size = std::min(source.size(), max_message);
    if (size < source.size())
        while (size && (static_cast<unsigned char>(source[size]) & 0xc0) == 0x80) --size;
    std::string result(source.substr(0, size));
    for (char& c : result)
        if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    if (size < source.size()) result += "...";
    return result;
}
const char* Level(LogLevel level) {
    switch (level) {
    case LogLevel::info: return "INFO";
    case LogLevel::warning: return "WARN";
    default: return "ERROR";
    }
}
}

void Logger::Initialize(const std::filesystem::path& directory) noexcept {
    try {
        if (directory.empty()) return;
        path_ = directory / L"kibo.log";
        enabled_.store(true, std::memory_order_release);
    } catch (...) { enabled_.store(false, std::memory_order_release); }
}

void Logger::Write(LogLevel level, std::string_view source) noexcept {
    if (source.empty() || !enabled_.load(std::memory_order_acquire)) return;
    try {
        auto message = Message(source);
        const auto now = GetTickCount64();
        std::lock_guard lock(mutex_);
        for (const auto& recent : recent_)
            if (recent.level == level && recent.message == message && now - recent.time < duplicate_window) return;
        if (now - window_ >= burst_window) { window_ = now; accepted_ = 0; }
        if (accepted_ >= max_burst || pending_.size() >= 64) return;
        Record record; GetSystemTime(&record.time); record.level = level; record.message = message;
        pending_.push_back(std::move(record));
        if (recent_.size() >= 64) recent_.pop_front();
        recent_.push_back({level, std::move(message), now});
        ++accepted_;
    } catch (...) { }
}

LogSink Logger::Sink() noexcept {
    return {[](void* context, LogLevel level, std::string_view message) noexcept {
        static_cast<Logger*>(context)->Write(level, message);
    }, this};
}

bool Logger::Open() {
    std::error_code error;
    std::filesystem::create_directories(path_.parent_path(), error);
    if (error) return false;
    file_.open(path_, std::ios::binary | std::ios::app);
    if (!file_) return false;
    bytes_ = std::filesystem::file_size(path_, error);
    return !error;
}

bool Logger::Rotate() {
    file_.close();
    auto backup = path_; backup += L".1";
    std::error_code error;
    std::filesystem::remove(backup, error);
    if (error) return false;
    std::filesystem::rename(path_, backup, error);
    if (error) return false;
    file_.open(path_, std::ios::binary | std::ios::trunc);
    bytes_ = 0;
    return static_cast<bool>(file_);
}

void Logger::Flush(bool force) noexcept {
    if (!enabled_.load(std::memory_order_acquire)) return;
    const auto now = GetTickCount64();
    if (!force && now < next_flush_) return;
    next_flush_ = now + 1000;
    try {
        { std::lock_guard lock(mutex_); if (pending_.empty()) return; }
        std::deque<Record> batch;
        { std::lock_guard lock(mutex_); batch.swap(pending_); }
        if (batch.empty()) return;
        if (!file_.is_open() && !Open()) { enabled_.store(false); return; }
        for (const auto& record : batch) {
            const auto& t = record.time;
            char prefix[64]{};
            const auto size = std::snprintf(prefix, sizeof(prefix), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ [%s] ",
                unsigned(t.wYear), unsigned(t.wMonth), unsigned(t.wDay), unsigned(t.wHour), unsigned(t.wMinute), unsigned(t.wSecond), unsigned(t.wMilliseconds), Level(record.level));
            const auto line = std::string(prefix, static_cast<std::size_t>(size)) + record.message + '\n';
            if (bytes_ + line.size() > max_file && !Rotate()) { enabled_.store(false); return; }
            file_.write(line.data(), static_cast<std::streamsize>(line.size()));
            bytes_ += line.size();
        }
        file_.flush();
        if (!file_) enabled_.store(false);
    } catch (...) { enabled_.store(false, std::memory_order_release); }
}
}
