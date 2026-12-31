#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace winter::sdlog {
// start, flush and stop belong to the game thread. enqueue never touches the filesystem.
bool start(const std::string& directory, std::size_t limit = 2u * 1024u * 1024u);
bool active() noexcept;
void enqueue(int level, const char* tag, const char* sanitized);
void flush(bool force = false);
void stop();
void scene(int map, std::string_view name, int event);
} // namespace winter::sdlog
