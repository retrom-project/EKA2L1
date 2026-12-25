// SPDX-License-Identifier: GPL-3.0-or-later
#include <common/virtualmem.h>
#include <common/virtualmem_web.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace eka2l1 {
    host_path::host_path(std::string value)
        : value_(std::move(value)) {}
}

int main() {
    using namespace eka2l1::common;
    assert(get_host_page_size() == 4096);
    assert(is_memory_wx_exclusive());

    void *region = map_memory(16384);
    assert(region != nullptr);
    assert((reinterpret_cast<std::uintptr_t>(region) & 4095) == 0);

    auto u0 = get_web_memory_usage();
    assert(u0.reserved_bytes == 16384);
    assert(u0.committed_bytes == 0);

    // Commit middle two pages lazily.
    auto *bytes = static_cast<std::uint8_t *>(region);
    assert(commit(bytes + 4096, 8192, prot_read_write));
    auto u1 = get_web_memory_usage();
    assert(u1.committed_bytes == 8192);
    for (int i = 4096; i < 12288; ++i) {
        assert(bytes[i] == 0);
    }

    // Write sentinel, then decommit + recommit: data must be preserved (Unix semantics).
    bytes[5000] = 0x5A;
    assert(decommit(bytes + 4096, 4096));
    assert(commit(bytes + 4096, 8192, prot_read_write));
    assert(bytes[5000] == 0x5A);
    assert(get_web_memory_usage().committed_bytes == 8192);

    // Out-of-bounds commit must fail.
    assert(!commit(bytes + 16384, 4096, prot_read_write));
    assert(!commit(bytes + 12288, 8192, prot_read_write));

    assert(unmap_memory(region, 16384));
    auto u2 = get_web_memory_usage();
    assert(u2.reserved_bytes == 0);
    assert(u2.committed_bytes == 0);

    // Test map_file / unmap_file.
    const char *tmp = "/tmp/eka2l1_web_vmem_test.bin";
    {
        FILE *f = std::fopen(tmp, "wb");
        assert(f != nullptr);
        const char payload[] = "SYMBIAN_ROM_TEST_BYTES";
        assert(std::fwrite(payload, 1, sizeof(payload), f) == sizeof(payload));
        std::fclose(f);
    }
    void *mapped = map_file(eka2l1::host_path(tmp), prot_read, 0, true);
    assert(mapped != nullptr);
    assert(std::strcmp(static_cast<const char *>(mapped), "SYMBIAN_ROM_TEST_BYTES") == 0);
    assert(unmap_file(mapped));
    assert(!unmap_file(mapped));
    std::remove(tmp);

    auto u3 = get_web_memory_usage();
    assert(u3.reserved_bytes == 0);
    assert(u3.committed_bytes == 0);
    std::puts("virtualmem_web tests passed.");
    return 0;
}
