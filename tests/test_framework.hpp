#pragma once

#include <cmath>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace betteram::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().push_back(TestCase{std::move(name), std::move(fn)});
    }
};

class AssertionFailure final : public std::exception {
public:
    explicit AssertionFailure(std::string msg) : msg_(std::move(msg)) {}
    [[nodiscard]] const char* what() const noexcept override { return msg_.c_str(); }

private:
    std::string msg_;
};

inline void fail(const char* file, int line, const std::string& msg) {
    std::ostringstream oss;
    oss << file << ":" << line << ": " << msg;
    throw AssertionFailure(oss.str());
}

inline int run_all(const char* suite_name) {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << suite_name << "::" << tc.name << "\n  " << ex.what() << "\n";
        } catch (...) {
            ++failed;
            std::cerr << "[FAIL] " << suite_name << "::" << tc.name << "\n  unknown exception\n";
        }
    }
    std::cout << "[SUITE] " << suite_name << ": " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

} // namespace betteram::test

#define BETTERAM_TEST(name)                                                               \
    static void betteram_test_fn_##name();                                                \
    static ::betteram::test::Registrar betteram_test_reg_##name(#name, betteram_test_fn_##name); \
    static void betteram_test_fn_##name()

#define BETTERAM_CHECK(expr)                                                              \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            ::betteram::test::fail(__FILE__, __LINE__, std::string("check failed: ") + #expr); \
        }                                                                                \
    } while (0)

#define BETTERAM_CHECK_EQ(a, b)                                                           \
    do {                                                                                 \
        const auto _a = (a);                                                             \
        const auto _b = (b);                                                             \
        if (!(_a == _b)) {                                                               \
            std::ostringstream _oss;                                                     \
            _oss << "expected equality: " << #a << " == " << #b;                         \
            ::betteram::test::fail(__FILE__, __LINE__, _oss.str());                       \
        }                                                                                \
    } while (0)

#define BETTERAM_CHECK_NEAR(a, b, eps)                                                    \
    do {                                                                                 \
        const double _a = static_cast<double>(a);                                        \
        const double _b = static_cast<double>(b);                                        \
        if (std::abs(_a - _b) > (eps)) {                                                 \
            std::ostringstream _oss;                                                     \
            _oss << "expected " << _a << " ~= " << _b << " (tol " << (eps) << ")";       \
            ::betteram::test::fail(__FILE__, __LINE__, _oss.str());                       \
        }                                                                                \
    } while (0)
