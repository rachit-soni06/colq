#include <exception>

#include "harness.hpp"

int main() {
    for (auto& [name, fn] : registry()) {
        int before = g_failures;
        try {
            fn();
        } catch (const std::exception& e) {
            ++g_failures;
            std::cerr << "  EXCEPTION in " << name << ": " << e.what() << '\n';
        }
        std::cout << (g_failures == before ? "[ ok ] " : "[FAIL] ") << name << '\n';
    }
    std::cout << (g_failures ? "FAILED: " : "all passed, ") << registry().size() << " tests, " << g_failures << " failed checks\n";
    return g_failures ? 1 : 0;
}
