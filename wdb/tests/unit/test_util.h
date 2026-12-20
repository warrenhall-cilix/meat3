#pragma once
#include <string>

// Linux-only tests carry this decorator; they are skipped (and reported as skipped) elsewhere.
#if defined(__linux__)
#define WDB_LINUX_ONLY doctest::skip(false)
#else
#define WDB_LINUX_ONLY doctest::skip(true)  // SKIPPED: requires Linux (/proc, /sys)
#endif
