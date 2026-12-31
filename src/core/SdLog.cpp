#include "core/SdLog.hpp"
#include "core/Log.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace winter::sdlog {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t kBatch = 64 * 1024;
std::atomic<bool> enabled{false};
std::atomic<bool> urgent{false};
std::mutex mutex;
std::string pending, failures, folder, last_scene;
std::size_t dropped = 0, max_bytes = 0;
int last_map = -1;
Clock::time_point epoch, last_flush;

struct Output {
    FILE* file = nullptr;
    std::size_t size = 0;

    void close() {
        if (file) std::fclose(file);
        file = nullptr;
        size = 0;
    }

    bool rotate(const char* current, const char* backup) {
        close();
        const auto path = folder + current;
        const auto old = folder + backup;
        if (::access(path.c_str(), F_OK) == 0) {
            // FAT does not support replacing an existing file by rename.
            if (::access(old.c_str(), F_OK) == 0 && std::remove(old.c_str()) != 0) return false;
            if (std::rename(path.c_str(), old.c_str()) != 0) return false;
        }
        file = std::fopen(path.c_str(), "wb");
        return file != nullptr;
    }

    bool write(const std::string& batch, const char* current, const char* backup) {
        if (batch.empty()) return true;
        if (size + batch.size() > max_bytes && !rotate(current, backup)) return false;
        size += batch.size();
        return std::fwrite(batch.data(), 1, batch.size(), file) == batch.size()
            && std::fflush(file) == 0;
    }
};
Output history, errors;
} // namespace

bool active() noexcept { return enabled.load(); }

bool start(const std::string& directory, std::size_t limit) {
    if (active()) return false;
    folder = directory + "/";
    if (::access((folder + "disable.flag").c_str(), F_OK) == 0) return false;
    (void)::mkdir(directory.c_str(), 0755);
    max_bytes = limit < kBatch ? kBatch : limit;
    if (!history.rotate("latest.log", "previous.log") ||
        !errors.rotate("errors.log", "previous-errors.log")) {
        history.close();
        errors.close();
        return false;
    }
    last_scene.clear();
    last_map = -1;
    epoch = last_flush = Clock::now();
    enabled = true;
    return true;
}

void enqueue(int level, const char* tag, const char* sanitized) {
    if (!active()) return;
    std::lock_guard lock(mutex);
    if (!active()) return;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - epoch);
    const auto line = std::to_string(ms.count()) + "ms [" +
        (level >= 3 ? "ERR" : level == 2 ? "WRN" : level == 1 ? "INF" : "DBG")
        + "][" + tag + "] " + sanitized + "\n";
    if (pending.size() + line.size() <= kBatch - 128) pending += line;
    else ++dropped;
    if (level >= 2 && failures.size() + line.size() <= kBatch) failures += line;
    if (level >= 3 || pending.size() >= kBatch / 2) urgent = true;
}

void flush(bool force) {
    if (!active()) return;
    const auto now = Clock::now();
    if (!force && !urgent && now - last_flush < std::chrono::seconds(1)) return;
    last_flush = now;
    std::string lines, warnings;
    {
        std::lock_guard lock(mutex);
        if (dropped) pending += "[SD] dropped " + std::to_string(dropped) + " messages\n";
        dropped = 0;
        pending.swap(lines);
        failures.swap(warnings);
        urgent = false;
    }
    if (!history.write(lines, "latest.log", "previous.log") ||
        !errors.write(warnings, "errors.log", "previous-errors.log")) {
        enabled = false;
        history.close();
        errors.close();
    }
}

void scene(int map, std::string_view name, int event) {
    if (!active() || (map == last_map && name == last_scene)) return;
    last_map = map;
    last_scene = name;
    log_info("Scene", "map=%d scene=%s event=%d", map, last_scene.c_str(), event);
}

void stop() {
    flush(true);
    std::lock_guard lock(mutex);
    enabled = false;
    history.close();
    errors.close();
    pending.clear();
    failures.clear();
    dropped = 0;
}
} // namespace winter::sdlog
