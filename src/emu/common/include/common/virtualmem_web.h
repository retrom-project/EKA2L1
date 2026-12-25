// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace eka2l1::common {
    struct web_memory_usage {
        std::size_t reserved_bytes = 0;
        std::size_t committed_bytes = 0;
    };

    web_memory_usage get_web_memory_usage();
}
