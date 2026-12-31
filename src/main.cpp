// 《冬日狂想曲》Switch native direct-boot entry point.
// Allocates `WinterApp` on the heap so `main` stays well under the 4 KiB stack budget.

#include "app/WinterApp.hpp"

#include <memory>

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    auto app = std::make_unique<winter::app::WinterApp>();
    return app->run();
}
