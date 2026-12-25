// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <config/app_settings.h>
#include <config/config.h>
#include <drivers/audio/audio.h>
#include <drivers/audio/backend/web/audio_web.h>
#include <drivers/graphics/backend/ogl/graphics_ogl.h>
#include <drivers/graphics/graphics.h>
#include <drivers/input/common.h>
#include <kernel/common.h>
#include <services/window/window.h>
#include <system/epoc.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>

namespace eka2l1::web {
    enum class web_video_mode : int {
        original = 0,
        pixel = 1,
        smooth = 2,
        sharp_bilinear = 3,
        adaptive_sharpen = 4
    };

    enum class command_kind {
        install_rom,
        install_archive,
        boot_device,
        install_package,
        install_ngage_card,
        list_devices,
        list_apps,
        launch_app,
        stop_app,
        shutdown
    };

    struct queued_command {
        std::uint32_t id = 0;
        command_kind kind = command_kind::list_devices;
        std::string arg1;
        std::string arg2;
        std::uint32_t num1 = 0;
        std::uint32_t num2 = 0;
    };

    struct queued_input {
        bool is_touch = false;
        int code_or_id = 0;
        int state_or_action = 0;
        int x = 0;
        int y = 0;
    };

    struct frame_stats {
        static constexpr std::size_t kWindow = 64;
        std::mutex mutex;
        std::uint64_t total_frames = 0;
        double last_present_ms = 0.0;
        std::array<double, kWindow> intervals_ms{};
        std::size_t interval_count = 0;
        std::size_t interval_cursor = 0;
        std::array<double, 128> timestamps_ms{};
        std::size_t ts_head = 0;
        std::size_t ts_count = 0;
        int screen_width = 0;
        int screen_height = 0;
        int screen_rotation = 0;
        int ui_rotation = 0;
    };

    struct session {
        config::state conf;
        std::unique_ptr<config::app_settings> settings;
        std::mutex sys_mutex;
        std::unique_ptr<eka2l1::system> sys;
        window_server *winserv = nullptr;

        drivers::graphics_driver_ptr graphics;
        std::unique_ptr<drivers::audio_driver> audio;
        drivers::web_audio_driver *web_audio = nullptr;

        pthread_t graphics_thread{};
        bool graphics_started = false;
        std::mutex graphics_init_mutex;
        std::condition_variable graphics_init_cv;
        bool graphics_ready = false;
        std::exception_ptr graphics_error;

        std::thread os_thread;
        std::atomic<bool> stop{ false };
        std::atomic<bool> mounted{ false };
        std::atomic<bool> paused{ false };
        std::atomic<int> user_rotation{ 0 };
        std::atomic<int> video_mode{ static_cast<int>(web_video_mode::pixel) };
        std::atomic<int> target_surface_width{ 0 };
        std::atomic<int> target_surface_height{ 0 };
        std::atomic<bool> present_dirty{ false };
        std::atomic<std::uint64_t> loop_ticks{ 0 };
        std::atomic<std::uint64_t> presented_frames{ 0 };
        std::atomic<int> presented_width{ 0 };
        std::atomic<int> presented_height{ 0 };
        std::atomic<int> presented_surface_width{ 0 };
        std::atomic<int> presented_surface_height{ 0 };
        std::atomic<float> presented_display_scale{ 1.0f };
        std::atomic<bool> presented_has_egl{ false };
        std::atomic<bool> presented_is_dsa{ false };
        bool last_frame_was_dsa = false;
        std::atomic<std::uint64_t> guest_instructions{ 0 };
        std::atomic<std::uint64_t> guest_active_us{ 0 };
        std::atomic<std::uint64_t> present_wait_us{ 0 };
        std::atomic<std::uint64_t> present_submit_us{ 0 };
        std::atomic<std::uint64_t> launch_generation{ 0 };
        kernel::uid running_thread_id = 0;
        std::uint32_t running_app_uid = 0;
        bool needs_reboot_before_launch = false;

        std::mutex present_mutex;
        int present_status[2] = { 0, 0 };
        int present_slot = 0;
        vec2 last_surface_size{ 0, 0 };

        std::mutex cmd_mutex;
        std::condition_variable cmd_cv;
        std::deque<queued_command> cmd_queue;
        std::atomic<bool> has_pending_cmd{ false };

        std::mutex input_mutex;
        std::deque<queued_input> input_queue;
        std::atomic<bool> has_pending_input{ false };

        std::mutex info_mutex;
        std::string gl_renderer;
        std::string gl_version;
        std::string active_cpu_backend = "ekalynx";
        std::string active_firmware_code;
        std::string active_device_model;
        bool device_is_touch = false;

        frame_stats stats;
    };

    void emit_event(const char *type, const std::string &payload_json);
    void emit_command_result(std::uint32_t id, bool ok, const std::string &payload_json);
    void emit_log(const char *level, const std::string &message);
    void process_dialog_replies();
    void wake_os_worker();
    std::string json_escape(const std::string &s);
}
