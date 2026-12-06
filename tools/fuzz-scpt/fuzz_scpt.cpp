// Copyright (c) 2026 AlexisVon
// SPDX-License-Identifier: MIT

/// libFuzzer entry point: the input is AScript source, compiled and run by the real engine.
#include "fuzz_common.h"

using namespace alx;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* _data, size_t _size) {
    if (_size == 0 || _size > 64 * 1024) return 0; // the language surface, not bulk data

    script::engine* e = fuzz::engine_instance();
    bytes src(_data, _size);
    e->reset(); // one input, one clean root: an artifact must replay on its own
    (void) e->exec(bytes_view(src), fuzz::home_dir());
    return 0;
}
