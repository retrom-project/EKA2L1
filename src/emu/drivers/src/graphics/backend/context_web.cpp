// SPDX-License-Identifier: GPL-3.0-or-later
#include "context_web.h"

#include <common/log.h>
#include <emscripten/html5.h>

namespace eka2l1::drivers::graphics {
    gl_context_web::gl_context_web(const drivers::window_system_info &system_info, const bool /*stereo*/, const bool /*core*/)
        : target_(system_info.render_surface ? static_cast<const char *>(system_info.render_surface) : "#canvas") {
        EmscriptenWebGLContextAttributes attrs;
        emscripten_webgl_init_context_attributes(&attrs);
        attrs.majorVersion = 2;
        attrs.minorVersion = 0;
        attrs.alpha = EM_FALSE;
        attrs.depth = EM_TRUE;
        attrs.stencil = EM_TRUE;
        attrs.antialias = EM_FALSE;
        attrs.premultipliedAlpha = EM_FALSE;
        attrs.preserveDrawingBuffer = EM_FALSE;
        attrs.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
        attrs.enableExtensionsByDefault = EM_TRUE;
        attrs.explicitSwapControl = EM_FALSE;
        attrs.renderViaOffscreenBackBuffer = EM_FALSE;

        context_ = emscripten_webgl_create_context(target_.c_str(), &attrs);
        if (context_ <= 0) {
            LOG_ERROR(DRIVER_GRAPHICS, "WebGL2 context creation failed for '{}' (error={})", target_, static_cast<int>(context_));
            return;
        }

        m_opengl_mode = mode::opengl_es;
        make_current();
        if (system_info.surface_width > 0 && system_info.surface_height > 0) {
            update(system_info.surface_width, system_info.surface_height);
        }
    }

    gl_context_web::~gl_context_web() {
        if (context_ > 0) {
            if (emscripten_webgl_get_current_context() == context_) {
                emscripten_webgl_make_context_current(0);
            }
            emscripten_webgl_destroy_context(context_);
            context_ = 0;
        }
    }

    bool gl_context_web::make_current() {
        return context_ > 0 && emscripten_webgl_make_context_current(context_) == EMSCRIPTEN_RESULT_SUCCESS;
    }

    bool gl_context_web::clear_current() {
        return emscripten_webgl_make_context_current(0) == EMSCRIPTEN_RESULT_SUCCESS;
    }

    void gl_context_web::swap_buffers() {
        // OffscreenCanvas automatically commits when the graphics worker returns
        // to the browser event loop after executing a display command.
    }

    void gl_context_web::update(const std::uint32_t new_width, const std::uint32_t new_height) {
        if (new_width == 0 || new_height == 0) {
            return;
        }
        if (m_backbuffer_width == new_width && m_backbuffer_height == new_height) {
            return;
        }
        m_backbuffer_width = new_width;
        m_backbuffer_height = new_height;
        emscripten_set_canvas_element_size(target_.c_str(), static_cast<int>(new_width), static_cast<int>(new_height));
    }

    void gl_context_web::set_swap_interval(const std::int32_t /*interval*/) {
    }
}
