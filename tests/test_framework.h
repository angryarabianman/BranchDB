#pragma once

// Tiny self-registering test framework (no external dependencies).
//
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); CHECK_THROWS(expr, ErrorCode::X); }

#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "common/error.h"

namespace testing {

struct TestCase {
    std::string name;
    std::function<void()> body;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> body) {
        registry().push_back({name, std::move(body)});
    }
};

struct Failure {
    std::string message;
};

[[noreturn]] inline void fail(const char* file, int line, const std::string& what) {
    throw Failure{std::string(file) + ":" + std::to_string(line) + ": " + what};
}

} // namespace testing

#define TEST(name)                                                        \
    static void test_##name();                                            \
    static testing::Registrar registrar_##name(#name, test_##name);       \
    static void test_##name()

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) testing::fail(__FILE__, __LINE__, "CHECK failed: " #cond); \
    } while (0)

#define CHECK_EQ(a, b)                                                    \
    do {                                                                  \
        if (!((a) == (b))) testing::fail(__FILE__, __LINE__, "CHECK_EQ failed: " #a " == " #b); \
    } while (0)

#define CHECK_THROWS(expr, errorCode)                                     \
    do {                                                                  \
        bool thrown_ = false;                                             \
        try {                                                             \
            (void)(expr);                                                 \
        } catch (const branchdb::Error& e_) {                             \
            thrown_ = e_.code() == (errorCode);                           \
        }                                                                 \
        if (!thrown_) testing::fail(__FILE__, __LINE__, "expected " #errorCode " from: " #expr); \
    } while (0)
