// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include "decode.h"
#include "jit_region.h"
#include "jit_wasm_emit.h"
#include "thumb.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cpu/12l1r/tlb.h>
#include <cpu/arm_interface.h>
#include <cpu/ekalynx.h>
#include <functional>
#include <type_traits>

namespace eka2l1::arm::ekalynx {
    inline constexpr std::uint32_t FTLB_BITS = 12;
    inline constexpr std::uint32_t FTLB_COUNT = 1u << FTLB_BITS;
    inline constexpr std::uint32_t FTLB_MASK = FTLB_COUNT - 1u;

    struct fast_tlb_entry {
        std::uint32_t read_addr { r12l1::TLB_INVALID_ADDR };
        std::uint32_t write_addr { r12l1::TLB_INVALID_ADDR };
        std::uintptr_t host_bias {};
#if UINTPTR_MAX <= 0xffffffffu
        std::uint32_t pad {};
#endif
    };

    struct jit_state {
        core::thread_context state {};
        fast_tlb_entry ftlb[FTLB_COUNT] {};
        std::uint32_t exit_flag {};
        void *owner {};
    };

    static_assert(std::is_standard_layout_v<jit_state>);
    static_assert(std::is_trivially_copyable_v<fast_tlb_entry>);
    static_assert(sizeof(fast_tlb_entry) == 16);
    static_assert(offsetof(fast_tlb_entry, read_addr) == 0);
    static_assert(offsetof(fast_tlb_entry, write_addr) == 4);
    static_assert(offsetof(fast_tlb_entry, host_bias) == 8);
    static_assert(offsetof(core::thread_context, cpu_registers) == 0);

    inline constexpr std::uint32_t JIT_OFF_REGS = offsetof(jit_state, state) + offsetof(core::thread_context, cpu_registers);
    inline constexpr std::uint32_t JIT_OFF_CPSR = offsetof(jit_state, state) + offsetof(core::thread_context, cpsr);
    inline constexpr std::uint32_t JIT_OFF_FPU = offsetof(jit_state, state) + offsetof(core::thread_context, fpu_registers);
    inline constexpr std::uint32_t JIT_OFF_FPSCR = offsetof(jit_state, state) + offsetof(core::thread_context, fpscr);
    inline constexpr std::uint32_t JIT_OFF_UPRW = offsetof(jit_state, state) + offsetof(core::thread_context, uprw);
    inline constexpr std::uint32_t JIT_OFF_FTLB = offsetof(jit_state, ftlb);
    inline constexpr std::uint32_t JIT_OFF_EXIT_FLAG = offsetof(jit_state, exit_flag);

#if defined(__EMSCRIPTEN__)
    static_assert(sizeof(core::thread_context) == 332);
    static_assert(JIT_OFF_FTLB == 332);
#endif

    using jit_fn_t = std::uint32_t (*)(jit_state *, std::uint32_t);

    struct jit_helpers {
        std::uint64_t (*rd8)(jit_state *, std::uint32_t) {};
        std::uint64_t (*rd16)(jit_state *, std::uint32_t) {};
        std::uint64_t (*rd32)(jit_state *, std::uint32_t) {};
        std::uint32_t (*wr8)(jit_state *, std::uint32_t, std::uint32_t) {};
        std::uint32_t (*wr16)(jit_state *, std::uint32_t, std::uint32_t) {};
        std::uint32_t (*wr32)(jit_state *, std::uint32_t, std::uint32_t) {};
        void (*vfp_math)(jit_state *, std::uint32_t) {};
    };

    // Tier-1 JIT runtime owned by each interpreter instance.
    // Total linear-memory footprint is ~480 KB (fixed tables, zero per-compile heap churn).
    class jit_runtime {
    public:
        static constexpr std::uint32_t MAX_SLOTS = 4096;
        static constexpr std::uint32_t L1_BITS = 13;
        static constexpr std::uint32_t L1_COUNT = 1u << L1_BITS;
        static constexpr std::uint32_t L1_MASK = L1_COUNT - 1u;
        static constexpr std::uint32_t HOT_BITS = 13;
        static constexpr std::uint32_t HOT_COUNT = 1u << HOT_BITS;
        static constexpr std::uint32_t HOT_MASK = HOT_COUNT - 1u;
        static constexpr std::uint32_t REJECT_BITS = 12;
        static constexpr std::uint32_t REJECT_COUNT = 1u << REJECT_BITS;
        static constexpr std::uint32_t REJECT_MASK = REJECT_COUNT - 1u;
        static constexpr std::uint32_t HASH_COUNT = 8192;
        static constexpr std::uint32_t HASH_MASK = HASH_COUNT - 1u;
        static constexpr std::uint32_t PAGE_HASH_COUNT = 2048;
        static constexpr std::uint32_t PAGE_HASH_MASK = PAGE_HASH_COUNT - 1u;
        static constexpr std::uint32_t INVALID_IDX = 0xffffffffu;

        struct l1_entry {
            std::uint32_t pc_thumb {};
            std::uint32_t asid {};
            std::uint32_t fn_slot {}; // wasmTable slot (0 = empty)
            std::uint32_t epoch_rom {}; // (epoch << 1) | is_rom
        };

        struct hot_entry {
            std::uint32_t pc_thumb {};
            std::uint32_t count {};
        };

        struct reject_entry {
            std::uint32_t pc_thumb {};
            std::uint32_t asid {};
            std::uint32_t epoch {};
        };

        struct region_entry {
            std::uint32_t pc_thumb {};
            std::uint32_t asid {};
            std::uint32_t code_page {};
            std::uint32_t wasm_slot {};
            std::uint32_t next_in_hash { INVALID_IDX };
            std::uint32_t next_in_page { INVALID_IDX };
            std::uint16_t insn_count {};
            std::uint8_t flags {}; // bit 0 = is_rom, bit 1 = active
            std::uint8_t bb_count {};
        };

        jit_runtime();
        ~jit_runtime();

        jit_runtime(const jit_runtime &) = delete;
        jit_runtime &operator=(const jit_runtime &) = delete;

        void init(const jit_helpers &helpers, bool enable, std::uint32_t hot_threshold);
        void reset_all();

        [[gnu::always_inline]] inline bool enabled() const { return enabled_; }
        [[gnu::always_inline]] inline std::uint32_t hot_threshold() const { return hot_threshold_; }

        [[gnu::always_inline]] static constexpr std::uint32_t l1_hash(std::uint32_t pc_thumb) {
            return (pc_thumb * 2654435761u) >> (32u - L1_BITS);
        }

        [[gnu::always_inline]] static constexpr std::uint32_t hot_hash(std::uint32_t pc_thumb) {
            return (pc_thumb * 2246822519u) >> (32u - HOT_BITS);
        }

        [[gnu::always_inline]] static constexpr std::uint32_t reject_hash(std::uint32_t pc_thumb, std::uint32_t asid) {
            return ((pc_thumb ^ (asid * 0x85ebca6bu)) * 3266489917u) >> (32u - REJECT_BITS);
        }

        // Fast direct-mapped L1 lookup: returns wasmTable slot (> 0) on hit, or 0 on miss.
        [[gnu::always_inline]] inline std::uint32_t lookup_l1(std::uint32_t pc, bool thumb, std::uint32_t asid) const {
            const std::uint32_t key = pc | static_cast<std::uint32_t>(thumb);
            const auto &e = l1_[l1_hash(key)];
            if (e.pc_thumb == key && (e.epoch_rom >> 1) == epoch_ && ((e.epoch_rom & 1u) || e.asid == asid))
                return e.fn_slot;
            return 0;
        }

        // Fast check whether pc in this ASID was recently rejected (e.g. SVC, bulk loop, tiny non-loop thunk).
        [[gnu::always_inline]] inline bool is_rejected(std::uint32_t pc, bool thumb, std::uint32_t asid) const {
            const std::uint32_t key = pc | static_cast<std::uint32_t>(thumb);
            const auto &r = reject_cache_[reject_hash(key, asid)];
            return r.pc_thumb == key && r.asid == asid && r.epoch == reject_epoch_;
        }

        // Fast tagged weighted hotness bump; returns true only when THIS exact pc reaches hot_threshold_.
        [[gnu::always_inline]] inline bool bump_hot(std::uint32_t pc, bool thumb, std::uint32_t weight = 1u) {
            const std::uint32_t key = pc | static_cast<std::uint32_t>(thumb);
            auto &he = hot_table_[hot_hash(key)];
            if (he.pc_thumb != key) {
                he.pc_thumb = key;
                he.count = weight;
                return weight >= hot_threshold_;
            }
            if (he.count < hot_threshold_) {
                he.count += weight;
            }
            return he.count >= hot_threshold_;
        }

        // Lookup in full region table or compile a new Tier-1 WASM module.
        // Returns wasmTable slot (> 0), or 0 if not compiled.
        std::uint32_t lookup_or_compile(std::uint32_t pc, bool thumb, std::uint32_t asid,
            const std::uint8_t *host_page, const arm_op *tier0_arm, const thumb::op *tier0_thumb,
            const std::function<bool(std::uint32_t)> &is_read_only,
            const std::function<bool(std::uint32_t)> &is_shared_rom);

        // Execute a compiled Tier-1 region at wasmTable slot (inlined direct call_indirect).
        [[gnu::always_inline]] inline std::uint32_t dispatch_fast(std::uint32_t slot, jit_state *js, std::uint32_t slice) {
            js->exit_flag = 0;
#if defined(__EMSCRIPTEN__)
            auto fn = reinterpret_cast<jit_fn_t>(static_cast<std::uintptr_t>(slot));
            return fn(js, slice);
#else
            (void)slot;
            (void)slice;
            return 0;
#endif
        }

        void record_dispatch_batch(std::uint64_t dispatches, std::uint64_t executed);

        // Unconditionally invalidate all compiled regions on page across ALL ASIDs.
        [[gnu::always_inline]] inline void invalidate_page(std::uint32_t page_num) {
            if (!any_cached_)
                return;
            const std::uint32_t bit = page_num & 65535u;
            if (!((page_bloom_[bit >> 6] >> (bit & 63u)) & 1ull))
                return;
            invalidate_page_slow(page_num);
        }

        void invalidate_range(std::uint32_t addr, std::size_t size);

        // Diagnostic helper for stress tests (returns free JS pool slot count on Emscripten, 0 on host).
        static std::uint32_t debug_pool_free_slots();
        static std::uint32_t debug_table_length();

    private:
        std::uint32_t find_region_idx(std::uint32_t pc_thumb, std::uint32_t asid, bool is_rom) const;
        void install_l1(std::uint32_t pc_thumb, std::uint32_t asid, bool is_rom, std::uint32_t slot);
        void mark_rejected(std::uint32_t pc_thumb, std::uint32_t asid, std::uint32_t page_num);
        void unlink_entry(std::uint32_t eidx);
        void invalidate_page_slow(std::uint32_t page_num);
        void evict_cold_batch();

        bool enabled_ { false };
        bool mem_shared_ { false };
        bool any_cached_ { false };
        std::uint32_t mem_max_pages_ { 32768 };
        std::uint32_t hot_threshold_ { 128 };
        std::uint32_t epoch_ { 1 };
        std::uint32_t reject_epoch_ { 1 };
        std::uint32_t active_count_ { 0 };
        std::uint32_t free_top_ { 0 };
        std::uint32_t evict_cursor_ { 0 };

        std::array<l1_entry, L1_COUNT> l1_ {};
        std::array<reject_entry, REJECT_COUNT> reject_cache_ {};
        std::array<hot_entry, HOT_COUNT> hot_table_ {};
        std::array<region_entry, MAX_SLOTS> entries_ {};
        std::array<std::uint32_t, MAX_SLOTS> free_stack_ {};
        std::array<std::uint32_t, HASH_COUNT> hash_heads_ {};
        std::array<std::uint32_t, PAGE_HASH_COUNT> page_heads_ {};
        std::array<std::uint64_t, 1024> page_bloom_ {};
        std::array<std::uint32_t, MAX_SLOTS> release_scratch_ {};

        // Reusable compiler workspaces (no per-compile heap allocations).
        jit_region region_ {};
        wasm_emit emit_ {};
        wasm_buf mod_buf_ {};
        wasm_buf sec_buf_ {};
        wasm_buf fn_buf_ {};
    };
}
