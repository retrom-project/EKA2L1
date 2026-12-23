// SPDX-License-Identifier: GPL-3.0-or-later
#include <drivers/audio/backend/web/audio_web.h>
#include <common/thread.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace eka2l1::drivers {
    class web_audio_output_stream final : public audio_output_stream {
    public:
        web_audio_output_stream(web_audio_driver *driver, const std::uint32_t rate,
            const std::uint8_t ch, data_callback cb)
            : audio_output_stream(driver, rate ? rate : web_audio_driver::kOutputSampleRate, ch ? ch : 2)
            , web_driver_(driver)
            , callback_(std::move(cb)) {
            web_driver_->register_stream(this);
        }

        ~web_audio_output_stream() override {
            stop();
            web_driver_->unregister_stream(this);
        }

        bool start() override {
            std::lock_guard<std::mutex> lock(state_mutex_);
            pausing_.store(false, std::memory_order_release);
            if (!playing_.load(std::memory_order_acquire)) {
                draining_ = false;
                drained_ = false;
                drain_countdown_frames_ = 0;
                resample_phase_ = 0.0;
                src_buffer_.clear();
                playing_.store(true, std::memory_order_release);
            }
            return true;
        }

        bool stop() override {
            std::lock_guard<std::mutex> lock(state_mutex_);
            playing_.store(false, std::memory_order_release);
            pausing_.store(false, std::memory_order_release);
            draining_ = false;
            drained_ = false;
            drain_countdown_frames_ = 0;
            src_buffer_.clear();
            return true;
        }

        void pause() override {
            pausing_.store(true, std::memory_order_release);
        }

        bool is_playing() override {
            return playing_.load(std::memory_order_acquire);
        }

        bool is_pausing() override {
            return pausing_.load(std::memory_order_acquire);
        }

        bool set_volume(const float volume) override {
            volume_.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
            return true;
        }

        float get_volume() const override {
            return volume_.load(std::memory_order_relaxed);
        }

        bool current_frame_position(std::uint64_t *pos) override {
            if (!pos) {
                return false;
            }
            *pos = position_frames_.load(std::memory_order_relaxed);
            return true;
        }

        // Mixes `out_frames` at `out_rate` stereo float into `mix_buf`.
        // Returns true if this stream was actively playing.
        bool mix_into(float *mix_buf, const std::size_t out_frames, const std::uint32_t out_rate, const float master_gain) {
            std::function<void()> pending_drain_cb;
            bool active = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                if (!playing_.load(std::memory_order_acquire)) {
                    return false;
                }
                active = true;
                if (pausing_.load(std::memory_order_acquire) || (driver_ && driver_->suspending())) {
                    return true;
                }
                if (draining_) {
                    if (!drained_) {
                        if (drain_countdown_frames_ <= out_frames) {
                            drain_countdown_frames_ = 0;
                            drained_ = true;
                            pending_drain_cb = drained_callback_;
                        } else {
                            drain_countdown_frames_ -= out_frames;
                        }
                    }
                    goto done_lock;
                }

                const double step = static_cast<double>(sample_rate) / static_cast<double>(out_rate);
                const std::size_t needed_src = static_cast<std::size_t>(std::ceil(resample_phase_ + out_frames * step)) + 2;
                if (src_buffer_.size() < needed_src * channels) {
                    const std::size_t existing_frames = src_buffer_.size() / channels;
                    const std::size_t pull_frames = needed_src - existing_frames;
                    const std::size_t old_samples = src_buffer_.size();
                    src_buffer_.resize((existing_frames + pull_frames) * channels, 0);
                    std::size_t got = 0;
                    if (callback_) {
                        try {
                            got = callback_(src_buffer_.data() + old_samples, pull_frames);
                        } catch (...) {
                            got = 0;
                        }
                    }
                    if (got < pull_frames) {
                        std::memset(src_buffer_.data() + old_samples + got * channels, 0,
                            (pull_frames - got) * channels * sizeof(std::int16_t));
                        draining_ = true;
                        // Approximate playout time for the remaining frames in the buffer.
                        const double remaining_out = static_cast<double>(existing_frames + got) / step;
                        drain_countdown_frames_ = static_cast<std::size_t>(std::ceil(remaining_out)) + out_frames;
                    }
                    position_frames_.fetch_add(static_cast<std::uint64_t>(got), std::memory_order_relaxed);
                }

                const float gain = volume_.load(std::memory_order_relaxed) * master_gain * (1.0f / 32768.0f);
                const std::size_t total_src_frames = src_buffer_.size() / channels;
                double pos = resample_phase_;
                for (std::size_t i = 0; i < out_frames; ++i) {
                    const std::size_t idx0 = std::min(static_cast<std::size_t>(pos), total_src_frames > 0 ? total_src_frames - 1 : 0);
                    const std::size_t idx1 = std::min(idx0 + 1, total_src_frames > 0 ? total_src_frames - 1 : 0);
                    const float frac = static_cast<float>(pos - static_cast<double>(idx0));
                    float l = 0.0f;
                    float r = 0.0f;
                    if (total_src_frames > 0) {
                        if (channels == 1) {
                            const float s0 = static_cast<float>(src_buffer_[idx0]);
                            const float s1 = static_cast<float>(src_buffer_[idx1]);
                            l = r = (s0 + (s1 - s0) * frac) * gain;
                        } else {
                            const float l0 = static_cast<float>(src_buffer_[idx0 * channels + 0]);
                            const float r0 = static_cast<float>(src_buffer_[idx0 * channels + 1]);
                            const float l1 = static_cast<float>(src_buffer_[idx1 * channels + 0]);
                            const float r1 = static_cast<float>(src_buffer_[idx1 * channels + 1]);
                            l = (l0 + (l1 - l0) * frac) * gain;
                            r = (r0 + (r1 - r0) * frac) * gain;
                        }
                    }
                    mix_buf[i * 2 + 0] += l;
                    mix_buf[i * 2 + 1] += r;
                    pos += step;
                }

                const std::size_t consumed_src = std::min(static_cast<std::size_t>(pos), total_src_frames);
                resample_phase_ = pos - static_cast<double>(consumed_src);
                if (consumed_src > 0) {
                    src_buffer_.erase(src_buffer_.begin(), src_buffer_.begin() + consumed_src * channels);
                }
            }
        done_lock:
            if (pending_drain_cb) {
                try {
                    pending_drain_cb();
                } catch (...) {
                }
            }
            return active;
        }

    private:
        web_audio_driver *web_driver_;
        data_callback callback_;
        std::mutex state_mutex_;
        std::atomic<bool> playing_{ false };
        std::atomic<bool> pausing_{ false };
        std::atomic<float> volume_{ 1.0f };
        std::atomic<std::uint64_t> position_frames_{ 0 };
        bool draining_{ false };
        bool drained_{ false };
        std::size_t drain_countdown_frames_{ 0 };
        double resample_phase_{ 0.0 };
        std::vector<std::int16_t> src_buffer_;
    };

    class web_audio_input_stream final : public audio_input_stream {
    public:
        web_audio_input_stream(audio_driver *driver, const std::uint32_t rate, const std::uint8_t ch)
            : audio_input_stream(driver, rate ? rate : 8000, ch ? ch : 1) {
        }
        bool start() override {
            recording_.store(true, std::memory_order_release);
            return true;
        }
        bool stop() override {
            recording_.store(false, std::memory_order_release);
            return true;
        }
        bool is_recording() override {
            return recording_.load(std::memory_order_acquire);
        }
        bool current_frame_position(std::uint64_t *pos) override {
            if (!pos) return false;
            *pos = 0;
            return true;
        }

    private:
        std::atomic<bool> recording_{ false };
    };

    web_audio_driver::web_audio_driver(const std::uint32_t initial_master_volume,
        const player_type preferred_midi_backend)
        : audio_driver(initial_master_volume, preferred_midi_backend)
        , mixer_thread_(&web_audio_driver::mixer_loop, this) {
    }

    web_audio_driver::~web_audio_driver() {
        stop_.store(true, std::memory_order_release);
        if (mixer_thread_.joinable()) {
            mixer_thread_.join();
        }
    }

    std::unique_ptr<audio_output_stream> web_audio_driver::new_output_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, data_callback callback) {
        return std::make_unique<web_audio_output_stream>(this, sample_rate, channels, std::move(callback));
    }

    std::unique_ptr<audio_input_stream> web_audio_driver::new_input_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, data_callback /*callback*/) {
        return std::make_unique<web_audio_input_stream>(this, sample_rate, channels);
    }

    void web_audio_driver::register_stream(web_audio_output_stream *stream) {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        streams_.push_back(stream);
    }

    void web_audio_driver::unregister_stream(web_audio_output_stream *stream) {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        streams_.erase(std::remove(streams_.begin(), streams_.end(), stream), streams_.end());
    }

    std::size_t web_audio_driver::read_mixed_frames(float *interleaved_stereo, const std::size_t max_frames) {
        return ring_.read(interleaved_stereo, max_frames);
    }

    web_audio_stats web_audio_driver::get_stats() {
        web_audio_stats stats;
        stats.sample_rate = kOutputSampleRate;
        stats.queued_frames = static_cast<std::uint32_t>(ring_.available_read());
        stats.produced_frames = ring_.produced_frames();
        stats.consumed_frames = ring_.consumed_frames();
        stats.overrun_frames = ring_.overrun_frames();
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            for (auto *s : streams_) {
                if (s && s->is_playing()) {
                    ++stats.active_streams;
                }
            }
        }
        return stats;
    }

    void web_audio_driver::mixer_loop() {
        common::set_thread_name("WebAudioMixer");
        constexpr std::size_t kChunkFrames = 480; // 10ms at 48kHz
        std::vector<float> mix_buf(kChunkFrames * 2, 0.0f);
        auto next_tick = std::chrono::steady_clock::now();

        while (!stop_.load(std::memory_order_acquire)) {
            next_tick += std::chrono::milliseconds(10);
            const auto now = std::chrono::steady_clock::now();
            if (next_tick > now) {
                std::this_thread::sleep_until(next_tick);
            } else if (now - next_tick > std::chrono::milliseconds(50)) {
                next_tick = now;
            }
            if (stop_.load(std::memory_order_acquire)) {
                break;
            }

            std::fill(mix_buf.begin(), mix_buf.end(), 0.0f);
            bool any_active = false;
            const float master_gain = static_cast<float>(master_volume()) / 100.0f;

            {
                std::lock_guard<std::mutex> lock(streams_mutex_);
                for (auto *stream : streams_) {
                    if (stream && stream->mix_into(mix_buf.data(), kChunkFrames, kOutputSampleRate, master_gain)) {
                        any_active = true;
                    }
                }
            }

            if (any_active) {
                for (float &sample : mix_buf) {
                    sample = std::clamp(sample, -1.0f, 1.0f);
                }
                ring_.write(mix_buf.data(), kChunkFrames);
            }
        }
    }
}
