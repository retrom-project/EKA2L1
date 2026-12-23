// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <drivers/audio/audio.h>
#include <drivers/audio/backend/web/audio_ring_web.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace eka2l1::drivers {
    class web_audio_output_stream;

    struct web_audio_stats {
        std::uint32_t sample_rate = 48000;
        std::uint32_t queued_frames = 0;
        std::uint32_t active_streams = 0;
        std::uint64_t produced_frames = 0;
        std::uint64_t consumed_frames = 0;
        std::uint64_t overrun_frames = 0;
    };

    class web_audio_driver final : public audio_driver {
    public:
        static constexpr std::uint32_t kOutputSampleRate = 48000;

        explicit web_audio_driver(const std::uint32_t initial_master_volume = 100,
            const player_type preferred_midi_backend = player_type_tsf);
        ~web_audio_driver() override;

        std::unique_ptr<audio_output_stream> new_output_stream(const std::uint32_t sample_rate,
            const std::uint8_t channels, data_callback callback) override;

        std::unique_ptr<audio_input_stream> new_input_stream(const std::uint32_t sample_rate,
            const std::uint8_t channels, data_callback callback) override;

        std::uint32_t native_sample_rate() override {
            return kOutputSampleRate;
        }

        std::size_t read_mixed_frames(float *interleaved_stereo, const std::size_t max_frames);
        web_audio_stats get_stats();

        void register_stream(web_audio_output_stream *stream);
        void unregister_stream(web_audio_output_stream *stream);

    private:
        void mixer_loop();

        std::mutex streams_mutex_;
        std::vector<web_audio_output_stream *> streams_;
        web_audio_ring ring_;
        std::atomic<bool> stop_{ false };
        std::thread mixer_thread_;
    };
}
