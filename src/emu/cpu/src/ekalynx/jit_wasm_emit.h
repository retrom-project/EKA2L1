// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace eka2l1::arm::ekalynx {
    enum class wasm_val : std::uint8_t {
        v_void = 0x40,
        i32 = 0x7f,
        i64 = 0x7e,
        f32 = 0x7d,
        f64 = 0x7c,
    };

    // Fixed function import indices in every compiled Tier-1 module.
    inline constexpr std::uint32_t WASM_FN_RD8 = 0;
    inline constexpr std::uint32_t WASM_FN_RD16 = 1;
    inline constexpr std::uint32_t WASM_FN_RD32 = 2;
    inline constexpr std::uint32_t WASM_FN_WR8 = 3;
    inline constexpr std::uint32_t WASM_FN_WR16 = 4;
    inline constexpr std::uint32_t WASM_FN_WR32 = 5;
    inline constexpr std::uint32_t WASM_FN_VFP = 6;
    inline constexpr std::uint32_t WASM_FN_SELF = 7;

    struct wasm_buf {
        std::vector<std::uint8_t> bytes;

        void clear() { bytes.clear(); }
        void reserve(std::size_t n) { bytes.reserve(n); }
        std::size_t size() const { return bytes.size(); }
        const std::uint8_t *data() const { return bytes.data(); }

        void u8(std::uint8_t v) { bytes.push_back(v); }

        void raw(const void *p, std::size_t n) {
            const auto *b = static_cast<const std::uint8_t *>(p);
            bytes.insert(bytes.end(), b, b + n);
        }

        void uleb(std::uint32_t v) {
            do {
                std::uint8_t b = static_cast<std::uint8_t>(v & 0x7fu);
                v >>= 7;
                if (v)
                    b |= 0x80u;
                bytes.push_back(b);
            } while (v);
        }

        void sleb32(std::int32_t v) {
            for (;;) {
                std::uint8_t b = static_cast<std::uint8_t>(v & 0x7f);
                v >>= 7;
                const bool done = (v == 0 && !(b & 0x40u)) || (v == -1 && (b & 0x40u));
                if (!done)
                    b |= 0x80u;
                bytes.push_back(b);
                if (done)
                    break;
            }
        }

        void sleb64(std::int64_t v) {
            for (;;) {
                std::uint8_t b = static_cast<std::uint8_t>(v & 0x7f);
                v >>= 7;
                const bool done = (v == 0 && !(b & 0x40u)) || (v == -1 && (b & 0x40u));
                if (!done)
                    b |= 0x80u;
                bytes.push_back(b);
                if (done)
                    break;
            }
        }

        void str(const char *s) {
            const auto n = static_cast<std::uint32_t>(std::strlen(s));
            uleb(n);
            raw(s, n);
        }

        void section(std::uint8_t id, const wasm_buf &payload) {
            u8(id);
            uleb(static_cast<std::uint32_t>(payload.size()));
            raw(payload.data(), payload.size());
        }
    };

    // Instruction emitter for a single Tier-1 function body.
    struct wasm_emit {
        wasm_buf code;
        std::int32_t depth { 0 };
        std::int32_t exit_level { -1 };
        std::int32_t dispatch_level { -1 };

        void reset() {
            code.clear();
            depth = 0;
            exit_level = -1;
            dispatch_level = -1;
        }

        // Control
        void unreachable() { code.u8(0x00); }
        void nop() { code.u8(0x01); }

        std::int32_t block(wasm_val bt = wasm_val::v_void) {
            code.u8(0x02);
            code.u8(static_cast<std::uint8_t>(bt));
            return ++depth;
        }

        std::int32_t loop(wasm_val bt = wasm_val::v_void) {
            code.u8(0x03);
            code.u8(static_cast<std::uint8_t>(bt));
            return ++depth;
        }

        std::int32_t if_(wasm_val bt = wasm_val::v_void) {
            code.u8(0x04);
            code.u8(static_cast<std::uint8_t>(bt));
            return ++depth;
        }

        void else_() { code.u8(0x05); }

        void end() {
            code.u8(0x0b);
            --depth;
        }

        void br(std::uint32_t rel_depth) {
            code.u8(0x0c);
            code.uleb(rel_depth);
        }

        void br_if(std::uint32_t rel_depth) {
            code.u8(0x0d);
            code.uleb(rel_depth);
        }

        void br_to_level(std::int32_t target_level) {
            br(static_cast<std::uint32_t>(depth - target_level));
        }

        void br_if_to_level(std::int32_t target_level) {
            br_if(static_cast<std::uint32_t>(depth - target_level));
        }

        void br_exit() { br_to_level(exit_level); }
        void br_if_exit() { br_if_to_level(exit_level); }
        void br_dispatch() { br_to_level(dispatch_level); }

        void br_table(std::uint32_t count) {
            code.u8(0x0e);
            code.uleb(count);
            for (std::uint32_t i = 0; i < count; ++i)
                code.uleb(i);
            code.uleb(count > 0 ? count - 1 : 0);
        }

        void ret() { code.u8(0x0f); }

        void call(std::uint32_t fn_idx) {
            code.u8(0x10);
            code.uleb(fn_idx);
        }

        // Parametric
        void drop() { code.u8(0x1a); }
        void select() { code.u8(0x1b); }

        // Locals
        void local_get(std::uint32_t idx) { code.u8(0x20); code.uleb(idx); }
        void local_set(std::uint32_t idx) { code.u8(0x21); code.uleb(idx); }
        void local_tee(std::uint32_t idx) { code.u8(0x22); code.uleb(idx); }

        // Memory
        void memop(std::uint8_t op, std::uint32_t align_log2, std::uint32_t offset) {
            code.u8(op);
            code.uleb(align_log2);
            code.uleb(offset);
        }
        void i32_load(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x28, align, offset); }
        void i64_load(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x29, align, offset); }
        void f64_load(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x2b, align, offset); }
        void i32_load8_s(std::uint32_t offset = 0) { memop(0x2c, 0, offset); }
        void i32_load8_u(std::uint32_t offset = 0) { memop(0x2d, 0, offset); }
        void i32_load16_s(std::uint32_t offset = 0) { memop(0x2e, 0, offset); }
        void i32_load16_u(std::uint32_t offset = 0) { memop(0x2f, 0, offset); }
        void i32_store(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x36, align, offset); }
        void i64_store(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x37, align, offset); }
        void f64_store(std::uint32_t offset = 0, std::uint32_t align = 0) { memop(0x39, align, offset); }
        void i32_store8(std::uint32_t offset = 0) { memop(0x3a, 0, offset); }
        void i32_store16(std::uint32_t offset = 0) { memop(0x3b, 0, offset); }

        // Constants
        void i32_const(std::int32_t v) { code.u8(0x41); code.sleb32(v); }
        void i32_const_u(std::uint32_t v) { i32_const(static_cast<std::int32_t>(v)); }
        void i64_const(std::int64_t v) { code.u8(0x42); code.sleb64(v); }

        // Comparisons
        void i32_eqz() { code.u8(0x45); }
        void i32_eq() { code.u8(0x46); }
        void i32_ne() { code.u8(0x47); }
        void i32_lt_s() { code.u8(0x48); }
        void i32_lt_u() { code.u8(0x49); }
        void i32_gt_s() { code.u8(0x4a); }
        void i32_gt_u() { code.u8(0x4b); }
        void i32_le_s() { code.u8(0x4c); }
        void i32_le_u() { code.u8(0x4d); }
        void i32_ge_s() { code.u8(0x4e); }
        void i32_ge_u() { code.u8(0x4f); }

        void i64_eqz() { code.u8(0x50); }

        // i32 arithmetic & bitwise
        void i32_clz() { code.u8(0x67); }
        void i32_add() { code.u8(0x6a); }
        void i32_sub() { code.u8(0x6b); }
        void i32_mul() { code.u8(0x6c); }
        void i32_and() { code.u8(0x71); }
        void i32_or() { code.u8(0x72); }
        void i32_xor() { code.u8(0x73); }
        void i32_shl() { code.u8(0x74); }
        void i32_shr_s() { code.u8(0x75); }
        void i32_shr_u() { code.u8(0x76); }
        void i32_rotl() { code.u8(0x77); }
        void i32_rotr() { code.u8(0x78); }

        // i64 arithmetic & bitwise
        void i64_add() { code.u8(0x7c); }
        void i64_sub() { code.u8(0x7d); }
        void i64_mul() { code.u8(0x7e); }
        void i64_and() { code.u8(0x83); }
        void i64_or() { code.u8(0x84); }
        void i64_shl() { code.u8(0x86); }
        void i64_shr_s() { code.u8(0x87); }
        void i64_shr_u() { code.u8(0x88); }

        // Conversions & sign-extension
        void i32_wrap_i64() { code.u8(0xa7); }
        void i64_extend_i32_s() { code.u8(0xac); }
        void i64_extend_i32_u() { code.u8(0xad); }
        void f64_convert_i32_s() { code.u8(0xb7); }
        void f64_convert_i32_u() { code.u8(0xb8); }
        void i32_extend8_s() { code.u8(0xc0); }
        void i32_extend16_s() { code.u8(0xc1); }
    };

    inline void finish_wasm_module(wasm_buf &out, wasm_buf &sec, wasm_buf &fn_body, const wasm_emit &body,
        std::uint32_t num_i32_locals, std::uint32_t num_i64_locals,
        bool mem_shared, std::uint32_t mem_max_pages) {
        out.clear();
        // Magic + version 1
        static constexpr std::uint8_t header[8] = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00 };
        out.raw(header, sizeof(header));

        // Section 1: Type (4 function types)
        sec.clear();
        sec.uleb(4);
        // Type 0: (i32, i32) -> (i32)
        sec.u8(0x60); sec.uleb(2); sec.u8(0x7f); sec.u8(0x7f); sec.uleb(1); sec.u8(0x7f);
        // Type 1: (i32, i32) -> (i64)
        sec.u8(0x60); sec.uleb(2); sec.u8(0x7f); sec.u8(0x7f); sec.uleb(1); sec.u8(0x7e);
        // Type 2: (i32, i32, i32) -> (i32)
        sec.u8(0x60); sec.uleb(3); sec.u8(0x7f); sec.u8(0x7f); sec.u8(0x7f); sec.uleb(1); sec.u8(0x7f);
        // Type 3: (i32, i32) -> ()
        sec.u8(0x60); sec.uleb(2); sec.u8(0x7f); sec.u8(0x7f); sec.uleb(0);
        out.section(1, sec);

        // Section 2: Import (1 memory + 7 functions)
        sec.clear();
        sec.uleb(8);
        // Memory: e.m
        sec.str("e"); sec.str("m"); sec.u8(0x02);
        if (mem_shared) {
            sec.u8(0x03);
            sec.uleb(1);
            sec.uleb(mem_max_pages ? mem_max_pages : 32768u);
        } else if (mem_max_pages) {
            sec.u8(0x01);
            sec.uleb(1);
            sec.uleb(mem_max_pages);
        } else {
            sec.u8(0x00);
            sec.uleb(1);
        }
        auto imp_fn = [&](const char *name, std::uint32_t type_idx) {
            sec.str("e");
            sec.str(name);
            sec.u8(0x00);
            sec.uleb(type_idx);
        };
        imp_fn("r1", 1); // 0
        imp_fn("r2", 1); // 1
        imp_fn("r4", 1); // 2
        imp_fn("w1", 2); // 3
        imp_fn("w2", 2); // 4
        imp_fn("w4", 2); // 5
        imp_fn("vf", 3); // 6
        out.section(2, sec);

        // Section 3: Function (1 defined function of type 0 -> index 7)
        sec.clear();
        sec.uleb(1);
        sec.uleb(0);
        out.section(3, sec);

        // Section 7: Export ("r" -> func 7)
        sec.clear();
        sec.uleb(1);
        sec.str("r");
        sec.u8(0x00);
        sec.uleb(WASM_FN_SELF);
        out.section(7, sec);

        // Section 10: Code (1 function body)
        fn_body.clear();
        const std::uint32_t num_groups = (num_i32_locals > 0 ? 1u : 0u) + (num_i64_locals > 0 ? 1u : 0u);
        fn_body.uleb(num_groups);
        if (num_i32_locals > 0) {
            fn_body.uleb(num_i32_locals);
            fn_body.u8(0x7f);
        }
        if (num_i64_locals > 0) {
            fn_body.uleb(num_i64_locals);
            fn_body.u8(0x7e);
        }
        fn_body.raw(body.code.data(), body.code.size());
        fn_body.u8(0x0b); // function end

        sec.clear();
        sec.uleb(1);
        sec.uleb(static_cast<std::uint32_t>(fn_body.size()));
        sec.raw(fn_body.data(), fn_body.size());
        out.section(10, sec);
    }
}
