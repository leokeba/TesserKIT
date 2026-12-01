// Shared by the libFuzzer harnesses (test/fuzz/README.md). Each harness is
// its own program, so this holds only what they all use.
#pragma once

#include <stdio.h>
#include <stdlib.h>

#include <string>

namespace fuzz {

// Aborts (a crash libFuzzer keeps) with what broke.
[[noreturn]] inline void fail(const char* what, const std::string& detail) {
    fprintf(stderr, "FUZZ CHECK FAILED: %s\n%s\n", what, detail.c_str());
    abort();
}

}  // namespace fuzz
