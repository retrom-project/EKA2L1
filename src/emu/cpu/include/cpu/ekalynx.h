// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include <cpu/arm_interface.h>
#include <cstdint>

namespace eka2l1::arm {
    struct ekalynx_jit_stats {
        bool supported {};
        std::uint64_t compiled_regions {};
        std::uint64_t active_regions {};
        std::uint64_t compiled_arm {};
        std::uint64_t compiled_thumb {};
        std::uint64_t compile_fail {};
        std::uint64_t compile_reject {};
        std::uint64_t compile_time_us {};
        std::uint64_t dispatches {};
        std::uint64_t jit_instructions {};
        std::uint64_t invalidations {};
        std::uint64_t evictions {};
        std::uint64_t wasm_bytes {};
    };

    std::unique_ptr<core> make_ekalynx_interpreter(exclusive_monitor *monitor);
    std::unique_ptr<core> make_ekalynx_interpreter(exclusive_monitor *monitor, bool enable_jit, std::uint32_t hot_threshold = 128);
    void get_ekalynx_jit_stats(ekalynx_jit_stats &out);
}
