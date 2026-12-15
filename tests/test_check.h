#pragma once

#include <cstdlib>
#include <iostream>

// Always-active test assertion macro (never compiled out by -DNDEBUG in Release builds).
#define EDMP_CHECK(expr)                                                                         \
    do {                                                                                         \
        if (!(expr)) {                                                                           \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr << '\n';         \
            std::abort();                                                                        \
        }                                                                                        \
    } while (false)
