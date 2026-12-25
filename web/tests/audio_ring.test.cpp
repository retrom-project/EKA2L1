// SPDX-License-Identifier: GPL-3.0-or-later
#include <drivers/audio/backend/web/audio_ring_web.h>

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

int main() {
    using eka2l1::drivers::web_audio_ring;
    web_audio_ring ring;
    assert(ring.available_read() == 0);
    assert(ring.available_write() == web_audio_ring::kCapacityFrames);

    // Fill almost full, read half, then wrap around boundary.
    std::vector<float> in(12000 * 2);
    for (std::size_t i = 0; i < 12000; ++i) {
        in[i * 2 + 0] = static_cast<float>(i) * 0.0001f;
        in[i * 2 + 1] = -static_cast<float>(i) * 0.0001f;
    }
    assert(ring.write(in.data(), 12000) == 12000);
    assert(ring.available_read() == 12000);

    std::vector<float> out(8000 * 2, 0.0f);
    assert(ring.read(out.data(), 8000) == 8000);
    assert(ring.available_read() == 4000);
    assert(std::fabs(out[7999 * 2 + 0] - 0.7999f) < 1e-5f);

    // Write 10000 more frames (wraps across kCapacityFrames = 16384).
    std::vector<float> in2(10000 * 2);
    for (std::size_t i = 0; i < 10000; ++i) {
        in2[i * 2 + 0] = 0.25f;
        in2[i * 2 + 1] = -0.5f;
    }
    assert(ring.write(in2.data(), 10000) == 10000);
    assert(ring.available_read() == 14000);

    // Overrun accounting when pushing past capacity.
    assert(ring.write(in2.data(), 5000) == 2384);
    assert(ring.overrun_frames() == 2616);

    // Drain and verify wrap-around continuity.
    std::vector<float> drain(16384 * 2, 0.0f);
    assert(ring.read(drain.data(), 16384) == 16384);
    assert(ring.available_read() == 0);
    assert(std::fabs(drain[0] - 0.8000f) < 1e-5f);
    assert(std::fabs(drain[4000 * 2 + 0] - 0.25f) < 1e-5f);
    assert(std::fabs(drain[4000 * 2 + 1] + 0.5f) < 1e-5f);

    std::puts("web_audio_ring tests passed.");
    return 0;
}
