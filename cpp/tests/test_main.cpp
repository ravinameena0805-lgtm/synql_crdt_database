#include "mini_test.hpp"

#include <chrono>
#include <cstring>
#include <iostream>

// usage: synql_tests [substring-filter] [--list]
int main(int argc, char** argv) {
    std::string filter;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--list") == 0) list = true;
        else filter = argv[i];
    }

    int run = 0, failed = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (const auto& t : mini::registry()) {
        if (!filter.empty() && std::string(t.name).find(filter) == std::string::npos) continue;
        if (list) {
            std::cout << t.name << "\n";
            continue;
        }
        ++run;
        try {
            t.fn();
            std::cout << "[ ok ] " << t.name << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "[FAIL] " << t.name << "\n         " << e.what() << "\n";
        } catch (...) {
            ++failed;
            std::cout << "[FAIL] " << t.name << "\n         unknown exception\n";
        }
    }
    if (list) return 0;
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "\n" << (run - failed) << "/" << run << " tests passed in " << secs << " s\n";
    return failed ? 1 : 0;
}
