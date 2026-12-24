// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#include "jit_runtime.h"
#include "jit_arm_lower.h"
#include "jit_thumb_lower.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

namespace eka2l1::arm {
    namespace {
        struct atomic_jit_stats {
            std::atomic<bool> supported { false };
            std::atomic<std::uint64_t> compiled_regions { 0 };
            std::atomic<std::uint64_t> active_regions { 0 };
            std::atomic<std::uint64_t> compiled_arm { 0 };
            std::atomic<std::uint64_t> compiled_thumb { 0 };
            std::atomic<std::uint64_t> compile_fail { 0 };
            std::atomic<std::uint64_t> compile_reject { 0 };
            std::atomic<std::uint64_t> compile_time_us { 0 };
            std::atomic<std::uint64_t> dispatches { 0 };
            std::atomic<std::uint64_t> jit_instructions { 0 };
            std::atomic<std::uint64_t> invalidations { 0 };
            std::atomic<std::uint64_t> evictions { 0 };
            std::atomic<std::uint64_t> wasm_bytes { 0 };
        };

        atomic_jit_stats g_jit_stats;

#if defined(__EMSCRIPTEN__)
        EM_JS(int, ekalynx_jit_js_init, (
            std::uintptr_t rd8_fn, std::uintptr_t rd16_fn, std::uintptr_t rd32_fn,
            std::uintptr_t wr8_fn, std::uintptr_t wr16_fn, std::uintptr_t wr32_fn,
            std::uintptr_t vfp_fn,
            std::uint32_t *out_mem_shared, std::uint32_t *out_mem_max_pages), {
            try {
                let pool = globalThis.__ekalynxJitPool;
                if (!pool) {
                    // Probe dynamic WebAssembly compilation once (clean CSP fallback).
                    const probeBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
                    const probeMod = new WebAssembly.Module(probeBytes);
                    new WebAssembly.Instance(probeMod);

                    const isShared = (typeof SharedArrayBuffer !== 'undefined')
                        && (wasmMemory.buffer instanceof SharedArrayBuffer);
                    let maxPages = 0;
                    if (isShared) {
                        const probeLimits = (maxP) => {
                            const b = [
                                0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
                                0x02, 0x00,
                                0x01, 0x01, 0x65, 0x01, 0x6d, 0x02, 0x03, 0x01
                            ];
                            let v = maxP >>> 0;
                            do {
                                let byte = v & 0x7f;
                                v >>>= 7;
                                if (v) byte |= 0x80;
                                b.push(byte);
                            } while (v);
                            b[9] = b.length - 10;
                            const m = new WebAssembly.Module(new Uint8Array(b));
                            new WebAssembly.Instance(m, { e: { m: wasmMemory } });
                        };
                        const candidates = [];
                        if (typeof wasmMemory.buffer.maxByteLength === 'number'
                            && wasmMemory.buffer.maxByteLength > 0) {
                            candidates.push(Math.floor(wasmMemory.buffer.maxByteLength / 65536));
                        }
                        candidates.push(32768, 65536, 16384, 8192, 4096, 2048);
                        for (let i = 0; i < candidates.length; ++i) {
                            const cand = candidates[i];
                            if (cand <= 0) continue;
                            try {
                                probeLimits(cand);
                                maxPages = cand;
                                break;
                            } catch (_) {}
                        }
                        if (!maxPages) {
                            globalThis.__ekalynxJitPool = { supported: false };
                            return 0;
                        }
                    }

                    const POOL_SIZE = 4096;
                    const base = wasmTable.grow(POOL_SIZE);
                    const freeSlots = new Array(POOL_SIZE);
                    for (let i = 0; i < POOL_SIZE; ++i) {
                        freeSlots[i] = base + (POOL_SIZE - 1 - i);
                    }
                    pool = {
                        supported: true,
                        base,
                        size: POOL_SIZE,
                        freeSlots,
                        refs: new Array(POOL_SIZE).fill(null),
                        isShared,
                        maxPages,
                        imports: null,
                    };
                    globalThis.__ekalynxJitPool = pool;
                }
                if (!pool.supported) {
                    return 0;
                }
                pool.imports = {
                    e: {
                        m: wasmMemory,
                        r1: wasmTable.get(rd8_fn >>> 0),
                        r2: wasmTable.get(rd16_fn >>> 0),
                        r4: wasmTable.get(rd32_fn >>> 0),
                        w1: wasmTable.get(wr8_fn >>> 0),
                        w2: wasmTable.get(wr16_fn >>> 0),
                        w4: wasmTable.get(wr32_fn >>> 0),
                        vf: wasmTable.get(vfp_fn >>> 0),
                    }
                };
                const u32 = new Uint32Array(wasmMemory.buffer);
                u32[(out_mem_shared >>> 2)] = pool.isShared ? 1 : 0;
                u32[(out_mem_max_pages >>> 2)] = pool.maxPages >>> 0;
                return 1;
            } catch (_) {
                globalThis.__ekalynxJitPool = { supported: false };
                return 0;
            }
        });

        EM_JS(std::uint32_t, ekalynx_jit_js_compile, (const std::uint8_t *bytes_ptr, std::uint32_t bytes_len), {
            const pool = globalThis.__ekalynxJitPool;
            if (!pool || !pool.supported || pool.freeSlots.length === 0) {
                return 0;
            }
            try {
                // Copy out of SharedArrayBuffer before WebAssembly.Module compilation.
                const copy = new Uint8Array(wasmMemory.buffer, bytes_ptr >>> 0, bytes_len >>> 0).slice();
                const mod = new WebAssembly.Module(copy);
                const inst = new WebAssembly.Instance(mod, pool.imports);
                const fn = inst.exports.r;
                if (typeof fn !== 'function') {
                    return 0;
                }
                const slot = pool.freeSlots.pop();
                wasmTable.set(slot, fn);
                pool.refs[slot - pool.base] = inst;
                return slot >>> 0;
            } catch (_) {
                return 0;
            }
        });

        EM_JS(void, ekalynx_jit_js_release, (const std::uint32_t *slots_ptr, std::uint32_t count), {
            const pool = globalThis.__ekalynxJitPool;
            if (!pool || !pool.supported || !count) {
                return;
            }
            const view = new Uint32Array(wasmMemory.buffer, slots_ptr >>> 0, count >>> 0);
            for (let i = 0; i < view.length; ++i) {
                const slot = view[i] >>> 0;
                const idx = slot - pool.base;
                if (idx >= 0 && idx < pool.size) {
                    if (pool.refs[idx] !== null) {
                        wasmTable.set(slot, null);
                        pool.refs[idx] = null;
                        pool.freeSlots.push(slot);
                    }
                }
            }
        });

        EM_JS(std::uint32_t, ekalynx_jit_js_pool_free, (), {
            const pool = globalThis.__ekalynxJitPool;
            return (pool && pool.supported) ? (pool.freeSlots.length >>> 0) : 0;
        });

        EM_JS(std::uint32_t, ekalynx_jit_js_table_len, (), {
            return (typeof wasmTable !== 'undefined' && wasmTable) ? (wasmTable.length >>> 0) : 0;
        });
#endif

        inline std::uint32_t region_hash(std::uint32_t pc_thumb, std::uint32_t asid, bool is_rom) {
            const std::uint32_t k = pc_thumb ^ (is_rom ? 0x9e3779b9u : (asid * 0x85ebca6bu));
            return ((k >> 1) ^ (k >> 13)) & ekalynx::jit_runtime::HASH_MASK;
        }
    }

    void get_ekalynx_jit_stats(ekalynx_jit_stats &out) {
        out.supported = g_jit_stats.supported.load(std::memory_order_relaxed);
        out.compiled_regions = g_jit_stats.compiled_regions.load(std::memory_order_relaxed);
        out.active_regions = g_jit_stats.active_regions.load(std::memory_order_relaxed);
        out.compiled_arm = g_jit_stats.compiled_arm.load(std::memory_order_relaxed);
        out.compiled_thumb = g_jit_stats.compiled_thumb.load(std::memory_order_relaxed);
        out.compile_fail = g_jit_stats.compile_fail.load(std::memory_order_relaxed);
        out.compile_reject = g_jit_stats.compile_reject.load(std::memory_order_relaxed);
        out.compile_time_us = g_jit_stats.compile_time_us.load(std::memory_order_relaxed);
        out.dispatches = g_jit_stats.dispatches.load(std::memory_order_relaxed);
        out.jit_instructions = g_jit_stats.jit_instructions.load(std::memory_order_relaxed);
        out.invalidations = g_jit_stats.invalidations.load(std::memory_order_relaxed);
        out.evictions = g_jit_stats.evictions.load(std::memory_order_relaxed);
        out.wasm_bytes = g_jit_stats.wasm_bytes.load(std::memory_order_relaxed);
    }

    namespace ekalynx {
        jit_runtime::jit_runtime() {
            hash_heads_.fill(INVALID_IDX);
            page_heads_.fill(INVALID_IDX);
            for (std::uint32_t i = 0; i < MAX_SLOTS; ++i)
                free_stack_[i] = MAX_SLOTS - 1u - i;
            free_top_ = MAX_SLOTS;
            mod_buf_.reserve(8192);
            sec_buf_.reserve(4096);
            fn_buf_.reserve(4096);
            emit_.code.reserve(4096);
        }

        jit_runtime::~jit_runtime() {
            reset_all();
        }

        void jit_runtime::init(const jit_helpers &helpers, bool enable, std::uint32_t hot_threshold) {
            hot_threshold_ = std::max<std::uint32_t>(1u, hot_threshold);
#if defined(__EMSCRIPTEN__)
            if (!enable) {
                enabled_ = false;
                return;
            }
            std::uint32_t is_shared = 0, max_pages = 32768;
            const int ok = ekalynx_jit_js_init(
                reinterpret_cast<std::uintptr_t>(helpers.rd8),
                reinterpret_cast<std::uintptr_t>(helpers.rd16),
                reinterpret_cast<std::uintptr_t>(helpers.rd32),
                reinterpret_cast<std::uintptr_t>(helpers.wr8),
                reinterpret_cast<std::uintptr_t>(helpers.wr16),
                reinterpret_cast<std::uintptr_t>(helpers.wr32),
                reinterpret_cast<std::uintptr_t>(helpers.vfp_math),
                &is_shared, &max_pages);
            enabled_ = (ok != 0);
            mem_shared_ = (is_shared != 0);
            mem_max_pages_ = max_pages;
            g_jit_stats.supported.store(enabled_, std::memory_order_relaxed);
#else
            (void)helpers;
            (void)enable;
            enabled_ = false;
#endif
        }

        void jit_runtime::reset_all() {
            std::uint32_t rel_count = 0;
            for (std::uint32_t i = 0; i < MAX_SLOTS; ++i) {
                if ((entries_[i].flags & 2u) && entries_[i].wasm_slot != 0) {
                    release_scratch_[rel_count++] = entries_[i].wasm_slot;
                }
                entries_[i] = {};
            }
#if defined(__EMSCRIPTEN__)
            if (rel_count > 0) {
                ekalynx_jit_js_release(release_scratch_.data(), rel_count);
            }
#endif
            if (active_count_ > 0) {
                g_jit_stats.active_regions.fetch_sub(active_count_, std::memory_order_relaxed);
                active_count_ = 0;
            }
            any_cached_ = false;
            hash_heads_.fill(INVALID_IDX);
            page_heads_.fill(INVALID_IDX);
            page_bloom_.fill(0);
            hot_table_.fill({});
            evict_cursor_ = 0;
            for (std::uint32_t i = 0; i < MAX_SLOTS; ++i)
                free_stack_[i] = MAX_SLOTS - 1u - i;
            free_top_ = MAX_SLOTS;

            ++epoch_;
            if (epoch_ >= 0x7fffffffu) {
                epoch_ = 1;
                l1_.fill({});
            }
            ++reject_epoch_;
            if (reject_epoch_ >= 0x7fffffffu) {
                reject_epoch_ = 1;
                reject_cache_.fill({});
            }
        }

        void jit_runtime::unlink_entry(std::uint32_t eidx) {
            auto &ent = entries_[eidx];
            const bool is_rom = (ent.flags & 1u) != 0;
            const std::uint32_t hh = region_hash(ent.pc_thumb, ent.asid, is_rom);
            std::uint32_t *hp = &hash_heads_[hh];
            while (*hp != INVALID_IDX) {
                if (*hp == eidx) {
                    *hp = ent.next_in_hash;
                    break;
                }
                hp = &entries_[*hp].next_in_hash;
            }
            const std::uint32_t ph = ent.code_page & PAGE_HASH_MASK;
            std::uint32_t *pp = &page_heads_[ph];
            while (*pp != INVALID_IDX) {
                if (*pp == eidx) {
                    *pp = ent.next_in_page;
                    break;
                }
                pp = &entries_[*pp].next_in_page;
            }
            auto &l1e = l1_[l1_hash(ent.pc_thumb)];
            if (l1e.fn_slot == ent.wasm_slot) {
                l1e.fn_slot = 0;
                l1e.epoch_rom = 0;
            }
            auto &he = hot_table_[hot_hash(ent.pc_thumb)];
            if (he.pc_thumb == ent.pc_thumb)
                he.count = 0;
            ent = {};
            free_stack_[free_top_++] = eidx;
            --active_count_;
        }

        void jit_runtime::evict_cold_batch() {
            static_assert((MAX_SLOTS & (MAX_SLOTS - 1u)) == 0);
            if (active_count_ == 0)
                return;
            std::uint32_t rel_count = 0;
            // Pass 1: Evict active entries no longer resident in direct-mapped L1 (cold).
            for (std::uint32_t scanned = 0; scanned < MAX_SLOTS && rel_count < 1024u; ++scanned) {
                const std::uint32_t i = evict_cursor_;
                evict_cursor_ = (evict_cursor_ + 1u) & (MAX_SLOTS - 1u);
                const auto &ent = entries_[i];
                if (!(ent.flags & 2u))
                    continue;
                const auto &l1e = l1_[l1_hash(ent.pc_thumb)];
                const bool in_l1 = ((l1e.epoch_rom >> 1) == epoch_ && l1e.fn_slot == ent.wasm_slot);
                if (!in_l1) {
                    if (ent.wasm_slot != 0)
                        release_scratch_[rel_count++] = ent.wasm_slot;
                    unlink_entry(i);
                }
            }
            // Pass 2: If fewer than 512 slots were freed, evict via clock hand until >= 512 freed.
            for (std::uint32_t scanned = 0; scanned < MAX_SLOTS && rel_count < 512u && active_count_ > 0; ++scanned) {
                const std::uint32_t i = evict_cursor_;
                evict_cursor_ = (evict_cursor_ + 1u) & (MAX_SLOTS - 1u);
                const auto &ent = entries_[i];
                if (!(ent.flags & 2u))
                    continue;
                if (ent.wasm_slot != 0)
                    release_scratch_[rel_count++] = ent.wasm_slot;
                unlink_entry(i);
            }
            if (rel_count > 0) {
#if defined(__EMSCRIPTEN__)
                ekalynx_jit_js_release(release_scratch_.data(), rel_count);
#endif
                g_jit_stats.active_regions.fetch_sub(rel_count, std::memory_order_relaxed);
                g_jit_stats.evictions.fetch_add(1, std::memory_order_relaxed);
            }
        }

        std::uint32_t jit_runtime::find_region_idx(std::uint32_t pc_thumb, std::uint32_t asid, bool is_rom) const {
            const std::uint32_t h = region_hash(pc_thumb, asid, is_rom);
            for (std::uint32_t idx = hash_heads_[h]; idx != INVALID_IDX; idx = entries_[idx].next_in_hash) {
                const auto &e = entries_[idx];
                const bool e_rom = (e.flags & 1u) != 0;
                if (e.pc_thumb == pc_thumb && e_rom == is_rom && (is_rom || e.asid == asid))
                    return idx;
            }
            return INVALID_IDX;
        }

        void jit_runtime::install_l1(std::uint32_t pc_thumb, std::uint32_t asid, bool is_rom, std::uint32_t slot) {
            auto &e = l1_[l1_hash(pc_thumb)];
            e.pc_thumb = pc_thumb;
            e.asid = asid;
            e.fn_slot = slot;
            e.epoch_rom = (epoch_ << 1) | static_cast<std::uint32_t>(is_rom);
        }

        void jit_runtime::mark_rejected(std::uint32_t pc_thumb, std::uint32_t asid, std::uint32_t page_num) {
            const std::uint32_t bbit = page_num & 65535u;
            page_bloom_[bbit >> 6] |= (1ull << (bbit & 63u));
            any_cached_ = true;
            auto &r = reject_cache_[reject_hash(pc_thumb, asid)];
            r.pc_thumb = pc_thumb;
            r.asid = asid;
            r.epoch = reject_epoch_;
            auto &he = hot_table_[hot_hash(pc_thumb)];
            if (he.pc_thumb == pc_thumb)
                he.count = 0;
        }

        std::uint32_t jit_runtime::lookup_or_compile(std::uint32_t pc, bool thumb, std::uint32_t asid,
            const std::uint8_t *host_page, const arm_op *tier0_arm, const thumb::op *tier0_thumb,
            const std::function<bool(std::uint32_t)> &is_read_only,
            const std::function<bool(std::uint32_t)> &is_shared_rom) {
            if (!enabled_ || !host_page)
                return 0;

            const std::uint32_t pc_thumb = pc | static_cast<std::uint32_t>(thumb);
            const bool is_rom = is_shared_rom && is_shared_rom(pc);

            // 1. Check full region table first (L1 conflict miss or ROM cross-ASID hit!).
            const std::uint32_t existing = find_region_idx(pc_thumb, asid, is_rom);
            if (existing != INVALID_IDX) {
                const std::uint32_t slot = entries_[existing].wasm_slot;
                install_l1(pc_thumb, asid, is_rom, slot);
                return slot;
            }

            // 2. Discover CFG region on current 4KB code page.
            const std::uint32_t page_base = pc & ~4095u;
            const std::uint32_t entry_idx = (pc & 4095u) >> (thumb ? 1u : 2u);
            const bool allow_single = (hot_threshold_ <= 1u);

            const bool built = thumb
                ? build_thumb_region(region_, page_base, entry_idx, host_page, tier0_thumb, allow_single)
                : build_arm_region(region_, page_base, entry_idx, host_page, tier0_arm, allow_single);
            if (!built) {
                g_jit_stats.compile_reject.fetch_add(1, std::memory_order_relaxed);
                mark_rejected(pc_thumb, asid, page_base >> 12);
                return 0;
            }

            // 3. Ensure capacity (selective L1-aware batch eviction if full).
            if (free_top_ == 0) {
                evict_cold_batch();
            }

#if defined(__EMSCRIPTEN__)
            const double t0 = emscripten_get_now();
            std::uint32_t num_i32 = 0, num_i64 = 0;
            if (thumb)
                compile_thumb_region_to_wasm(emit_, region_, host_page, is_read_only, num_i32, num_i64);
            else
                compile_arm_region_to_wasm(emit_, region_, host_page, is_read_only, num_i32, num_i64);
            finish_wasm_module(mod_buf_, sec_buf_, fn_buf_, emit_, num_i32, num_i64, mem_shared_, mem_max_pages_);

            std::uint32_t slot = ekalynx_jit_js_compile(mod_buf_.data(), static_cast<std::uint32_t>(mod_buf_.size()));
            if (slot == 0 && active_count_ > 0 && ekalynx_jit_js_pool_free() == 0) {
                // JS pool is full (e.g. shared across multiple instances); evict and retry once.
                evict_cold_batch();
                slot = ekalynx_jit_js_compile(mod_buf_.data(), static_cast<std::uint32_t>(mod_buf_.size()));
            }
            const double t1 = emscripten_get_now();
            if (t1 > t0) {
                g_jit_stats.compile_time_us.fetch_add(
                    static_cast<std::uint64_t>((t1 - t0) * 1000.0), std::memory_order_relaxed);
            }
            if (slot == 0) {
                g_jit_stats.compile_fail.fetch_add(1, std::memory_order_relaxed);
                mark_rejected(pc_thumb, asid, page_base >> 12);
                return 0;
            }

            // 4. Register entry in hash table, page reverse index, bloom filter, and L1.
            const std::uint32_t eidx = free_stack_[--free_top_];
            const std::uint32_t page_num = page_base >> 12;
            const std::uint32_t hh = region_hash(pc_thumb, asid, is_rom);
            const std::uint32_t ph = page_num & PAGE_HASH_MASK;

            auto &ent = entries_[eidx];
            ent.pc_thumb = pc_thumb;
            ent.asid = is_rom ? 0u : asid;
            ent.code_page = page_num;
            ent.wasm_slot = slot;
            ent.next_in_hash = hash_heads_[hh];
            ent.next_in_page = page_heads_[ph];
            ent.insn_count = static_cast<std::uint16_t>(region_.total_insns);
            ent.flags = static_cast<std::uint8_t>((is_rom ? 1u : 0u) | 2u);
            ent.bb_count = static_cast<std::uint8_t>(region_.num_bbs);

            hash_heads_[hh] = eidx;
            page_heads_[ph] = eidx;
            const std::uint32_t bbit = page_num & 65535u;
            page_bloom_[bbit >> 6] |= (1ull << (bbit & 63u));
            any_cached_ = true;
            ++active_count_;

            install_l1(pc_thumb, asid, is_rom, slot);

            g_jit_stats.compiled_regions.fetch_add(1, std::memory_order_relaxed);
            g_jit_stats.active_regions.fetch_add(1, std::memory_order_relaxed);
            if (thumb)
                g_jit_stats.compiled_thumb.fetch_add(1, std::memory_order_relaxed);
            else
                g_jit_stats.compiled_arm.fetch_add(1, std::memory_order_relaxed);
            g_jit_stats.wasm_bytes.fetch_add(mod_buf_.size(), std::memory_order_relaxed);
            return slot;
#else
            (void)is_read_only;
            return 0;
#endif
        }

        void jit_runtime::invalidate_page_slow(std::uint32_t page_num) {
            const std::uint32_t ph = page_num & PAGE_HASH_MASK;
            std::uint32_t *pp = &page_heads_[ph];
            std::uint32_t rel_count = 0;

            while (*pp != INVALID_IDX) {
                const std::uint32_t eidx = *pp;
                auto &ent = entries_[eidx];
                if (ent.code_page != page_num) {
                    pp = &ent.next_in_page;
                    continue;
                }
                // Unlink from page reverse-index list.
                *pp = ent.next_in_page;

                // Unlink from main region hash list.
                const bool is_rom = (ent.flags & 1u) != 0;
                const std::uint32_t hh = region_hash(ent.pc_thumb, ent.asid, is_rom);
                std::uint32_t *hp = &hash_heads_[hh];
                while (*hp != INVALID_IDX) {
                    if (*hp == eidx) {
                        *hp = ent.next_in_hash;
                        break;
                    }
                    hp = &entries_[*hp].next_in_hash;
                }

                // Clear L1 entry if it points to this entry's wasm_slot.
                auto &l1e = l1_[l1_hash(ent.pc_thumb)];
                if (l1e.fn_slot == ent.wasm_slot) {
                    l1e.fn_slot = 0;
                    l1e.epoch_rom = 0;
                }

                if (ent.wasm_slot != 0)
                    release_scratch_[rel_count++] = ent.wasm_slot;

                ent = {};
                free_stack_[free_top_++] = eidx;
                --active_count_;
            }

            // Bump reject_epoch_ to clear any stale reject_cache_ entries on this page in O(1),
            // without flushing L1 entries belonging to other code pages!
            ++reject_epoch_;
            if (reject_epoch_ >= 0x7fffffffu) {
                reject_epoch_ = 1;
                reject_cache_.fill({});
            }

            if (rel_count > 0) {
#if defined(__EMSCRIPTEN__)
                ekalynx_jit_js_release(release_scratch_.data(), rel_count);
#endif
                g_jit_stats.active_regions.fetch_sub(rel_count, std::memory_order_relaxed);
                g_jit_stats.invalidations.fetch_add(rel_count, std::memory_order_relaxed);
            }
        }

        void jit_runtime::invalidate_range(std::uint32_t addr, std::size_t size) {
            if (!any_cached_)
                return;
            if (size == 0)
                size = 1;
            const std::uint64_t end64 = static_cast<std::uint64_t>(addr) + static_cast<std::uint64_t>(size) - 1ull;
            if (end64 >= 0x100000000ull || size > 0x100000u) {
                // Huge or wraparound range: cheaper to reset all.
                g_jit_stats.invalidations.fetch_add(active_count_, std::memory_order_relaxed);
                reset_all();
                return;
            }
            const std::uint32_t first_page = addr >> 12;
            const std::uint32_t last_page = static_cast<std::uint32_t>(end64) >> 12;
            for (std::uint32_t p = first_page; p <= last_page; ++p) {
                invalidate_page(p);
            }
        }

        void jit_runtime::record_dispatch_batch(std::uint64_t dispatches, std::uint64_t executed) {
            if (!dispatches)
                return;
            // Single-writer on OS thread: relaxed load + add + store avoids atomic RMW on hot path.
            g_jit_stats.dispatches.store(
                g_jit_stats.dispatches.load(std::memory_order_relaxed) + dispatches, std::memory_order_relaxed);
            g_jit_stats.jit_instructions.store(
                g_jit_stats.jit_instructions.load(std::memory_order_relaxed) + executed, std::memory_order_relaxed);
        }

        std::uint32_t jit_runtime::debug_pool_free_slots() {
#if defined(__EMSCRIPTEN__)
            return ekalynx_jit_js_pool_free();
#else
            return 0;
#endif
        }

        std::uint32_t jit_runtime::debug_table_length() {
#if defined(__EMSCRIPTEN__)
            return ekalynx_jit_js_table_len();
#else
            return 0;
#endif
        }
    }
}
