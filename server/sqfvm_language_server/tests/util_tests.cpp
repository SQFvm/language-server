#include "../util.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>

namespace {
    [[noreturn]] void fail(const char *message) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main() {
    if (!is_pboprefix_path(std::filesystem::path{"addon"} / "$PBOPREFIX$"))
        fail("extensionless PBO prefix marker was not recognized");
    if (!is_pboprefix_path(std::filesystem::path{"addon"} / "$PBOPREFIX$.txt"))
        fail(".txt PBO prefix marker was not recognized");
    if (!is_pboprefix_path(std::filesystem::path{"addon"} / "$pboprefix$.TXT"))
        fail("PBO prefix marker matching was not case-insensitive");
    if (is_pboprefix_path(std::filesystem::path{"addon"} / "$PBOPREFIX$.sqf"))
        fail("unrelated PBO prefix-like filename was recognized");
    return 0;
}
