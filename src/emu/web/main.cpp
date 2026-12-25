// SPDX-License-Identifier: GPL-3.0-or-later
#include <dispatch/dispatcher.h>
#include "session.h"

#include <common/algorithm.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/path_types.h>
#include <common/thread.h>
#include <common/virtualmem_web.h>
#include <cpu/arm_factory.h>
#include <cpu/arm_interface.h>
#include <cpu/ekalynx.h>
#include <drivers/itc.h>
#include <kernel/kernel.h>
#include <kernel/process.h>
#include <kernel/thread.h>
#include <kernel/timing.h>
#include <loader/rom.h>
#include <package/manager.h>
#include <services/applist/applist.h>
#include <services/window/common.h>
#include <services/window/screen.h>
#include <services/window/window.h>
#include <system/devices.h>
#include <system/installation/archive.h>
#include <system/installation/rpkg.h>
#include <utils/apacmd.h>
#include <utils/panic.h>
#include <vfs/vfs.h>

#include <emscripten.h>
#include <emscripten/threading.h>
#include <fcntl.h>
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <tuple>
#include <vector>

namespace eka2l1::web {
    namespace {
        std::unique_ptr<session> g_session;
        std::mutex g_lifecycle_mutex;
        std::atomic<std::uint32_t> g_next_cmd_id{ 1 };

        // Scratch storage returned to JS callers on the main thread.
        std::string g_stats_json_cache;
        std::string g_trace_json_cache;

        window_server *get_window_server(kernel_system *kern) {
            if (!kern) {
                return nullptr;
            }
            return reinterpret_cast<window_server *>(
                kern->get_by_name<service::server>(
                    get_winserv_name_by_epocver(kern->get_epoc_version())));
        }

        applist_server *get_applist_server(kernel_system *kern) {
            if (!kern) {
                return nullptr;
            }
            return reinterpret_cast<applist_server *>(
                kern->get_by_name<service::server>(
                    get_app_list_server_name_by_epocver(kern->get_epoc_version())));
        }

        void remove_inbox_file_if_staged(const std::string &path) {
            if (path.rfind("/inbox/", 0) == 0) {
                ::unlink(path.c_str());
            }
        }

        void break_core_idling(session &st) {
            std::lock_guard<std::mutex> slock(st.sys_mutex);
            if (st.sys) {
                if (auto *kern = st.sys->get_kernel_system()) {
                    if (auto *cpu = kern->get_cpu()) {
                        cpu->stop();
                    }
                    kern->stop_cores_idling();
                }
            }
        }

        arm_emulator_type parse_cpu_backend(const std::string &name) {
            if (name == "dyncom") {
                return arm_emulator_type::dyncom;
            }
            return arm_emulator_type::ekalynx;
        }

        const char *cpu_backend_name(const arm_emulator_type type) {
            switch (type) {
            case arm_emulator_type::dyncom:
                return "dyncom";
            case arm_emulator_type::ekalynx:
                return "ekalynx";
            default:
                return "unknown";
            }
        }

        void install_required_rom_patches(session &st) {
            if (!st.sys) {
                return;
            }
            auto *io = st.sys->get_io_system();
            const host_path patch_dir = runtime_resource_path(host_path{ "patch" });
            const std::vector<std::tuple<guest_path, host_path, epocver>> patches = {
                { guest_path(u"Z:\\sys\\bin\\goommonitor.dll"), host_path("goommonitor_general.dll"), epocver::epoc94 },
                { guest_path(u"Z:\\sys\\bin\\avkonfep.dll"), host_path("avkonfep_general.dll"), epocver::epoc93fp1 }
            };
            for (const auto &entry : patches) {
                if (st.sys->get_symbian_version_use() < std::get<2>(entry)) {
                    continue;
                }
                auto dest_opt = io->get_raw_path(std::get<0>(entry));
                if (!dest_opt.has_value()) {
                    continue;
                }
                const host_path source = add_path(patch_dir, std::get<1>(entry));
                const host_path dest(dest_opt.value());
                if (!common::exists(source)) {
                    continue;
                }
                const host_path backup(dest + ".bak");
                if (common::exists(dest) && !common::exists(backup)) {
                    common::move_file(dest, backup);
                }
                common::copy_file(source, dest, true);
            }
        }

        web_video_mode sanitize_video_mode(const int raw) {
            if (raw < static_cast<int>(web_video_mode::original)
                || raw > static_cast<int>(web_video_mode::adaptive_sharpen)) {
                return web_video_mode::pixel;
            }
            return static_cast<web_video_mode>(raw);
        }

        const char *video_mode_name(const web_video_mode mode) {
            switch (mode) {
            case web_video_mode::original:
                return "original";
            case web_video_mode::pixel:
                return "pixel";
            case web_video_mode::smooth:
                return "smooth";
            case web_video_mode::sharp_bilinear:
                return "sharp-bilinear";
            case web_video_mode::adaptive_sharpen:
                return "adaptive-sharpen";
            default:
                return "pixel";
            }
        }

        vec2 compute_output_surface_size(
            const vec2 logical_size, const int req_w, const int req_h, const int max_edge) {
            if (logical_size.x <= 0 || logical_size.y <= 0 || req_w <= 0 || req_h <= 0) {
                return logical_size;
            }
            const int safe_max = std::max({ max_edge, logical_size.x, logical_size.y });
            const int clamped_w = std::min(req_w, safe_max);
            const int clamped_h = std::min(req_h, safe_max);
            const double scale_x = static_cast<double>(clamped_w) / static_cast<double>(logical_size.x);
            const double scale_y = static_cast<double>(clamped_h) / static_cast<double>(logical_size.y);
            const double max_scale = std::min(
                static_cast<double>(safe_max) / static_cast<double>(logical_size.x),
                static_cast<double>(safe_max) / static_cast<double>(logical_size.y));
            const double scale = std::clamp(std::min(scale_x, scale_y), 1.0, std::max(1.0, max_scale));
            return {
                std::max(logical_size.x, static_cast<int>(std::lround(logical_size.x * scale))),
                std::max(logical_size.y, static_cast<int>(std::lround(logical_size.y * scale)))
            };
        }

        void record_frame_presented(session &st, const int width, const int height, const int rotation,
            const int ui_rot, const bool count_frame) {
            const double now_ms = emscripten_get_now();
            bool notify_first = false;
            bool notify_resize = false;
            {
                std::lock_guard<std::mutex> lock(st.stats.mutex);
                if (st.stats.screen_width != width || st.stats.screen_height != height || st.stats.screen_rotation != rotation) {
                    st.stats.screen_width = width;
                    st.stats.screen_height = height;
                    st.stats.screen_rotation = rotation;
                    st.stats.ui_rotation = ui_rot;
                    notify_resize = true;
                }
                st.presented_width.store(width, std::memory_order_relaxed);
                st.presented_height.store(height, std::memory_order_relaxed);
                if (count_frame) {
                    if (st.stats.total_frames == 0) {
                        notify_first = true;
                    }
                    if (st.stats.last_present_ms > 0.0 && !st.paused.load(std::memory_order_relaxed)) {
                        const double dt = now_ms - st.stats.last_present_ms;
                        if (dt > 0.0 && dt < 5000.0) {
                            st.stats.intervals_ms[st.stats.interval_cursor] = dt;
                            st.stats.interval_cursor = (st.stats.interval_cursor + 1) % frame_stats::kWindow;
                            if (st.stats.interval_count < frame_stats::kWindow) {
                                ++st.stats.interval_count;
                            }
                        }
                    }
                    st.stats.last_present_ms = now_ms;
                    ++st.stats.total_frames;
                    st.presented_frames.store(st.stats.total_frames, std::memory_order_relaxed);

                    st.stats.timestamps_ms[st.stats.ts_head] = now_ms;
                    st.stats.ts_head = (st.stats.ts_head + 1) % st.stats.timestamps_ms.size();
                    if (st.stats.ts_count < st.stats.timestamps_ms.size()) {
                        ++st.stats.ts_count;
                    }
                }
            }
            if (notify_resize) {
                emit_event("screen-mode",
                    "{\"width\":" + std::to_string(width)
                        + ",\"height\":" + std::to_string(height)
                        + ",\"rotation\":" + std::to_string(rotation) + "}");
            }
            if (notify_first) {
                emit_event("first-frame",
                    "{\"width\":" + std::to_string(width)
                        + ",\"height\":" + std::to_string(height) + "}");
            }
        }

        void submit_screen_frame(
            session &st, epoc::screen *scr, const bool is_dsa = false, const bool from_pause_refresh = false,
            const bool from_screen_callback = false) {
            if (!scr || !scr->screen_texture || !st.graphics || st.stop.load(std::memory_order_acquire)) {
                return;
            }

            // Maintain the global lock order (kern->lock() -> scr->screen_mutex -> st.present_mutex)
            // when invoked outside window_server redraw/DSA callbacks so immediate internal redraws
            // never race FreeType or window state.
            kernel_system *kern = (!from_screen_callback && st.sys) ? st.sys->get_kernel_system() : nullptr;
            struct scoped_kern_lock {
                kernel_system *k = nullptr;
                explicit scoped_kern_lock(kernel_system *ks) : k(ks) {
                    if (k) {
                        k->lock();
                    }
                }
                ~scoped_kern_lock() {
                    if (k) {
                        k->unlock();
                    }
                }
            } kern_guard(kern);
            std::unique_lock<std::mutex> scr_guard;
            if (!from_screen_callback) {
                scr_guard = std::unique_lock<std::mutex>(scr->screen_mutex);
            }

            std::lock_guard<std::mutex> lock(st.present_mutex);
            const double t_submit0 = emscripten_get_now();
            const int slot = st.present_slot;
            const double t_wait0 = emscripten_get_now();
            st.graphics->wait_for(&st.present_status[slot]);
            const double t_wait1 = emscripten_get_now();
            if (t_wait1 > t_wait0) {
                st.present_wait_us.fetch_add(static_cast<std::uint64_t>((t_wait1 - t_wait0) * 1000.0), std::memory_order_relaxed);
            }
            if (st.stop.load(std::memory_order_acquire)) {
                return;
            }

            const auto &mode = scr->current_mode();
            const vec2 mode_size = mode.size;
            if (mode_size.x <= 0 || mode_size.y <= 0) {
                return;
            }

            const int rotation = (scr->ui_rotation + st.user_rotation.load(std::memory_order_relaxed)) % 360;
            vec2 logical_size = mode_size;
            if (rotation % 180 != 0) {
                std::swap(logical_size.x, logical_size.y);
            }

            const int req_w = st.target_surface_width.load(std::memory_order_relaxed);
            const int req_h = st.target_surface_height.load(std::memory_order_relaxed);
            const int max_edge = std::min<int>(4096, static_cast<int>(st.graphics->max_texture_size()));
            const vec2 output_size = compute_output_surface_size(logical_size, req_w, req_h, max_edge);

            const float surface_scale = std::max(1.0f, std::min(
                static_cast<float>(output_size.x) / static_cast<float>(logical_size.x),
                static_cast<float>(output_size.y) / static_cast<float>(logical_size.y)));

            bool has_egl = false;
            if (st.sys) {
                if (auto *dp = st.sys->get_dispatcher()) {
                    has_egl = dp->get_egl_controller().has_window_surface_for_screen(scr);
                }
            }
            if (!from_pause_refresh) {
                st.last_frame_was_dsa = is_dsa;
            }
            const bool dsa_screen = (is_dsa || st.last_frame_was_dsa
                || (scr->active_dsa_count_ > 0) || scr->direct_framebuffer_mapped) && !has_egl;

            const web_video_mode vmode = sanitize_video_mode(st.video_mode.load(std::memory_order_relaxed));
            const char *desired_shader = "Default";
            bool allow_internal_scale = !dsa_screen;
            bool nearest_internal = true;

            switch (vmode) {
            case web_video_mode::original:
                desired_shader = "Default";
                allow_internal_scale = !dsa_screen;
                nearest_internal = false;
                break;
            case web_video_mode::pixel:
                desired_shader = "Default";
                allow_internal_scale = !dsa_screen;
                nearest_internal = true;
                break;
            case web_video_mode::smooth:
                desired_shader = "retrom_5xbr_lv2";
                allow_internal_scale = has_egl;
                nearest_internal = false;
                break;
            case web_video_mode::sharp_bilinear:
                desired_shader = "retrom_sharp_bilinear";
                allow_internal_scale = !dsa_screen;
                nearest_internal = true;
                break;
            case web_video_mode::adaptive_sharpen:
                desired_shader = "retrom_adaptive_sharpen";
                allow_internal_scale = !dsa_screen;
                nearest_internal = false;
                break;
            }
            const float prev_scale = scr->display_scale_factor;
            const bool prev_nearest = st.conf.nearest_neighbor_filtering;
            st.conf.nearest_neighbor_filtering = nearest_internal;

            if (allow_internal_scale) {
                // Prevent a stale DSA upscale-lock latch from blocking native high-res vector/EGL scaling.
                scr->flags_ &= ~epoc::screen::FLAG_SCREEN_UPSCALE_FACTOR_LOCK;
            }

            const float desired_internal_scale = allow_internal_scale ? surface_scale : 1.0f;
            scr->set_native_scale_factor(st.graphics.get(), desired_internal_scale, desired_internal_scale);
            scr->absolute_pos = { 0, 0 };

            const bool internal_visual_changed =
                (std::fabs(scr->display_scale_factor - prev_scale) > 1e-4f)
                || (nearest_internal != prev_nearest);
            if (internal_visual_changed && !dsa_screen && scr->screen_texture) {
                // Re-render Symbian vector UI / FreeType fonts / surfaces immediately at the new
                // internal scale and bitmap filter so paused Settings changes and static menus are crisp.
                scr->flags_ |= epoc::screen::FLAG_SERVER_REDRAW_PENDING;
                drivers::graphics_command_builder redraw_builder;
                scr->redraw(redraw_builder, true);
                auto redraw_cmds = redraw_builder.retrieve_command_list();
                st.graphics->submit_command_list(redraw_cmds);
            }

            if (output_size != st.last_surface_size) {
                // Drain the other double-buffer slot before updating surface
                // dimensions so the graphics worker is idle when reading new_surface_size_.
                st.graphics->wait_for(&st.present_status[slot ^ 1]);
                if (st.stop.load(std::memory_order_acquire)) {
                    return;
                }
                st.graphics->update_surface_size(output_size);
                st.last_surface_size = output_size;
            }

            if (st.graphics->get_active_upscale_shader() != desired_shader) {
                st.graphics->set_upscale_shader(desired_shader);
            }

            drivers::graphics_command_builder builder;
            builder.set_swapchain_size(output_size);
            builder.backup_state();
            builder.bind_bitmap(0);
            builder.set_feature(drivers::graphics_feature::cull, false);
            builder.set_feature(drivers::graphics_feature::depth_test, false);
            builder.set_feature(drivers::graphics_feature::blend, false);
            builder.set_feature(drivers::graphics_feature::clipping, false);
            builder.set_feature(drivers::graphics_feature::stencil_test, false);

            rect viewport;
            viewport.top = { 0, 0 };
            viewport.size = output_size;
            builder.set_viewport(viewport);
            builder.clear({ 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f }, drivers::draw_buffer_bit_color_buffer);

            rect src;
            src.top = { 0, 0 };
            src.size = mode_size * scr->display_scale_factor;
            src.size.x = std::max(1, src.size.x);
            src.size.y = std::max(1, src.size.y);

            rect dest;
            dest.top = { 0, 0 };
            dest.size = output_size;

            drivers::advance_draw_pos_around_origin(dest, rotation);
            if (rotation % 180 != 0) {
                std::swap(dest.size.x, dest.size.y);
            }

            const float present_scale = std::min(
                static_cast<float>(dest.size.x) / static_cast<float>(src.size.x),
                static_cast<float>(dest.size.y) / static_cast<float>(src.size.y));

            drivers::filter_option present_filter = drivers::filter_option::linear;
            switch (vmode) {
            case web_video_mode::pixel:
                present_filter = drivers::filter_option::nearest;
                break;
            case web_video_mode::smooth:
                present_filter = (present_scale >= 1.6f)
                    ? drivers::filter_option::nearest
                    : drivers::filter_option::linear;
                break;
            case web_video_mode::original:
            case web_video_mode::sharp_bilinear:
            case web_video_mode::adaptive_sharpen:
                present_filter = drivers::filter_option::linear;
                break;
            }

            builder.set_texture_addressing_mode(
                scr->screen_texture, drivers::addressing_direction::s, drivers::addressing_option::clamp_to_edge);
            builder.set_texture_addressing_mode(
                scr->screen_texture, drivers::addressing_direction::t, drivers::addressing_option::clamp_to_edge);
            builder.set_texture_filter(scr->screen_texture, true, present_filter);
            builder.set_texture_filter(scr->screen_texture, false, present_filter);
            builder.draw_bitmap(scr->screen_texture, 0, dest, src, vec2(0, 0), static_cast<float>(rotation),
                drivers::bitmap_draw_flag_use_upscale_shader);
            builder.load_backup_state();

            st.present_status[slot] = -100;
            builder.present(&st.present_status[slot]);
            auto commands = builder.retrieve_command_list();
            st.graphics->submit_command_list(commands);
            st.present_slot ^= 1;

            st.presented_surface_width.store(output_size.x, std::memory_order_relaxed);
            st.presented_surface_height.store(output_size.y, std::memory_order_relaxed);
            st.presented_display_scale.store(scr->display_scale_factor, std::memory_order_relaxed);
            st.presented_has_egl.store(has_egl, std::memory_order_relaxed);
            st.presented_is_dsa.store(dsa_screen, std::memory_order_relaxed);

            const double t_submit1 = emscripten_get_now();
            if (t_submit1 > t_submit0) {
                st.present_submit_us.fetch_add(static_cast<std::uint64_t>((t_submit1 - t_submit0) * 1000.0), std::memory_order_relaxed);
            }
            record_frame_presented(st, logical_size.x, logical_size.y, rotation, scr->ui_rotation, !from_pause_refresh);
        }

        void spawn_graphics_worker(session &st) {
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            emscripten_pthread_attr_settransferredcanvases(&attr, "#canvas");

            const int rc = pthread_create(&st.graphics_thread, &attr, [](void *arg) -> void * {
                auto &s = *static_cast<session *>(arg);
                common::set_thread_name("WebGraphics");
                try {
                    drivers::window_system_info info{};
                    info.type = drivers::window_system_type::headless;
                    info.render_surface = const_cast<char *>("#canvas");
                    info.surface_width = 240;
                    info.surface_height = 320;
                    auto gfx = drivers::create_graphics_driver(drivers::graphic_api::opengl, info);
                    if (!gfx) {
                        throw std::runtime_error("WebGL2 graphics driver creation returned null");
                    }
                    auto *ogl = dynamic_cast<drivers::ogl_graphics_driver *>(gfx.get());
                    if (ogl) {
                        std::lock_guard<std::mutex> ilock(s.info_mutex);
                        s.gl_renderer = ogl->web_gl_renderer();
                        s.gl_version = ogl->web_gl_version();
                    }
                    gfx->set_display_hook([]() {});
                    {
                        std::lock_guard<std::mutex> lock(s.graphics_init_mutex);
                        s.graphics = std::move(gfx);
                        s.graphics_ready = true;
                    }
                    s.graphics_init_cv.notify_all();
                    s.graphics->run();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(s.graphics_init_mutex);
                    s.graphics_error = std::current_exception();
                    s.graphics_ready = true;
                    s.graphics_init_cv.notify_all();
                }
                return nullptr;
            }, &st);
            pthread_attr_destroy(&attr);
            if (rc != 0) {
                throw std::runtime_error("Failed to spawn Web graphics pthread");
            }
            st.graphics_started = true;
        }

        void ensure_base_system(session &st, const arm_emulator_type cpu_type) {
            st.mounted.store(false, std::memory_order_release);
            st.winserv = nullptr;
            st.running_thread_id = 0;
            st.running_app_uid = 0;
            st.needs_reboot_before_launch = false;
            st.last_frame_was_dsa = false;
            st.last_surface_size = { 0, 0 };
            st.present_status[0] = 0;
            st.present_status[1] = 0;
            st.present_slot = 0;

            {
                std::unique_ptr<eka2l1::system> old_sys;
                {
                    std::lock_guard<std::mutex> slock(st.sys_mutex);
                    old_sys = std::move(st.sys);
                }
                old_sys.reset();
            }

            st.conf.storage = host_path("/data");
            st.conf.cpu_backend = cpu_backend_name(cpu_type);
            st.conf.cpu_load_save = true;
            st.conf.enable_upnp = false;

            system_create_components comp;
            comp.conf_ = &st.conf;
            comp.settings_ = st.settings.get();
            comp.graphics_ = st.graphics.get();
            comp.audio_ = st.audio.get();
            comp.cache_root_ = host_path("/cache");

            auto new_sys = std::make_unique<eka2l1::system>(comp);
            new_sys->set_cpu_executor_type(cpu_type);
            new_sys->startup();
            {
                std::lock_guard<std::mutex> slock(st.sys_mutex);
                st.sys = std::move(new_sys);
            }

            {
                std::lock_guard<std::mutex> ilock(st.info_mutex);
                st.active_cpu_backend = cpu_backend_name(cpu_type);
            }
        }

        std::string serialize_devices_json(session &st) {
            if (!st.sys) {
                return "{\"devices\":[]}";
            }
            auto *dvc = st.sys->get_device_manager();
            if (!dvc) {
                return "{\"devices\":[]}";
            }
            std::lock_guard<std::mutex> lock(dvc->lock);
            const auto &devices = dvc->get_devices();
            std::ostringstream out;
            out << "{\"currentIndex\":" << dvc->get_current_index() << ",\"devices\":[";
            for (std::size_t i = 0; i < devices.size(); ++i) {
                if (i > 0) out << ",";
                const auto &d = devices[i];
                out << "{\"index\":" << i
                    << ",\"firmwareCode\":" << json_escape(d.firmware_code)
                    << ",\"model\":" << json_escape(d.model)
                    << ",\"manufacturer\":" << json_escape(d.manufacturer)
                    << ",\"epocVer\":" << static_cast<int>(d.ver)
                    << ",\"defaultLanguage\":" << d.default_language_code
                    << "}";
            }
            out << "]}";
            return out.str();
        }

        std::string serialize_apps_json(session &st) {
            if (!st.sys || !st.mounted.load(std::memory_order_acquire)) {
                return "{\"apps\":[]}";
            }
            auto *applist = get_applist_server(st.sys->get_kernel_system());
            if (!applist) {
                return "{\"apps\":[]}";
            }
            applist->rescan_registries(st.sys->get_io_system());
            auto &regs = applist->get_registerations();
            std::ostringstream out;
            out << "{\"apps\":[";
            bool first = true;
            for (auto &reg : regs) {
                if (reg.mandatory_info.uid == 0) {
                    continue;
                }
                if (!first) out << ",";
                first = false;
                const char drive_letter = static_cast<char>('A' + static_cast<int>(reg.land_drive));
                std::string name = common::ucs2_to_utf8(reg.mandatory_info.long_caption.to_std_string(nullptr));
                if (name.empty()) {
                    name = common::ucs2_to_utf8(reg.mandatory_info.short_caption.to_std_string(nullptr));
                }
                const std::string app_path = common::ucs2_to_utf8(reg.mandatory_info.app_path.to_std_string(nullptr));
                out << "{\"uid\":" << reg.mandatory_info.uid
                    << ",\"uidHex\":\"0x" << std::hex << reg.mandatory_info.uid << std::dec << "\""
                    << ",\"name\":" << json_escape(name)
                    << ",\"drive\":\"" << drive_letter << "\""
                    << ",\"path\":" << json_escape(app_path)
                    << ",\"hidden\":" << (reg.caps.is_hidden ? "true" : "false")
                    << "}";
            }
            out << "]}";
            return out.str();
        }

        bool boot_device_internal(session &st, const std::uint32_t index, const std::string &cpu_name, std::string &err_out) {
            const arm_emulator_type cpu_type = parse_cpu_backend(cpu_name.empty() ? st.conf.cpu_backend : cpu_name);
            ensure_base_system(st, cpu_type);

            auto *dvc = st.sys->get_device_manager();
            if (!dvc || index >= dvc->total()) {
                err_out = "Device index out of range (" + std::to_string(index) + "/"
                    + std::to_string(dvc ? dvc->total() : 0) + ")";
                return false;
            }
            if (!st.sys->set_device(static_cast<std::uint8_t>(index))) {
                err_out = "set_device failed for index " + std::to_string(index);
                return false;
            }
            st.conf.device = static_cast<int>(index);

            std::string firmware_code;
            std::string model;
            {
                std::lock_guard<std::mutex> lock(dvc->lock);
                const auto &device = dvc->get_devices()[index];
                firmware_code = device.firmware_code;
                model = device.model;
                const auto &langs = device.languages;
                if (std::find(langs.begin(), langs.end(), st.conf.language) == langs.end()) {
                    st.conf.language = device.default_language_code;
                }
            }

            st.sys->mount_device_drives();
            st.sys->mount(drive_z, drive_media::rom, host_path("/data/drives/z/"),
                io_attrib_internal | io_attrib_write_protected);

            if (st.graphics) {
                st.sys->set_graphics_driver(st.graphics.get());
            }
            if (st.audio) {
                st.sys->set_audio_driver(st.audio.get());
            }

            st.sys->initialize_user_parties();
            install_required_rom_patches(st);
            st.sys->get_packages()->load_registries();
            st.sys->get_packages()->migrate_legacy_registries();

            st.winserv = get_window_server(st.sys->get_kernel_system());
            if (!st.winserv) {
                err_out = "Window server unavailable after initialize_user_parties";
                return false;
            }
            st.winserv->set_key_block_active(false);

            for (auto *scr = st.winserv->get_screens(); scr; scr = scr->next) {
                scr->add_screen_redraw_callback(&st, [](void *userdata, epoc::screen *target, bool is_dsa) {
                    submit_screen_frame(*static_cast<session *>(userdata), target, is_dsa, false, true);
                });
                scr->set_screen_mode(st.winserv, st.graphics.get(), scr->crr_mode);
            }

            {
                std::lock_guard<std::mutex> ilock(st.info_mutex);
                st.active_firmware_code = firmware_code;
                st.active_device_model = model;
                st.device_is_touch = st.sys->get_symbian_version_use() >= epocver::epoc94;
            }

            {
                std::lock_guard<std::mutex> slock(st.stats.mutex);
                st.stats.total_frames = 0;
                st.stats.last_present_ms = 0.0;
                st.stats.interval_count = 0;
                st.stats.interval_cursor = 0;
                st.stats.ts_head = 0;
                st.stats.ts_count = 0;
            }

            st.mounted.store(true, std::memory_order_release);
            return true;
        }

        void deliver_inputs(session &st) {
            if (!st.has_pending_input.load(std::memory_order_acquire)) {
                return;
            }
            std::deque<queued_input> batch;
            {
                std::lock_guard<std::mutex> lock(st.input_mutex);
                batch.swap(st.input_queue);
                st.has_pending_input.store(false, std::memory_order_relaxed);
            }
            if (!st.winserv || batch.empty()) {
                return;
            }
            const int user_rot = st.user_rotation.load(std::memory_order_relaxed);
            for (const auto &in : batch) {
                drivers::input_event ev{};
                if (in.is_touch) {
                    int tx = in.x;
                    int ty = in.y;
                    if (user_rot != 0) {
                        if (auto *scr = st.winserv->get_current_focus_screen()) {
                            std::lock_guard<std::mutex> slock(scr->screen_mutex);
                            int pre_w = scr->current_mode().size.x;
                            int pre_h = scr->current_mode().size.y;
                            if (scr->ui_rotation % 180 != 0) {
                                std::swap(pre_w, pre_h);
                            }
                            const int ox = tx;
                            const int oy = ty;
                            switch (user_rot) {
                            case 90:
                                tx = oy;
                                ty = pre_h - ox - 1;
                                break;
                            case 180:
                                tx = pre_w - ox - 1;
                                ty = pre_h - oy - 1;
                                break;
                            case 270:
                                tx = pre_w - oy - 1;
                                ty = ox;
                                break;
                            default:
                                break;
                            }
                        }
                    }
                    ev.type_ = drivers::input_event_type::touch;
                    ev.mouse_.mouse_id = static_cast<std::uint32_t>(in.code_or_id);
                    ev.mouse_.button_ = drivers::mouse_button_left;
                    ev.mouse_.pos_x_ = tx;
                    ev.mouse_.pos_y_ = ty;
                    ev.mouse_.pos_z_ = (in.state_or_action == 2) ? 0 : 1;
                    ev.mouse_.raw_screen_pos_ = true;
                    switch (in.state_or_action) {
                    case 0: ev.mouse_.action_ = drivers::mouse_action_press; break;
                    case 1: ev.mouse_.action_ = drivers::mouse_action_repeat; break;
                    default: ev.mouse_.action_ = drivers::mouse_action_release; break;
                    }
                } else {
                    ev.type_ = drivers::input_event_type::key_raw;
                    int key_code = in.code_or_id;
                    if (user_rot != 0) {
                        key_code = static_cast<int>(
                            epoc::post_processing_scancode(static_cast<epoc::std_scan_code>(key_code), user_rot));
                    }
                    ev.key_.code_ = key_code;
                    ev.key_.state_ = in.state_or_action ? drivers::key_state::pressed : drivers::key_state::released;
                }
                st.winserv->queue_input_from_driver(ev);
            }
        }

        void execute_command(session &st, const queued_command &cmd) {
            try {
                switch (cmd.kind) {
                case command_kind::install_rom: {
                    if (!st.sys) {
                        ensure_base_system(st, parse_cpu_backend(st.conf.cpu_backend));
                    }
                    const auto err = loader::install_rom_with_optional_rpkg(
                        st.sys->get_device_manager(),
                        host_path(cmd.arg1),
                        host_path(cmd.arg2),
                        host_path("/data/roms/"),
                        host_path("/data/drives/z/"),
                        true,
                        nullptr,
                        nullptr,
                        true);
                    remove_inbox_file_if_staged(cmd.arg1);
                    remove_inbox_file_if_staged(cmd.arg2);
                    if (err != device_installation_none && err != device_installation_already_exist) {
                        emit_command_result(cmd.id, false,
                            "{\"error\":\"ROM/RPKG install failed\",\"code\":" + std::to_string(static_cast<int>(err)) + "}");
                        return;
                    }
                    st.sys->get_device_manager()->save_devices();
                    emit_command_result(cmd.id, true, serialize_devices_json(st));
                    return;
                }

                case command_kind::install_archive: {
                    if (!st.sys) {
                        ensure_base_system(st, parse_cpu_backend(st.conf.cpu_backend));
                    }
                    const auto err = loader::install_archive(
                        st.sys->get_device_manager(),
                        host_path(cmd.arg1),
                        host_path("/data/roms/"),
                        host_path("/data/drives/z/"),
                        true,
                        nullptr,
                        nullptr);
                    remove_inbox_file_if_staged(cmd.arg1);
                    if (err != device_installation_none && err != device_installation_already_exist) {
                        emit_command_result(cmd.id, false,
                            "{\"error\":\"Firmware archive install failed\",\"code\":" + std::to_string(static_cast<int>(err)) + "}");
                        return;
                    }
                    st.sys->get_device_manager()->save_devices();
                    emit_command_result(cmd.id, true, serialize_devices_json(st));
                    return;
                }

                case command_kind::boot_device: {
                    std::string err_msg;
                    if (!boot_device_internal(st, cmd.num1, cmd.arg1, err_msg)) {
                        emit_command_result(cmd.id, false, "{\"error\":" + json_escape(err_msg) + "}");
                        return;
                    }
                    std::string cpu_name;
                    std::string fw_code;
                    std::string model;
                    bool is_touch = false;
                    {
                        std::lock_guard<std::mutex> ilock(st.info_mutex);
                        cpu_name = st.active_cpu_backend;
                        fw_code = st.active_firmware_code;
                        model = st.active_device_model;
                        is_touch = st.device_is_touch;
                    }
                    const std::string payload = "{\"deviceIndex\":" + std::to_string(cmd.num1)
                        + ",\"firmwareCode\":" + json_escape(fw_code)
                        + ",\"model\":" + json_escape(model)
                        + ",\"cpuBackend\":" + json_escape(cpu_name)
                        + ",\"isTouch\":" + (is_touch ? "true" : "false") + "}";
                    emit_command_result(cmd.id, true, payload);
                    return;
                }

                case command_kind::install_package: {
                    if (!st.sys || !st.mounted.load(std::memory_order_acquire)) {
                        emit_command_result(cmd.id, false, "{\"error\":\"Boot a device before installing packages\"}");
                        return;
                    }
                    const drive_number drv = (cmd.num1 == 0) ? drive_c : drive_e;
                    const auto res = st.sys->get_packages()->install_package(
                        host_path(cmd.arg1), drv, nullptr, nullptr, true, false);
                    remove_inbox_file_if_staged(cmd.arg1);
                    if (res != package::installation_result_success) {
                        emit_command_result(cmd.id, false,
                            "{\"error\":\"SIS installation failed\",\"code\":" + std::to_string(static_cast<int>(res)) + "}");
                        return;
                    }
                    emit_command_result(cmd.id, true, serialize_apps_json(st));
                    return;
                }

                case command_kind::install_ngage_card: {
                    if (!st.sys || !st.mounted.load(std::memory_order_acquire)) {
                        emit_command_result(cmd.id, false, "{\"error\":\"Boot a device before installing N-Gage cards\"}");
                        return;
                    }
                    std::string found_name;
                    const auto res = st.sys->install_ngage_game_card(
                        host_path(cmd.arg1),
                        [&found_name](std::string name) { found_name = std::move(name); },
                        nullptr);
                    remove_inbox_file_if_staged(cmd.arg1);
                    if (res != ngage_game_card_install_success) {
                        emit_command_result(cmd.id, false,
                            "{\"error\":\"N-Gage card install failed\",\"code\":" + std::to_string(static_cast<int>(res)) + "}");
                        return;
                    }
                    emit_command_result(cmd.id, true, serialize_apps_json(st));
                    return;
                }

                case command_kind::list_devices: {
                    if (!st.sys) {
                        ensure_base_system(st, parse_cpu_backend(st.conf.cpu_backend));
                    }
                    emit_command_result(cmd.id, true, serialize_devices_json(st));
                    return;
                }

                case command_kind::list_apps: {
                    emit_command_result(cmd.id, true, serialize_apps_json(st));
                    return;
                }

                case command_kind::launch_app: {
                    if (!st.sys || !st.mounted.load(std::memory_order_acquire)) {
                        emit_command_result(cmd.id, false, "{\"error\":\"No booted device\"}");
                        return;
                    }
                    if (st.needs_reboot_before_launch || st.running_thread_id != 0) {
                        std::string err_msg;
                        if (!boot_device_internal(st, static_cast<std::uint32_t>(std::max(0, st.conf.device)),
                                st.conf.cpu_backend, err_msg)) {
                            emit_command_result(cmd.id, false, "{\"error\":" + json_escape("Reboot failed: " + err_msg) + "}");
                            return;
                        }
                    }

                    auto *applist = get_applist_server(st.sys->get_kernel_system());
                    if (!applist) {
                        emit_command_result(cmd.id, false, "{\"error\":\"AppList server unavailable\"}");
                        return;
                    }
                    // Host JS callers (e.g. native save restore) may have created files directly via FS.writeFile.
                    common::invalidate_folded_directory_indexes();
                    applist->rescan_registries(st.sys->get_io_system());

                    std::uint32_t target_uid = cmd.num1;
                    if (target_uid == 0) {
                        // Prefer the first visible app on drive E, then fall back to any non-Z visible app (e.g. C:).
                        std::uint32_t fallback_uid = 0;
                        for (const auto &reg : applist->get_registerations()) {
                            if (reg.mandatory_info.uid == 0 || reg.caps.is_hidden) {
                                continue;
                            }
                            if (reg.land_drive == drive_e) {
                                target_uid = reg.mandatory_info.uid;
                                break;
                            }
                            if (reg.land_drive != drive_z && fallback_uid == 0) {
                                fallback_uid = reg.mandatory_info.uid;
                            }
                        }
                        if (target_uid == 0) {
                            target_uid = fallback_uid;
                        }
                    }

                    auto *reg = applist->get_registration(target_uid);
                    if (!reg) {
                        emit_command_result(cmd.id, false,
                            "{\"error\":\"Application UID not found\",\"uid\":" + std::to_string(target_uid) + "}");
                        return;
                    }

                    epoc::apa::command_line args;
                    args.launch_cmd_ = epoc::apa::command_create;
                    kernel::uid thread_id = 0;
                    const std::uint64_t generation = st.launch_generation.fetch_add(1, std::memory_order_acq_rel) + 1;

                    if (!applist->launch_app(*reg, args, &thread_id, [&st, generation, target_uid](kernel::process *pr) {
                        if (st.launch_generation.load(std::memory_order_acquire) != generation) {
                            return;
                        }
                        st.running_thread_id = 0;
                        st.needs_reboot_before_launch = true;
                        std::string category;
                        std::string desc;
                        int exit_type = 0;
                        std::int32_t reason = 0;
                        if (pr) {
                            exit_type = static_cast<int>(pr->get_exit_type());
                            reason = pr->get_exit_reason();
                            category = common::ucs2_to_utf8(pr->get_exit_category());
                            if (auto d = epoc::get_panic_description(category, reason)) {
                                desc = *d;
                            }
                        }
                        emit_event("app-exited",
                            "{\"uid\":" + std::to_string(target_uid)
                                + ",\"exitType\":" + std::to_string(exit_type)
                                + ",\"reason\":" + std::to_string(reason)
                                + ",\"category\":" + json_escape(category)
                                + ",\"description\":" + json_escape(desc) + "}");
                    })) {
                        emit_command_result(cmd.id, false, "{\"error\":\"launch_app returned false\"}");
                        return;
                    }

                    st.running_thread_id = thread_id;
                    st.running_app_uid = target_uid;
                    st.needs_reboot_before_launch = false;

                    if (st.winserv) {
                        if (auto *scr = st.winserv->get_screens()) {
                            submit_screen_frame(st, scr);
                        }
                    }

                    emit_command_result(cmd.id, true,
                        "{\"uid\":" + std::to_string(target_uid)
                            + ",\"threadId\":" + std::to_string(thread_id) + "}");
                    return;
                }

                case command_kind::stop_app: {
                    if (st.sys && st.mounted.load(std::memory_order_acquire)) {
                        std::string err_msg;
                        boot_device_internal(st, static_cast<std::uint32_t>(std::max(0, st.conf.device)),
                            st.conf.cpu_backend, err_msg);
                    }
                    emit_command_result(cmd.id, true, "{\"stopped\":true}");
                    return;
                }

                case command_kind::shutdown: {
                    st.stop.store(true, std::memory_order_release);
                    emit_command_result(cmd.id, true, "{\"shutdown\":true}");
                    return;
                }
                }
            } catch (const std::exception &ex) {
                emit_command_result(cmd.id, false, "{\"error\":" + json_escape(ex.what()) + "}");
            } catch (...) {
                emit_command_result(cmd.id, false, "{\"error\":\"Unknown C++ exception\"}");
            }
        }

        void os_worker_loop(session &st) {
            common::set_thread_name("EKA2L1OS");
            // Wait off the browser main thread for the graphics worker to finish
            // creating the OffscreenCanvas WebGL2 context.
            {
                std::unique_lock<std::mutex> lock(st.graphics_init_mutex);
                st.graphics_init_cv.wait(lock, [&st]() {
                    return st.graphics_ready || st.stop.load(std::memory_order_acquire);
                });
            }
            if (st.stop.load(std::memory_order_acquire)) {
                return;
            }
            if (st.graphics_error) {
                try {
                    std::rethrow_exception(st.graphics_error);
                } catch (const std::exception &ex) {
                    emit_event("error", "{\"message\":" + json_escape(ex.what()) + "}");
                } catch (...) {
                    emit_event("error", "{\"message\":\"Unknown graphics initialization error\"}");
                }
                return;
            }

            std::string renderer, version;
            {
                std::lock_guard<std::mutex> ilock(st.info_mutex);
                renderer = st.gl_renderer;
                version = st.gl_version;
            }
            emit_event("ready",
                "{\"glRenderer\":" + json_escape(renderer)
                    + ",\"glVersion\":" + json_escape(version)
                    + ",\"defaultCpu\":" + json_escape(config::default_cpu_backend) + "}");

            while (!st.stop.load(std::memory_order_acquire)) {
                // Drain queued control commands between OS ticks.
                if (st.has_pending_cmd.load(std::memory_order_acquire)) {
                    while (!st.stop.load(std::memory_order_acquire)) {
                        queued_command cmd;
                        bool has_cmd = false;
                        {
                            std::lock_guard<std::mutex> lock(st.cmd_mutex);
                            if (!st.cmd_queue.empty()) {
                                cmd = std::move(st.cmd_queue.front());
                                st.cmd_queue.pop_front();
                                has_cmd = true;
                            }
                            if (st.cmd_queue.empty()) {
                                st.has_pending_cmd.store(false, std::memory_order_relaxed);
                            }
                        }
                        if (!has_cmd) {
                            break;
                        }
                        execute_command(st, cmd);
                    }
                }

                if (st.stop.load(std::memory_order_acquire)) {
                    break;
                }

                process_dialog_replies();

                if (!st.mounted.load(std::memory_order_acquire) || !st.sys) {
                    std::unique_lock<std::mutex> lock(st.cmd_mutex);
                    st.cmd_cv.wait_for(lock, std::chrono::milliseconds(16), [&st]() {
                        return st.stop.load(std::memory_order_acquire) || !st.cmd_queue.empty();
                    });
                    continue;
                }

                deliver_inputs(st);

                if (st.present_dirty.exchange(false, std::memory_order_acq_rel) && st.winserv) {
                    if (auto *scr = st.winserv->get_screens()) {
                        submit_screen_frame(st, scr, st.last_frame_was_dsa, false);
                    }
                }

                if (st.paused.load(std::memory_order_acquire)) {
                    st.sys->pause();
                    if (st.audio) {
                        st.audio->suspend();
                    }
                    emit_event("paused", "{}");
                    while (st.paused.load(std::memory_order_acquire) && !st.stop.load(std::memory_order_acquire)) {
                        bool need_present = false;
                        bool has_cmd = false;
                        {
                            std::unique_lock<std::mutex> lock(st.cmd_mutex);
                            st.cmd_cv.wait_for(lock, std::chrono::milliseconds(16), [&st]() {
                                return st.stop.load(std::memory_order_acquire)
                                    || !st.paused.load(std::memory_order_acquire)
                                    || !st.cmd_queue.empty()
                                    || st.present_dirty.load(std::memory_order_acquire);
                            });
                            has_cmd = !st.cmd_queue.empty();
                            need_present = st.present_dirty.exchange(false, std::memory_order_acq_rel);
                        }
                        if (need_present && !st.stop.load(std::memory_order_acquire) && st.winserv) {
                            if (auto *scr = st.winserv->get_screens()) {
                                submit_screen_frame(st, scr, st.last_frame_was_dsa, true);
                            }
                        }
                        if (has_cmd) {
                            break;
                        }
                    }
                    if (!st.paused.load(std::memory_order_acquire) && !st.stop.load(std::memory_order_acquire)) {
                        if (st.audio) {
                            st.audio->resume();
                        }
                        st.sys->unpause();
                        emit_event("resumed", "{}");
                    }
                    continue;
                }

                st.sys->loop();
                const std::uint64_t ticks = st.loop_ticks.fetch_add(1, std::memory_order_relaxed) + 1;
                if (auto *cpu = st.sys->get_cpu()) {
                    st.guest_instructions.fetch_add(
                        static_cast<std::uint64_t>(std::max<std::int64_t>(0, cpu->get_num_instruction_executed())),
                        std::memory_order_relaxed);
                }
                if ((ticks & 0x7u) == 0) {
                    if (auto *kern = st.sys->get_kernel_system()) {
                        std::uint64_t sum_us = 0;
                        const auto *crr = kern->crr_thread();
                        const std::uint64_t now_us = st.sys->get_ntimer() ? st.sys->get_ntimer()->microseconds() : 0;
                        kern->lock();
                        for (const auto &obj : kern->get_thread_list()) {
                            auto *thr = reinterpret_cast<kernel::thread *>(obj.get());
                            if (!thr) continue;
                            sum_us += thr->get_real_active_time();
                            if (thr == crr && now_us >= thr->get_real_time_active_begin()) {
                                sum_us += (now_us - thr->get_real_time_active_begin());
                            }
                        }
                        kern->unlock();
                        st.guest_active_us.store(sum_us, std::memory_order_relaxed);
                    }
                }
            }

            {
                std::unique_ptr<eka2l1::system> old_sys;
                {
                    std::lock_guard<std::mutex> slock(st.sys_mutex);
                    old_sys = std::move(st.sys);
                }
                if (old_sys) {
                    old_sys->request_exit();
                    old_sys.reset();
                }
            }
            if (st.graphics) {
                st.graphics->abort();
            }
            if (st.graphics_started) {
                pthread_join(st.graphics_thread, nullptr);
                st.graphics_started = false;
            }
            st.graphics.reset();
            st.audio.reset();
            st.web_audio = nullptr;
            emit_event("shutdown", "{}");
        }

        std::uint32_t enqueue_command(queued_command cmd) {
            std::lock_guard<std::mutex> glock(g_lifecycle_mutex);
            if (!g_session || g_session->stop.load(std::memory_order_acquire)) {
                return 0;
            }
            const std::uint32_t id = g_next_cmd_id.fetch_add(1, std::memory_order_relaxed);
            cmd.id = id;
            {
                std::lock_guard<std::mutex> lock(g_session->cmd_mutex);
                g_session->cmd_queue.push_back(std::move(cmd));
                g_session->has_pending_cmd.store(true, std::memory_order_release);
            }
            g_session->cmd_cv.notify_one();
            break_core_idling(*g_session);
            return id;
        }
    }

    std::string json_escape(const std::string &s) {
        std::string out;
        out.reserve(s.size() + 2);
        out.push_back('"');
        for (const unsigned char c : s) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
        }
        out.push_back('"');
        return out;
    }

    void emit_event(const char *type, const std::string &payload_json) {
        MAIN_THREAD_EM_ASM({
            if (typeof Module['onCoreEvent'] === 'function') {
                const t = UTF8ToString($0);
                const raw = UTF8ToString($1);
                let payload = {};
                try { payload = JSON.parse(raw); } catch (_) { payload = { raw }; }
                Module['onCoreEvent']({ type: t, payload, at: performance.now() });
            }
        }, type, payload_json.c_str());
    }

    void emit_command_result(std::uint32_t id, bool ok, const std::string &payload_json) {
        MAIN_THREAD_EM_ASM({
            if (typeof Module['onCommandResult'] === 'function') {
                const raw = UTF8ToString($2);
                let payload = {};
                try { payload = JSON.parse(raw); } catch (_) { payload = { raw }; }
                Module['onCommandResult']($0 >>> 0, !!$1, payload);
            }
        }, id, ok ? 1 : 0, payload_json.c_str());
    }

    void emit_log(const char *level, const std::string &message) {
        emit_event("log", "{\"level\":" + json_escape(level) + ",\"message\":" + json_escape(message) + "}");
    }

    void wake_os_worker() {
        std::lock_guard<std::mutex> glock(g_lifecycle_mutex);
        if (g_session && !g_session->stop.load(std::memory_order_acquire)) {
            break_core_idling(*g_session);
        }
    }
}

extern "C" {
    EMSCRIPTEN_KEEPALIVE int eka2l1_web_abi_version() {
        return 1;
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_fs_invalidate_dir_cache() {
        eka2l1::common::invalidate_folded_directory_indexes();
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_fs_write_seq() {
        return eka2l1::get_vfs_write_seq();
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_fs_write_file(
        const char *path, const std::uint8_t *data, std::size_t len, int open_flags, int mode) {
        if (!path || (len > 0 && !data)) {
            return -EINVAL;
        }
        const int flags = (open_flags >= 0) ? open_flags : (O_WRONLY | O_CREAT | O_TRUNC);
        const mode_t perm = (mode > 0) ? static_cast<mode_t>(mode) : static_cast<mode_t>(0666);
        const int fd = ::open(path, flags, perm);
        if (fd < 0) {
            return -errno;
        }
        std::size_t written = 0;
        while (written < len) {
            const ssize_t n = ::write(fd, data + written, len - written);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                ::close(fd);
                return -err;
            }
            if (n == 0) {
                ::close(fd);
                return -EIO;
            }
            written += static_cast<std::size_t>(n);
        }
        if (::close(fd) != 0) {
            return -errno;
        }
        eka2l1::common::invalidate_folded_directory_indexes();
        eka2l1::notify_vfs_write();
        return 0;
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_fs_read_file(const char *path, std::uint8_t **out_buf, std::size_t *out_len) {
        if (!path || !out_buf || !out_len) {
            return -EINVAL;
        }
        *out_buf = nullptr;
        *out_len = 0;
        const int fd = ::open(path, O_RDONLY);
        if (fd < 0) {
            return -errno;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            const int err = errno;
            ::close(fd);
            return -err;
        }
        if (S_ISDIR(st.st_mode)) {
            ::close(fd);
            return -EISDIR;
        }
        std::size_t cap = (st.st_size > 0) ? static_cast<std::size_t>(st.st_size) : 0;
        std::uint8_t *buf = cap ? static_cast<std::uint8_t *>(std::malloc(cap)) : nullptr;
        if (cap && !buf) {
            ::close(fd);
            return -ENOMEM;
        }
        std::size_t total = 0;
        for (;;) {
            if (total == cap) {
                // Probe into a small stack buffer before growing the heap allocation so
                // exact-size reads and 0-byte files never double/allocate on EOF.
                std::uint8_t probe[256];
                const ssize_t pn = ::read(fd, probe, sizeof(probe));
                if (pn < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int err = errno;
                    std::free(buf);
                    ::close(fd);
                    return -err;
                }
                if (pn == 0) {
                    break;
                }
                const std::size_t got = static_cast<std::size_t>(pn);
                std::size_t next_cap = cap ? cap : 4096;
                if (next_cap <= std::numeric_limits<std::size_t>::max() / 2) {
                    next_cap = std::max(next_cap * 2, total + got);
                } else if (total <= std::numeric_limits<std::size_t>::max() - got) {
                    next_cap = total + got;
                } else {
                    std::free(buf);
                    ::close(fd);
                    return -ENOMEM;
                }
                auto *grown = static_cast<std::uint8_t *>(std::realloc(buf, next_cap));
                if (!grown) {
                    std::free(buf);
                    ::close(fd);
                    return -ENOMEM;
                }
                buf = grown;
                cap = next_cap;
                std::memcpy(buf + total, probe, got);
                total += got;
                continue;
            }
            const ssize_t n = ::read(fd, buf + total, cap - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                std::free(buf);
                ::close(fd);
                return -err;
            }
            if (n == 0) {
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        ::close(fd);
        if (total == 0 && buf) {
            std::free(buf);
            buf = nullptr;
        }
        *out_buf = buf;
        *out_len = total;
        return 0;
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_frame_count() {
        auto *st = eka2l1::web::g_session.get();
        return st ? static_cast<std::uint32_t>(st->presented_frames.load(std::memory_order_relaxed)) : 0u;
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_screen_width() {
        auto *st = eka2l1::web::g_session.get();
        return st ? st->presented_width.load(std::memory_order_relaxed) : 0;
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_screen_height() {
        auto *st = eka2l1::web::g_session.get();
        return st ? st->presented_height.load(std::memory_order_relaxed) : 0;
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_init() {
        std::lock_guard<std::mutex> lock(eka2l1::web::g_lifecycle_mutex);
        if (eka2l1::web::g_session) {
            return 1;
        }
        try {
            eka2l1::log::setup_log(nullptr);
            eka2l1::log::toggle_console();
            if (eka2l1::log::filterings) {
                eka2l1::log::filterings->parse_filter_string("*:warn");
            }
            eka2l1::set_runtime_resource_root(eka2l1::host_path("/"));
            eka2l1::common::create_directories(eka2l1::host_path("/data/roms"));
            eka2l1::common::create_directories(eka2l1::host_path("/data/drives/z"));
            eka2l1::common::create_directories(eka2l1::host_path("/data/drives/c"));
            eka2l1::common::create_directories(eka2l1::host_path("/data/drives/d"));
            eka2l1::common::create_directories(eka2l1::host_path("/data/drives/e"));
            eka2l1::common::create_directories(eka2l1::host_path("/cache"));
            eka2l1::common::create_directories(eka2l1::host_path("/inbox"));

            auto st = std::make_unique<eka2l1::web::session>();
            st->conf.storage = eka2l1::host_path("/data");
            st->conf.cpu_backend = eka2l1::config::default_cpu_backend;
            st->conf.language = 1;
            st->settings = std::make_unique<eka2l1::config::app_settings>(&st->conf);

            st->audio = eka2l1::drivers::make_audio_driver(eka2l1::drivers::audio_driver_backend::cubeb);
            st->web_audio = dynamic_cast<eka2l1::drivers::web_audio_driver *>(st->audio.get());

            eka2l1::web::spawn_graphics_worker(*st);

            auto *raw = st.get();
            st->os_thread = std::thread([raw]() {
                eka2l1::web::os_worker_loop(*raw);
            });
            st->os_thread.detach();

            eka2l1::web::g_session = std::move(st);
            return 1;
        } catch (const std::exception &ex) {
            eka2l1::web::emit_event("error", "{\"message\":" + eka2l1::web::json_escape(ex.what()) + "}");
            return 0;
        }
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_shutdown() {
        std::lock_guard<std::mutex> lock(eka2l1::web::g_lifecycle_mutex);
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            return;
        }
        // Signal worker threads asynchronously; never pthread_join on the browser main thread.
        st->stop.store(true, std::memory_order_release);
        st->graphics_init_cv.notify_all();
        st->cmd_cv.notify_all();
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_install_rom(const char *rom_path, const char *rpkg_path) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::install_rom;
        cmd.arg1 = rom_path ? rom_path : "";
        cmd.arg2 = rpkg_path ? rpkg_path : "";
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_install_archive(const char *archive_path) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::install_archive;
        cmd.arg1 = archive_path ? archive_path : "";
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_list_devices() {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::list_devices;
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_boot_device(std::uint32_t index, const char *cpu_backend) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::boot_device;
        cmd.num1 = index;
        cmd.arg1 = cpu_backend ? cpu_backend : "ekalynx";
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_install_package(const char *sis_path, std::uint32_t drive_e_flag) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::install_package;
        cmd.arg1 = sis_path ? sis_path : "";
        cmd.num1 = drive_e_flag;
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_install_ngage_card(const char *card_path) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::install_ngage_card;
        cmd.arg1 = card_path ? card_path : "";
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_list_apps() {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::list_apps;
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_launch_app(std::uint32_t uid) {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::launch_app;
        cmd.num1 = uid;
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE std::uint32_t eka2l1_web_stop_app() {
        eka2l1::web::queued_command cmd;
        cmd.kind = eka2l1::web::command_kind::stop_app;
        return eka2l1::web::enqueue_command(std::move(cmd));
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_key(int code, int pressed) {
        auto *st = eka2l1::web::g_session.get();
        if (!st || st->stop.load(std::memory_order_acquire) || code < 0 || code > 512) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(st->input_mutex);
            if (st->input_queue.size() < 256) {
                st->input_queue.push_back({ false, code, pressed ? 1 : 0, 0, 0 });
                st->has_pending_input.store(true, std::memory_order_release);
            }
        }
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_touch(int pointer_id, int x, int y, int action) {
        auto *st = eka2l1::web::g_session.get();
        if (!st || st->stop.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(st->input_mutex);
            if (st->input_queue.size() < 256) {
                st->input_queue.push_back({ true, pointer_id, action, x, y });
                st->has_pending_input.store(true, std::memory_order_release);
            }
        }
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_paused(int paused) {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            return;
        }
        st->paused.store(paused != 0, std::memory_order_release);
        st->cmd_cv.notify_one();
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_rotation(int degrees) {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            return;
        }
        const int norm = ((degrees % 360) + 360) % 360;
        st->user_rotation.store(norm, std::memory_order_relaxed);
        st->present_dirty.store(true, std::memory_order_release);
        st->cmd_cv.notify_one();
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_video_mode(int mode) {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            return;
        }
        const auto sanitized = eka2l1::web::sanitize_video_mode(mode);
        st->video_mode.store(static_cast<int>(sanitized), std::memory_order_relaxed);
        st->present_dirty.store(true, std::memory_order_release);
        st->cmd_cv.notify_one();
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_render_surface_size(int max_width, int max_height) {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            return;
        }
        st->target_surface_width.store(std::max(0, max_width), std::memory_order_relaxed);
        st->target_surface_height.store(std::max(0, max_height), std::memory_order_relaxed);
        st->present_dirty.store(true, std::memory_order_release);
        st->cmd_cv.notify_one();
        eka2l1::web::break_core_idling(*st);
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_log_filter(const char *filter) {
        if (eka2l1::log::filterings && filter) {
            eka2l1::log::filterings->parse_filter_string(filter);
        }
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_audio_read(float *out_stereo, int max_frames) {
        auto *st = eka2l1::web::g_session.get();
        if (!st || !st->web_audio || !out_stereo || max_frames <= 0) {
            return 0;
        }
        return static_cast<int>(st->web_audio->read_mixed_frames(out_stereo, static_cast<std::size_t>(max_frames)));
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_set_master_volume(int vol) {
        auto *st = eka2l1::web::g_session.get();
        if (!st || !st->audio) {
            return;
        }
        st->audio->master_volume(static_cast<std::uint32_t>(std::clamp(vol, 0, 100)));
    }

    EMSCRIPTEN_KEEPALIVE const char *eka2l1_web_get_stats_json() {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            eka2l1::web::g_stats_json_cache = "{\"initialized\":false}";
            return eka2l1::web::g_stats_json_cache.c_str();
        }

        const double now_ms = emscripten_get_now();
        std::uint64_t total_frames = 0;
        double fps = 0.0;
        double p50_ms = 0.0;
        double p95_ms = 0.0;
        double max_ms = 0.0;
        int sw = 0, sh = 0, srot = 0;

        {
            std::lock_guard<std::mutex> lock(st->stats.mutex);
            total_frames = st->stats.total_frames;
            sw = st->stats.screen_width;
            sh = st->stats.screen_height;
            srot = st->stats.screen_rotation;

            // Rolling 1-second FPS from presentation timestamps.
            std::size_t recent = 0;
            for (std::size_t i = 0; i < st->stats.ts_count; ++i) {
                if (now_ms - st->stats.timestamps_ms[i] <= 1000.0) {
                    ++recent;
                }
            }
            fps = static_cast<double>(recent);

            if (st->stats.interval_count > 0) {
                std::vector<double> sorted(
                    st->stats.intervals_ms.begin(),
                    st->stats.intervals_ms.begin() + st->stats.interval_count);
                std::sort(sorted.begin(), sorted.end());
                p50_ms = sorted[sorted.size() / 2];
                p95_ms = sorted[std::min(sorted.size() - 1, (sorted.size() * 95) / 100)];
                max_ms = sorted.back();
            }
        }

        std::string gl_renderer, gl_version, cpu_backend, fw_code, model;
        bool is_touch = false;
        {
            std::lock_guard<std::mutex> ilock(st->info_mutex);
            gl_renderer = st->gl_renderer;
            gl_version = st->gl_version;
            cpu_backend = st->active_cpu_backend;
            fw_code = st->active_firmware_code;
            model = st->active_device_model;
            is_touch = st->device_is_touch;
        }

        const auto vmem = eka2l1::common::get_web_memory_usage();
        const struct mallinfo mi = mallinfo();
        eka2l1::drivers::web_audio_stats astats;
        if (st->web_audio) {
            astats = st->web_audio->get_stats();
        }
        std::uint64_t gfx_busy_us = 0;
        if (auto *ogl = dynamic_cast<eka2l1::drivers::ogl_graphics_driver *>(st->graphics.get())) {
            gfx_busy_us = ogl->web_gfx_busy_us();
        }
        eka2l1::arm::ekalynx_jit_stats jstats {};
        eka2l1::arm::get_ekalynx_jit_stats(jstats);

        bool rom_paged = false;
        std::uint32_t rom_chunk_size = 0;
        std::uint32_t rom_chunk_count = 0;
        std::uint32_t rom_chunks_loaded = 0;
        std::uint64_t rom_comp_bytes_read = 0;
        {
            std::lock_guard<std::mutex> slock(st->sys_mutex);
            if (st->sys) {
                if (auto *kern = st->sys->get_kernel_system()) {
                    if (auto pager = kern->get_rom_pager()) {
                        rom_paged = true;
                        rom_chunk_size = pager->chunk_size();
                        rom_chunk_count = pager->chunk_count();
                        rom_chunks_loaded = pager->chunks_loaded_count();
                        rom_comp_bytes_read = pager->compressed_bytes_read();
                    }
                }
            }
        }

        std::string active_shader;
        if (st->graphics) {
            active_shader = st->graphics->get_active_upscale_shader();
        }
        const auto active_vmode = eka2l1::web::sanitize_video_mode(st->video_mode.load(std::memory_order_relaxed));

        std::ostringstream out;
        out << "{\"initialized\":true"
            << ",\"mounted\":" << (st->mounted.load(std::memory_order_relaxed) ? "true" : "false")
            << ",\"paused\":" << (st->paused.load(std::memory_order_relaxed) ? "true" : "false")
            << ",\"cpuBackend\":" << eka2l1::web::json_escape(cpu_backend)
            << ",\"glRenderer\":" << eka2l1::web::json_escape(gl_renderer)
            << ",\"glVersion\":" << eka2l1::web::json_escape(gl_version)
            << ",\"firmwareCode\":" << eka2l1::web::json_escape(fw_code)
            << ",\"deviceModel\":" << eka2l1::web::json_escape(model)
            << ",\"isTouch\":" << (is_touch ? "true" : "false")
            << ",\"runningAppUid\":" << st->running_app_uid
            << ",\"loopTicks\":" << st->loop_ticks.load(std::memory_order_relaxed)
            << ",\"frames\":" << total_frames
            << ",\"fps\":" << fps
            << ",\"frameP50Ms\":" << p50_ms
            << ",\"frameP95Ms\":" << p95_ms
            << ",\"frameMaxMs\":" << max_ms
            << ",\"screenWidth\":" << sw
            << ",\"screenHeight\":" << sh
            << ",\"screenRotation\":" << srot
            << ",\"surfaceWidth\":" << st->presented_surface_width.load(std::memory_order_relaxed)
            << ",\"surfaceHeight\":" << st->presented_surface_height.load(std::memory_order_relaxed)
            << ",\"displayScaleFactor\":" << st->presented_display_scale.load(std::memory_order_relaxed)
            << ",\"videoMode\":" << eka2l1::web::json_escape(eka2l1::web::video_mode_name(active_vmode))
            << ",\"upscaleShader\":" << eka2l1::web::json_escape(active_shader)
            << ",\"hasEglSurface\":" << (st->presented_has_egl.load(std::memory_order_relaxed) ? "true" : "false")
            << ",\"isDsa\":" << (st->presented_is_dsa.load(std::memory_order_relaxed) ? "true" : "false")
            << ",\"guestReservedBytes\":" << vmem.reserved_bytes
            << ",\"guestCommittedBytes\":" << vmem.committed_bytes
            << ",\"mallocArenaBytes\":" << static_cast<std::size_t>(mi.arena)
            << ",\"mallocUsedBytes\":" << static_cast<std::size_t>(mi.uordblks)
            << ",\"audio\":{\"sampleRate\":" << astats.sample_rate
            << ",\"queuedFrames\":" << astats.queued_frames
            << ",\"activeStreams\":" << astats.active_streams
            << ",\"producedFrames\":" << astats.produced_frames
            << ",\"consumedFrames\":" << astats.consumed_frames
            << ",\"overrunFrames\":" << astats.overrun_frames << "}"
            << ",\"perf\":{\"nowMs\":" << static_cast<std::int64_t>(std::llround(now_ms))
            << ",\"guestInstructions\":" << st->guest_instructions.load(std::memory_order_relaxed)
            << ",\"guestActiveUs\":" << st->guest_active_us.load(std::memory_order_relaxed)
            << ",\"presentWaitUs\":" << st->present_wait_us.load(std::memory_order_relaxed)
            << ",\"presentSubmitUs\":" << st->present_submit_us.load(std::memory_order_relaxed)
            << ",\"gfxBusyUs\":" << gfx_busy_us << "}"
            << ",\"jit\":{\"supported\":" << (jstats.supported ? "true" : "false")
            << ",\"compiledRegions\":" << jstats.compiled_regions
            << ",\"activeRegions\":" << jstats.active_regions
            << ",\"compiledArm\":" << jstats.compiled_arm
            << ",\"compiledThumb\":" << jstats.compiled_thumb
            << ",\"compileFail\":" << jstats.compile_fail
            << ",\"compileReject\":" << jstats.compile_reject
            << ",\"compileTimeUs\":" << jstats.compile_time_us
            << ",\"dispatches\":" << jstats.dispatches
            << ",\"jitInstructions\":" << jstats.jit_instructions
            << ",\"invalidations\":" << jstats.invalidations
            << ",\"evictions\":" << jstats.evictions
            << ",\"wasmBytes\":" << jstats.wasm_bytes << "}"
            << ",\"romPaging\":{\"enabled\":" << (rom_paged ? "true" : "false")
            << ",\"chunkSize\":" << rom_chunk_size
            << ",\"chunkCount\":" << rom_chunk_count
            << ",\"chunksLoaded\":" << rom_chunks_loaded
            << ",\"compressedBytesRead\":" << rom_comp_bytes_read << "}"
            << "}";

        eka2l1::web::g_stats_json_cache = out.str();
        return eka2l1::web::g_stats_json_cache.c_str();
    }

    EMSCRIPTEN_KEEPALIVE const char *eka2l1_web_get_firmware_trace_json() {
        auto *st = eka2l1::web::g_session.get();
        if (!st) {
            eka2l1::web::g_trace_json_cache = "{\"initialized\":false}";
            return eka2l1::web::g_trace_json_cache.c_str();
        }
        std::shared_ptr<eka2l1::loader::paged_rom> pager;
        std::vector<std::string> rofs_entries;
        {
            std::lock_guard<std::mutex> slock(st->sys_mutex);
            if (st->sys) {
                if (auto *kern = st->sys->get_kernel_system()) {
                    pager = kern->get_rom_pager();
                }
                if (auto *io = st->sys->get_io_system()) {
                    rofs_entries = io->get_accessed_rofs_entries();
                }
            }
        }
        std::ostringstream out;
        out << "{\"rom\":{\"enabled\":" << (pager ? "true" : "false");
        if (pager) {
            const auto loaded = pager->loaded_chunk_indices();
            out << ",\"chunkSize\":" << pager->chunk_size()
                << ",\"chunkCount\":" << pager->chunk_count()
                << ",\"chunksLoaded\":" << loaded.size()
                << ",\"compressedBytesRead\":" << pager->compressed_bytes_read()
                << ",\"loadedChunks\":[";
            for (std::size_t i = 0; i < loaded.size(); ++i) {
                if (i > 0) {
                    out << ',';
                }
                out << loaded[i];
            }
            out << "]";
        }
        out << "},\"rofs\":{\"count\":" << rofs_entries.size() << ",\"entries\":[";
        for (std::size_t i = 0; i < rofs_entries.size(); ++i) {
            if (i > 0) {
                out << ',';
            }
            out << eka2l1::web::json_escape(rofs_entries[i]);
        }
        out << "]}}";
        eka2l1::web::g_trace_json_cache = out.str();
        return eka2l1::web::g_trace_json_cache.c_str();
    }
}
