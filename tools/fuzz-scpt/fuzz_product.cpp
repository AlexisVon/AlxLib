// Copyright (c) 2026 AlexisVon
// SPDX-License-Identifier: MIT

/// libFuzzer entry point: the input is AScript source, compiled to a product and then run from
/// that product, so the emitter and the .axp codec are part of the target. The compile mode is
/// picked from the input size, so it is deterministic and a crash replays in the same mode;
/// embed also exercises compile-time import inlining and its rejections.
#include "fuzz_common.h"

using namespace alx;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* _data, size_t _size) {
    if (_size == 0 || _size > 64 * 1024) return 0;

    script::engine* e = fuzz::engine_instance();
    bytes src(_data, _size);
    e->reset();
    const bool embed = (_size & 1) != 0;
    alx::script::compile_options opt;
    opt.embed = embed;
    bytes product = e->compile(bytes_view(src), fuzz::home_dir(), opt);
    if (product.empty()) return 0;
    (void) e->exec(bytes_view(product), fuzz::home_dir());
    return 0;
}
