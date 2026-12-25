// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <drivers/graphics/context.h>
#include <emscripten/html5_webgl.h>
#include <string>

namespace eka2l1::drivers::graphics {
    class gl_context_web final : public gl_context {
        EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context_{ 0 };
        std::string target_;

    public:
        explicit gl_context_web(const drivers::window_system_info &system_info, const bool stereo, const bool core);
        ~gl_context_web() override;

        bool make_current() override;
        bool clear_current() override;
        void swap_buffers() override;
        void update(const std::uint32_t new_width, const std::uint32_t new_height) override;
        void set_swap_interval(const std::int32_t interval) override;
        bool is_headless() const override { return context_ <= 0; }
        std::unique_ptr<gl_context> create_shared_context() override { return nullptr; }
    };
}
