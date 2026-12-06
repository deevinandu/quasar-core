#ifndef QUASAR_TEST_UTIL_H
#define QUASAR_TEST_UTIL_H

// Minimal test harness: checks are always evaluated (unlike assert, which
// disappears in Release builds) and each suite exits non-zero on any failure.

#include <iostream>
#include <string>

namespace qtest {

inline int failures = 0;

inline void check(bool ok, const std::string& name) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
    if (!ok) failures++;
}

inline int finish(const std::string& suite) {
    std::cout << suite << (failures ? " tests FAILED" : " tests SUCCESSFUL") << std::endl;
    return failures ? 1 : 0;
}

} // namespace qtest

using qtest::check;

#endif // QUASAR_TEST_UTIL_H
