#ifndef ELF_RUNTIME_GVISOR_TEST_UTIL_H
#define ELF_RUNTIME_GVISOR_TEST_UTIL_H

#include <cerrno>

#include "gmock/gmock.h"
#include "gtest/gtest.h"

#define SKIP_IF(condition) do { if (condition) GTEST_SKIP() << #condition; } while (0)

namespace gvisor::testing {

inline bool IsRunningOnGvisor() { return false; }

MATCHER(SyscallSucceeds, "returns a value other than -1") {
  return arg != static_cast<decltype(arg)>(-1);
}

MATCHER_P(SyscallSucceedsWithValue, expected, "returns the expected value") {
  return arg != static_cast<decltype(arg)>(-1) && arg == static_cast<decltype(arg)>(expected);
}

MATCHER_P(SyscallFailsWithErrno, expected, "returns -1 and sets the expected errno") {
  const int actual = errno;
  *result_listener << "with errno " << actual;
  return arg == static_cast<decltype(arg)>(-1) && actual == expected;
}

}  // namespace gvisor::testing

#endif
