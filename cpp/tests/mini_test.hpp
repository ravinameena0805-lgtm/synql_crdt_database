#pragma once
// A tiny test framework (no external dependency): TEST(name) { CHECK(...); }
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mini {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline std::string where(const char* file, int line) { return std::string(file) + ":" + std::to_string(line) + ": "; }

} // namespace mini

#define TEST(name)                                          \
    static void test_##name();                              \
    static mini::Registrar registrar_##name(#name, test_##name); \
    static void test_##name()

#define CHECK(cond) \
    do { if (!(cond)) throw mini::Failure(mini::where(__FILE__, __LINE__) + "CHECK failed: " #cond); } while (0)

// like CHECK, with extra context (e.g. the random seed)
#define CHECK_MSG(cond, ctx) \
    do { if (!(cond)) throw mini::Failure(mini::where(__FILE__, __LINE__) + "CHECK failed: " #cond " [" + std::string(ctx) + "]"); } while (0)

#define CHECK_THROWS_AS(expr, Type)                                                                   \
    do {                                                                                              \
        bool caught_ = false;                                                                         \
        try { expr; } catch (const Type&) { caught_ = true; } catch (...) {}                          \
        if (!caught_) throw mini::Failure(mini::where(__FILE__, __LINE__) + "expected " #Type " from: " #expr); \
    } while (0)
