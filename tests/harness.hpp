#pragma once
// Minimal test harness (no external dependency): TEST(name) { ... CHECK(cond); CHECK_THROWS(expr); }
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "colq/types.hpp"

namespace fs = std::filesystem;
using colq::Error;

inline std::vector<std::pair<std::string, std::function<void()>>>& registry() {
    static std::vector<std::pair<std::string, std::function<void()>>> r;
    return r;
}
inline int g_failures = 0;
struct Registrar {
    Registrar(const char* n, std::function<void()> f) { registry().emplace_back(n, std::move(f)); }
};
#define TEST(name)                                   \
    static void name();                              \
    static Registrar reg_##name(#name, name);        \
    static void name()
#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) { ++g_failures; std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << "  " #cond "\n"; } \
    } while (0)
#define CHECK_THROWS(expr)                                                                    \
    do {                                                                                      \
        bool threw = false;                                                                   \
        try { expr; } catch (const Error&) { threw = true; }                                  \
        if (!threw) { ++g_failures; std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << "  expected colq::Error from " #expr "\n"; } \
    } while (0)

// A file in the temp folder that is removed at the end of the scope.
struct TempFile {
    std::string path;
    explicit TempFile(const std::string& name) {
        path = (fs::temp_directory_path() / ("colq_test_" + name)).string();
        fs::remove(path);
    }
    ~TempFile() { std::error_code ec; fs::remove(path, ec); }
};
