// Minimal test helpers for b3setup_test.
#pragma once
#include <cstdio>
#include <string>

inline int test_failures = 0;

inline void expect(bool ok, const std::string& what, const std::string& got) {
    if (ok) return;
    test_failures++;
    std::printf("FAIL: %s\n  got: %s\n", what.c_str(), got.c_str());
}

inline void expect_contains(const std::string& got, const std::string& part, const std::string& what) {
    expect(got.find(part) != std::string::npos, what + " (expected \"" + part + "\")", got);
}
