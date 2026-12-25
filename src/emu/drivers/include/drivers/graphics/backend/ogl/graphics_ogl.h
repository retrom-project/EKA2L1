/*
 * Copyright (c) 2018 EKA2L1 Team.
 * 
 * This file is part of EKA2L1 project 
 * (see bentokun.github.com/EKA2L1).
 * 
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <drivers/graphics/backend/graphics_driver_shared.h>
#include <drivers/graphics/backend/ogl/shader_ogl.h>
#include <drivers/graphics/backend/ogl/texture_ogl.h>
#include <drivers/graphics/backend/ogl/input_desc_ogl.h>
#include <drivers/graphics/context.h>

#include <common/queue.h>
#include <common/region.h>
#include <common/platform.h>
#if EKA2L1_PLATFORM(IOS)
#include <drivers/graphics/backend/ogl/ios_gl_loader.h>
#elif EKA2L1_PLATFORM(WEB)
#include <drivers/graphics/backend/ogl/web_gl_loader.h>
#include <emscripten/proxying.h>
#include <pthread.h>
#else
#include <glad/glad.h>
#endif

#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>

namespace eka2l1::drivers {
    struct ogl_state {
        GLint last_program;
        GLint last_texture;
        GLint last_active_texture;
        GLint last_array_buffer;
        GLint last_element_array_buffer;
        GLint last_vertex_array;
        GLint last_blend_src_rgb;
        GLint last_blend_src_alpha;
        GLint last_blend_dst_rgb;
        GLint last_blend_dst_alpha;
        GLint last_blend_equation_rgb;
        GLint last_blend_equation_alpha;
        GLint last_viewport[4];
        GLint last_scissor[4];
        GLboolean last_enable_blend;
        GLboolean last_enable_cull_face;
        GLboolean last_enable_depth_test;
        GLboolean last_enable_scissor_test;
    };

    enum ogl_driver_feature {
        OGL_FEATURE_SUPPORT_ETC2 = 1 << 0,
        OGL_FEATURE_SUPPORT_PVRTC = 1 << 1,
        OGL_FEATURE_SUPPORT_ANISOTROPHY = 1 << 2,
        OGL_FEATURE_COMPABILITY_ES31 = 1 << 3,
        OGL_FEATURE_SUPPORT_GLSL_ES_100 = 1 << 4,
        OGL_MAX_FEATURE = 2
    };

    class ogl_graphics_driver : public shared_graphics_driver {
        eka2l1::request_queue<command_list> list_queue;

        struct cached_upscale_program {
            std::unique_ptr<ogl_shader_program> program;
            GLint color_loc = -1;
            GLint proj_loc = -1;
            GLint model_loc = -1;
            GLint texel_delta_loc = -1;
            GLint pixel_delta_loc = -1;
#if EKA2L1_PLATFORM(WEB)
            GLint tex_swizzle_loc = -1;
#endif
            GLint in_position_loc = -1;
            GLint in_texcoord_loc = -1;
        };

        std::unique_ptr<ogl_shader_program> sprite_program;
        std::unique_ptr<ogl_shader_program> brush_program;
        std::unique_ptr<ogl_shader_program> mask_program;
        std::unique_ptr<ogl_shader_program> pen_program;
        std::unordered_map<std::string, cached_upscale_program> upscale_program_cache_;
        ogl_shader_program *upscale_program = nullptr;

        GLuint sprite_vao;
        GLuint sprite_vbo;
        GLuint sprite_ibo;

        GLuint brush_vao;
        GLuint brush_vbo;
        GLuint pen_vao;
        GLuint pen_vbo;
        GLuint pen_ibo;

        GLint color_loc;
        GLint proj_loc;
        GLint model_loc;
        GLint flip_loc;
#if EKA2L1_PLATFORM(WEB)
        GLint tex_swizzle_loc{ -1 };
        GLint upscaled_tex_swizzle_loc{ -1 };
        GLint mask_tex_swizzle_loc{ -1 };
        GLint mask_mask_swizzle_loc{ -1 };
#endif

        GLint color_upscaled_loc;
        GLint proj_upscaled_loc;
        GLint model_upscaled_loc;
        GLint flip_upscaled_loc;
        GLint texel_delta_upscaled_loc_;
        GLint pixel_delta_upscaled_loc_;

        GLint color_loc_brush;
        GLint proj_loc_brush;
        GLint model_loc_brush;

        GLint color_loc_mask;
        GLint proj_loc_mask;
        GLint model_loc_mask;
        GLint invert_loc_mask;
        GLint source_loc_mask;
        GLint mask_loc_mask;
        GLint flip_loc_mask;
        GLint flat_blend_loc_mask;

        GLint in_position_loc;
        GLint in_texcoord_loc;

        GLint in_position_loc_mask;
        GLint in_texcoord_loc_mask;

        GLint in_position_loc_upscale;
        GLint in_texcoord_loc_upscale;

        GLint color_loc_pen;
        GLint proj_loc_pen;
        GLint model_loc_pen;
        GLint point_size_loc_pen;
        GLint pattern_bytes_loc_pen;
        GLint viewport_loc_pen;

        ogl_state backup;
        std::atomic_bool should_stop;
        std::atomic_bool surface_update_needed;

        input_descriptors_ogl *active_input_descriptors_;

        GLuint vbo_slots_[GL_BACKEND_MAX_VBO_SLOTS];
        GLuint index_buffer_current_;

        void *new_surface;
        std::mutex surface_size_mutex_;
        eka2l1::vec2 new_surface_size_{ -1, -1 };

        bool is_gles;
        const bool force_bgra_conversion_;
        bool support_line_width_;

        std::uint32_t max_texture_size_ = 2048;

        float point_size;
        pen_style line_style;

        std::uint32_t feature_flags_;
        std::unique_ptr<graphics::gl_context> context_;
        mutable std::mutex upscale_shader_mutex_;
        std::string pending_upscale_shader_;
        std::string active_upscale_shader_;
        std::string compiled_upscale_shader_;

        float anisotrophy_max_;
        float point_size_range_[2] = { 1.0f, 1.0f };
#if EKA2L1_PLATFORM(WEB)
        em_proxying_queue *web_proxy_queue_{ nullptr };
        pthread_t web_worker_thread_{};
        std::atomic_bool web_worker_ready_{ false };
        std::atomic_bool web_pump_pending_{ false };
        std::atomic_bool web_timeout_pending_{ false };
        std::atomic_bool web_gl_released_{ false };
        std::atomic<std::uint64_t> web_gfx_busy_us_{ 0 };
        std::string web_gl_renderer_;
        std::string web_gl_version_;

        void release_gl_resources();
        void web_schedule_pump();
        void web_pump_commands();
        void web_finish_worker();
        static void web_proxy_callback(void *arg);
        static void web_timeout_callback(void *arg);
#endif

        void do_init();
        void prepare_draw_lines_shared();

        void draw_rectangle(const eka2l1::rect &brush_rect);

        void clear(command &cmd);
        void draw_bitmap(command &cmd);
        void draw_rectangle(command &cmd);
        void clip_rect(command &cmd);
        void clip_region(command &cmd);
        void draw_indexed(command &cmd);
        void draw_array(command &cmd);
        void set_viewport(command &cmd);
        void set_feature(command &cmd);
        void blend_formula(command &cmd);
        void set_stencil_action(command &cmd);
        void set_stencil_pass_condition(command &cmd);
        void set_stencil_mask(command &cmd);
        void set_depth_mask(command &cmd);
        void display(command &cmd);
        void set_point_size(command &cmd);
        void set_pen_style(command &cmd);
        void draw_line(command &cmd);
        void draw_polygon(command &cmd);
        void set_cull_face(command &cmd);
        void set_front_face_rule(command &cmd);
        void set_color_mask(command &cmd);
        void set_depth_func(command &cmd);
        void set_uniform(command &cmd);
        void set_texture_for_shader(command &cmd);
        void bind_vertex_buffers(command &cmd);
        void bind_index_buffer(command &cmd);
        void bind_input_descriptors(command &cmd);
        void set_line_width(command &cmd);
        void set_depth_bias(command &cmd);
        void set_depth_range(command &cmd);
        void set_texture_anisotrophy(command &cmd);
        void bind_framebuffer(command &cmd);
        void set_blend_colour(command &cmd);
        void read_framebuffer(command &cmd);
        void copy_framebuffer_to_texture(command &cmd);

        void save_gl_state();
        void load_gl_state();

        void apply_upscale_program(const std::string &name, const cached_upscale_program &entry);
        void commit_upscale_shader_change();

    public:
        explicit ogl_graphics_driver(const window_system_info &info);
        ~ogl_graphics_driver() override;

        void set_viewport(const eka2l1::rect &viewport) override;
        void submit_command_list(command_list &cmd_list) override;

        void run() override;
        void abort() override;
        void dispatch(command &cmd) override;
        void bind_swapchain_framebuf() override;
        void update_surface(void *new_surface) override;
        void update_surface_size(const eka2l1::vec2 &size) override;
        void wait_for(int *status) override;
        void set_upscale_shader(const std::string &name) override;
        std::string get_active_upscale_shader() const override;

        bool support_extension(const graphics_driver_extension ext) override;
        bool query_extension_value(const graphics_driver_extension_query query, void *data_ptr) override;

        bool is_stricted() const override {
            return is_gles;
        }

        bool convert_bgra_uploads() const {
#if EKA2L1_PLATFORM(WEB)
            return true;
#else
            return is_gles && force_bgra_conversion_;
#endif
        }
#if EKA2L1_PLATFORM(WEB)
        const std::string &web_gl_renderer() const {
            return web_gl_renderer_;
        }
        const std::string &web_gl_version() const {
            return web_gl_version_;
        }
        std::uint64_t web_gfx_busy_us() const {
            return web_gfx_busy_us_.load(std::memory_order_relaxed);
        }
#endif

        std::uint32_t max_texture_size() const override {
            return max_texture_size_;
        }

        bool get_supported_feature(const std::uint32_t feature_mask) const {
            return feature_flags_ & feature_mask;
        }

        bool aborted() const override {
            return should_stop.load();
        }
    };
}
