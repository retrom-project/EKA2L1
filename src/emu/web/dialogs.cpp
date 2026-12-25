// SPDX-License-Identifier: GPL-3.0-or-later
#include "session.h"

#include <common/cvt.h>
#include <drivers/ui/input_dialog.h>
#include <emscripten.h>

#include <atomic>
#include <deque>
#include <mutex>

namespace eka2l1::web {
    namespace {
        struct dialog_state {
            std::mutex mutex;
            std::uint32_t next_id = 1;

            std::uint32_t active_input_id = 0;
            drivers::ui::input_dialog_complete_callback input_cb;

            std::uint32_t active_yesno_id = 0;
            drivers::ui::yes_no_dialog_complete_callback yesno_cb;

            struct pending_reply {
                bool is_yesno = false;
                std::uint32_t id = 0;
                std::string text;
                int button = -1;
            };
            std::deque<pending_reply> replies;
            std::atomic<bool> has_pending_replies{ false };
        };

        dialog_state &dialogs() {
            static dialog_state state;
            return state;
        }
    }

    void process_dialog_replies() {
        auto &st = dialogs();
        if (!st.has_pending_replies.load(std::memory_order_acquire)) {
            return;
        }
        std::deque<dialog_state::pending_reply> batch;
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            batch.swap(st.replies);
            st.has_pending_replies.store(false, std::memory_order_relaxed);
        }
        for (const auto &reply : batch) {
            if (reply.is_yesno) {
                drivers::ui::yes_no_dialog_complete_callback cb;
                {
                    std::lock_guard<std::mutex> lock(dialogs().mutex);
                    if (dialogs().active_yesno_id == reply.id) {
                        cb = std::move(dialogs().yesno_cb);
                        dialogs().active_yesno_id = 0;
                    }
                }
                if (cb) {
                    cb(reply.button);
                }
            } else {
                drivers::ui::input_dialog_complete_callback cb;
                {
                    std::lock_guard<std::mutex> lock(dialogs().mutex);
                    if (dialogs().active_input_id == reply.id) {
                        cb = std::move(dialogs().input_cb);
                        dialogs().active_input_id = 0;
                    }
                }
                if (cb) {
                    cb(common::utf8_to_ucs2(reply.text));
                }
            }
        }
    }
}

namespace eka2l1::drivers::ui {
    bool open_input_view(const std::u16string &initial_text, const int max_len,
        input_dialog_complete_callback complete_callback) {
        std::uint32_t id = 0;
        {
            std::lock_guard<std::mutex> lock(eka2l1::web::dialogs().mutex);
            if (eka2l1::web::dialogs().active_input_id != 0) {
                return false;
            }
            id = eka2l1::web::dialogs().next_id++;
            eka2l1::web::dialogs().active_input_id = id;
            eka2l1::web::dialogs().input_cb = std::move(complete_callback);
        }
        const std::string initial_utf8 = common::ucs2_to_utf8(initial_text);
        const std::string payload = "{\"id\":" + std::to_string(id)
            + ",\"kind\":\"input\",\"initial\":" + eka2l1::web::json_escape(initial_utf8)
            + ",\"maxLen\":" + std::to_string(max_len) + "}";
        eka2l1::web::emit_event("dialog-open", payload);
        return true;
    }

    void close_input_view() {
        std::uint32_t id = 0;
        {
            std::lock_guard<std::mutex> lock(eka2l1::web::dialogs().mutex);
            id = eka2l1::web::dialogs().active_input_id;
            eka2l1::web::dialogs().active_input_id = 0;
            eka2l1::web::dialogs().input_cb = nullptr;
        }
        if (id != 0) {
            eka2l1::web::emit_event("dialog-close", "{\"id\":" + std::to_string(id) + "}");
        }
    }

    dialog_cancel_callback show_yes_no_dialog(const std::u16string &text, const std::u16string &button1_text,
        const std::u16string &button2_text, yes_no_dialog_complete_callback complete_callback) {
        std::uint32_t id = 0;
        {
            std::lock_guard<std::mutex> lock(eka2l1::web::dialogs().mutex);
            id = eka2l1::web::dialogs().next_id++;
            eka2l1::web::dialogs().active_yesno_id = id;
            eka2l1::web::dialogs().yesno_cb = std::move(complete_callback);
        }
        const std::string payload = "{\"id\":" + std::to_string(id)
            + ",\"kind\":\"yesno\",\"text\":" + eka2l1::web::json_escape(common::ucs2_to_utf8(text))
            + ",\"button1\":" + eka2l1::web::json_escape(common::ucs2_to_utf8(button1_text))
            + ",\"button2\":" + eka2l1::web::json_escape(common::ucs2_to_utf8(button2_text)) + "}";
        eka2l1::web::emit_event("dialog-open", payload);
        return [id]() {
            bool closed = false;
            {
                std::lock_guard<std::mutex> lock(eka2l1::web::dialogs().mutex);
                if (eka2l1::web::dialogs().active_yesno_id == id) {
                    eka2l1::web::dialogs().active_yesno_id = 0;
                    eka2l1::web::dialogs().yesno_cb = nullptr;
                    closed = true;
                }
            }
            if (closed) {
                eka2l1::web::emit_event("dialog-close", "{\"id\":" + std::to_string(id) + "}");
            }
        };
    }
}

extern "C" {
    EMSCRIPTEN_KEEPALIVE void eka2l1_web_dialog_reply_text(std::uint32_t id, const char *text) {
        {
            auto &st = eka2l1::web::dialogs();
            std::lock_guard<std::mutex> lock(st.mutex);
            st.replies.push_back({ false, id, text ? text : "", 0 });
            st.has_pending_replies.store(true, std::memory_order_release);
        }
        eka2l1::web::wake_os_worker();
    }

    EMSCRIPTEN_KEEPALIVE void eka2l1_web_dialog_reply_button(std::uint32_t id, int button) {
        {
            auto &st = eka2l1::web::dialogs();
            std::lock_guard<std::mutex> lock(st.mutex);
            st.replies.push_back({ true, id, {}, button });
            st.has_pending_replies.store(true, std::memory_order_release);
        }
        eka2l1::web::wake_os_worker();
    }
}
