#include "core/Log.hpp"
#include "core/SdLog.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace winter;

static std::string read_file(const fs::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

#define CHECK(x) do { if (!(x)) { std::cerr << "Failed: " #x << '\n'; return 1; } } while (0)
int main() {
    auto path = (fs::temp_directory_path() / "winter-log-XXXXXX").string();
    CHECK(::mkdtemp(path.data()));
    const fs::path dir(path);
    CHECK(sdlog::start(path, 65536));
    static int seen = 0;
    set_log_sink([](int, const char*, const char*) { ++seen; });
    sdlog::scene(1, "Scene_Map", 5);
    sdlog::scene(1, "Scene_Map", 5);
    log_error("Test", "failed token=my_secret_value");
    sdlog::flush();
    CHECK(seen == 2);
    auto first = read_file(dir / "latest.log");
    CHECK(first.find("Scene_Map") != std::string::npos);
    CHECK(first.find("my_secret_value") == std::string::npos);
    CHECK(read_file(dir / "errors.log").find("failed") != std::string::npos);
    sdlog::stop();
    CHECK(sdlog::start(path, 65536));
    CHECK(read_file(dir / "previous.log") == first);
    CHECK(read_file(dir / "previous-errors.log").find("failed") != std::string::npos);
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 200; ++j) log_warn("Test", "%0200d", j);
        sdlog::flush(true);
    }
    log_info("Test", "last line");
    sdlog::stop();
    set_log_sink(nullptr);
    for (auto& f : fs::directory_iterator(dir)) CHECK(f.file_size() <= 65536);
    CHECK(read_file(dir / "latest.log").find("last line") != std::string::npos);
    std::ofstream(dir / "disable.flag").close();
    CHECK(!sdlog::start(path));
    CHECK(read_file(dir / "latest.log").find("last line") != std::string::npos);
    CHECK(!sdlog::start((dir / "disable.flag" / "invalid").string()));
    fs::remove_all(dir);
}
