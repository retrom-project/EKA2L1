// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#include "decode.h"
#include "dsp.h"
#include "jit_runtime.h"
#include "thumb.h"
#include "word_loop.h"
#include <atomic>
#include <bit>
#include <cpu/12l1r/tlb.h>
#include <cpu/ekalynx.h>
#include <cpu/vfp.h>
#include <common/bytes.h>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace eka2l1::arm {
    namespace {
        using namespace ekalynx;
        constexpr std::uint32_t N = 1u << 31, Z = 1u << 30, C = 1u << 29, V = 1u << 28, T = 1u << 5;

        constexpr bool test_condition(unsigned cond, std::uint32_t flags) {
            bool take;
            switch (cond >> 1) {
            case 0:
                take = flags & Z;
                break;
            case 1:
                take = flags & C;
                break;
            case 2:
                take = flags & N;
                break;
            case 3:
                take = flags & V;
                break;
            case 4:
                take = (flags & (C | Z)) == C;
                break;
            case 5:
                take = !((flags ^ (flags << 3)) & N);
                break;
            default:
                take = !(flags & Z) && !((flags ^ (flags << 3)) & N);
                break;
            }
            return take != static_cast<bool>(cond & 1);
        }

        [[gnu::always_inline]] inline bool passes(unsigned cond, std::uint32_t flags) {
            static constexpr auto masks = [] {
                std::array<std::uint16_t, 16> result {};
                for (unsigned cond = 0; cond < 16; ++cond)
                    for (unsigned nzcv = 0; nzcv < 16; ++nzcv)
                        result[cond] |= test_condition(cond, nzcv << 28) << nzcv;
                return result;
            }();
            return (masks[cond] >> (flags >> 28)) & 1;
        }

        [[gnu::always_inline]] inline std::uint32_t subtract(std::uint32_t a, std::uint32_t b, std::uint32_t& flags) {
            const auto result = a - b;
            flags = (flags & 0x0fffffffu) | (result & N) | (result ? 0 : Z) | (a >= b ? C : 0)
                | (((a ^ b) & (a ^ result)) >> 31 ? V : 0);
            return result;
        }

        [[gnu::always_inline]] inline std::uint32_t add_flags(std::uint32_t a, std::uint32_t b, std::uint32_t& flags) {
            const auto result = a + b;
            flags = (flags & 0x0fffffffu) | (result & N) | (result ? 0 : Z) | (result < a ? C : 0)
                | ((~(a ^ b) & (a ^ result)) >> 31 ? V : 0);
            return result;
        }

        [[gnu::always_inline]] inline bool eval_thumb_cond(unsigned cond, std::int64_t nz, bool c, bool v) {
            bool taken;
            switch (cond >> 1) {
            case 0:
                taken = static_cast<std::uint32_t>(nz) == 0;
                break;
            case 1:
                taken = c;
                break;
            case 2:
                taken = nz < 0;
                break;
            case 3:
                taken = v;
                break;
            case 4:
                taken = c && static_cast<std::uint32_t>(nz) != 0;
                break;
            case 5:
                taken = (nz < 0) == v;
                break;
            default:
                taken = static_cast<std::uint32_t>(nz) != 0 && (nz < 0) == v;
                break;
            }
            return taken != bool(cond & 1);
        }

        std::uint32_t shift(std::uint32_t value, unsigned type, unsigned n, bool immediate, bool& carry) {
            if (!n && (!immediate || type == 0))
                return value;
            switch (type) {
            case 0:
                carry = n <= 32 && ((value >> (32 - n)) & 1);
                return n < 32 ? value << n : 0;
            case 1:
                if (!n)
                    n = 32;
                carry = n <= 32 && ((value >> (n - 1)) & 1);
                return n < 32 ? value >> n : 0;
            case 2:
                if (!n || n > 32)
                    n = 32;
                carry = (value >> (n - 1)) & 1;
                return static_cast<std::int32_t>(value) >> std::min(n, 31u);
            default:
                if (!n) {
                    const auto high = static_cast<std::uint32_t>(carry) << 31;
                    carry = value & 1;
                    return high | (value >> 1);
                }
                value = std::rotr(value, static_cast<int>(n));
                carry = value >> 31;
                return value;
            }
        }

        std::uint32_t data_processing(std::uint32_t bits, std::array<std::uint32_t, 16>& regs, std::uint32_t& flags,
            std::uint32_t pc, unsigned size) {
            const unsigned rn = bits >> 16 & 15, rd = bits >> 12 & 15, rm = bits & 15;
            auto reg = [&](unsigned index) { return index == 15 ? pc + 2 * size : regs[index]; };
            const unsigned kind = bits >> 21 & 15;
            bool carry = flags & C;
            const bool cin = carry;
            std::uint32_t rhs;
            if (bits & (1 << 25)) {
                const auto rotate = (bits >> 7) & 30;
                rhs = std::rotr(bits & 255u, static_cast<int>(rotate));
                if (rotate)
                    carry = rhs >> 31;
            } else {
                const bool immediate = !(bits & 16);
                const auto amount = immediate ? (bits >> 7 & 31) : (reg(bits >> 8 & 15) & 255);
                rhs = shift(reg(rm) + (!immediate && rm == 15 ? size : 0), bits >> 5 & 3, amount, immediate, carry);
            }
            auto lhs = reg(rn);
            if (size == 2 && rn == 15 && (bits & (1 << 25)))
                lhs &= ~3u;
            std::uint32_t result;
            bool overflow = flags & V;
            switch (kind) {
            case 0:
            case 8:
                result = lhs & rhs;
                break;
            case 1:
            case 9:
                result = lhs ^ rhs;
                break;
            case 12:
                result = lhs | rhs;
                break;
            case 13:
                result = rhs;
                break;
            case 14:
                result = lhs & ~rhs;
                break;
            case 15:
                result = ~rhs;
                break;
            default: {
                if (kind == 3 || kind == 7)
                    std::swap(lhs, rhs);
                const bool sub = kind == 2 || kind == 3 || kind == 6 || kind == 7 || kind == 10;
                if (sub)
                    rhs = ~rhs;
                const bool extra = kind >= 5 && kind <= 7 ? cin : sub;
                const auto sum = static_cast<std::uint64_t>(lhs) + rhs + extra;
                result = static_cast<std::uint32_t>(sum);
                carry = sum >> 32;
                overflow = (~(lhs ^ rhs) & (lhs ^ result)) >> 31;
                break;
            }
            }
            if (bits & (1 << 20)) {
                flags = (flags & ~(N | Z)) | (result & N) | (result ? 0 : Z);
                flags = (flags & ~(C | V)) | (carry ? C : 0) | (overflow ? V : 0);
            }
            if (kind < 8 || kind > 11) {
                if (rd == 15)
                    return result & ~(size - 1);
                regs[rd] = result;
            }
            return pc + size;
        }

        void convert_integer_to_double(std::array<std::uint32_t, 64>& bank, unsigned dst, unsigned src, bool sign) {
            // Every 32-bit integer is exactly representable in binary64.
            const double value = sign ? double(static_cast<std::int32_t>(bank[src])) : double(bank[src]);
            const auto pair = std::bit_cast<std::uint64_t>(value);
            bank[dst] = static_cast<std::uint32_t>(pair);
            bank[dst + 1] = static_cast<std::uint32_t>(pair >> 32);
        }

        template <bool store> void transfer_low_registers(std::uint8_t* memory, std::uint32_t* regs, unsigned count) {
            const auto copy = [&]<unsigned words>() {
                if constexpr (store)
                    std::memcpy(memory, regs, words * 4);
                else
                    std::memcpy(regs, memory, words * 4);
            };
            switch (count) {
            case 1: copy.template operator()<1>(); break;
            case 2: copy.template operator()<2>(); break;
            case 3: copy.template operator()<3>(); break;
            case 4: copy.template operator()<4>(); break;
            case 5: copy.template operator()<5>(); break;
            case 6: copy.template operator()<6>(); break;
            case 7: copy.template operator()<7>(); break;
            case 8: copy.template operator()<8>(); break;
            }
        }

        class interpreter final : public core {
            struct code_page {
                std::uint64_t key;
                std::unique_ptr<instruction[]> entries;
                std::unique_ptr<arm_op[]> arm_ops;
                std::vector<word_loop> loops;
                std::vector<arm_lut_loop> arm_lut_loops;
                std::unique_ptr<thumb::op[]> thumb_ops;
                std::vector<thumb::lut_loop_desc> thumb_loops;
            };
            [[gnu::always_inline]] static constexpr std::size_t tlb_idx(std::uint32_t addr) {
                return ((addr >> 12) ^ (addr >> 24)) & FTLB_MASK;
            }
            struct exec_tlb_entry {
                std::uint32_t execute_addr { r12l1::TLB_INVALID_ADDR };
                std::uint8_t* host_base {};
            };
            static constexpr std::uint32_t RECENT_BITS = 13;
            static constexpr std::uint32_t RECENT_COUNT = 1u << RECENT_BITS;
            static constexpr std::uint32_t RECENT_MASK = RECENT_COUNT - 1u;
            static constexpr std::size_t MAX_CODE_PAGES = 8192;
            std::unordered_map<std::uint64_t, code_page> pages_;
            std::array<code_page*, RECENT_COUNT> recent_ {};
            std::array<std::uint64_t, 1024> code_page_bloom_ {};
            jit_state js_ {};
            thread_context& state_ { js_.state };
            fast_tlb_entry (&ftlb_)[FTLB_COUNT] { js_.ftlb };
            exec_tlb_entry etlb_[FTLB_COUNT] {};
            jit_runtime jit_ {};
            exclusive_monitor* monitor_;
            std::uint32_t asid_ {}, retired_ {}, page_gen_ {};
            bool tagged_ {};
            std::atomic<bool> stopped_ {};

            static std::uint64_t jit_rd8(jit_state* js, std::uint32_t addr) {
                auto* self = static_cast<interpreter*>(js->owner);
                std::uint8_t v = 0;
                return self->read_8bit(addr, &v) ? ((1ull << 32) | v) : 0ull;
            }
            static std::uint64_t jit_rd16(jit_state* js, std::uint32_t addr) {
                auto* self = static_cast<interpreter*>(js->owner);
                std::uint16_t v = 0;
                return self->read_16bit(addr, &v) ? ((1ull << 32) | v) : 0ull;
            }
            static std::uint64_t jit_rd32(jit_state* js, std::uint32_t addr) {
                auto* self = static_cast<interpreter*>(js->owner);
                std::uint32_t v = 0;
                return self->read_32bit(addr, &v) ? ((1ull << 32) | v) : 0ull;
            }
            static std::uint32_t jit_wr8(jit_state* js, std::uint32_t addr, std::uint32_t val) {
                auto* self = static_cast<interpreter*>(js->owner);
                std::uint8_t v = static_cast<std::uint8_t>(val);
                return self->write_8bit(addr, &v) ? 1u : 0u;
            }
            static std::uint32_t jit_wr16(jit_state* js, std::uint32_t addr, std::uint32_t val) {
                auto* self = static_cast<interpreter*>(js->owner);
                std::uint16_t v = static_cast<std::uint16_t>(val);
                return self->write_16bit(addr, &v) ? 1u : 0u;
            }
            static std::uint32_t jit_wr32(jit_state* js, std::uint32_t addr, std::uint32_t val) {
                auto* self = static_cast<interpreter*>(js->owner);
                return self->write_32bit(addr, &val) ? 1u : 0u;
            }
            static void jit_vfp_math(jit_state* js, std::uint32_t bits) {
                static_cast<interpreter*>(js->owner)->execute_vfp_arithmetic(bits);
            }

            void exchange(std::uint32_t target) {
                const bool thumb = target & 1;
                state_.cpsr = (state_.cpsr & ~T) | (thumb ? T : 0);
                state_.set_pc(target & (thumb ? ~1u : ~3u));
            }

            template <typename U, typename Callback>
            U access(address addr, U value, Callback& callback, bool write, bool code = false) {
                const auto idx = tlb_idx(addr);
                const auto page = addr & ~4095u;
                const auto offset = addr & 4095u;
                const auto tag = code ? etlb_[idx].execute_addr : write ? ftlb_[idx].write_addr : ftlb_[idx].read_addr;
                if (tag == page && offset <= 4096 - sizeof(U)) {
                    auto* p = code ? (etlb_[idx].host_base + offset)
                                   : reinterpret_cast<std::uint8_t*>(ftlb_[idx].host_bias + static_cast<std::uintptr_t>(addr));
                    if (write)
                        std::memcpy(p, &value, sizeof(U));
                    else
                        std::memcpy(&value, p, sizeof(U));
                } else if (!callback(addr, &value)
                    && exception_handler(
                        write ? exception_type_access_violation_write : exception_type_access_violation_read, addr)) {
                    callback(addr, &value);
                }
                return value;
            }

            template <typename U> U data_order(U value) const {
                if constexpr (sizeof(U) == 1)
                    return value;
                else
                    return state_.cpsr & 0x200 ? common::byte_swap(value) : value;
            }

            template <typename U> U memory(address addr, bool load, U value = 0) {
                if (load)
                    value = 0;
                if constexpr (sizeof(U) == 1) {
                    return access(addr, value, load ? read_8bit : write_8bit, !load);
                } else {
                    if (!load)
                        value = data_order(value);
                    if constexpr (sizeof(U) == 2)
                        value = access(addr, value, load ? read_16bit : write_16bit, !load);
                    else
                        value = access(addr, value, load ? read_32bit : write_32bit, !load);
                    return load ? data_order(value) : value;
                }
            }

            template <typename U, typename Read, typename CompareExchange>
            bool swap_memory(address addr, U value, std::uint32_t& result, Read& read, CompareExchange& compare_exchange) {
                U previous;
                bool retried_fault = false;
                for (;;) {
                    if (!read(addr, &previous)) {
                        if (!exception_handler(exception_type_access_violation_read, addr) || !read(addr, &previous))
                            return false;
                    }
                    const auto status = compare_exchange(addr, data_order(value), previous);
                    if (status > 0) {
                        result = data_order(previous);
                        return true;
                    }
                    if (status < 0) {
                        if (retried_fault || !exception_handler(exception_type_access_violation_write, addr))
                            return false;
                        retried_fault = true;
                    }
                    if (stopped_)
                        return false;
                }
            }

            [[gnu::always_inline]] inline unsigned page_slot(std::uint32_t page, bool thumb) const {
                return (((page * 0x9e3779b9u) >> (32 - RECENT_BITS)) ^ (asid_ * 31u + thumb)) & RECENT_MASK;
            }

            [[gnu::noinline]] code_page& lookup_page_slow(std::uint64_t key, code_page*& recent_slot) {
                auto found = pages_.find(key);
                if (found == pages_.end()) {
                    if (pages_.size() == MAX_CODE_PAGES) {
                        recent_.fill(nullptr);
                        pages_.clear();
                        code_page_bloom_.fill(0);
                        ++page_gen_;
                    }
                    found = pages_.try_emplace(key).first;
                    found->second.key = key;
                    const std::uint32_t bbit = static_cast<std::uint32_t>((key >> 1) & 65535u);
                    code_page_bloom_[bbit >> 6] |= (1ull << (bbit & 63u));
                }
                recent_slot = &found->second;
                return *recent_slot;
            }

            [[gnu::always_inline]] inline code_page& lookup_page(std::uint32_t page, bool thumb) {
                const auto key = (std::uint64_t(asid_) << 21) | (page << 1) | unsigned(thumb);
                auto& recent = recent_[page_slot(page, thumb)];
                if (recent && recent->key == key) [[likely]]
                    return *recent;
                return lookup_page_slow(key, recent);
            }

            instruction fetch(address pc, bool thumb) {
                const auto page = pc >> 12;
                const auto index = (pc & 4095) >> (thumb ? 1 : 2);
                auto& cached = lookup_page(page, thumb);
                if (cached.entries && cached.entries[index].op != opcode::empty)
                    return cached.entries[index];
                const auto word = access(pc & ~3u, 0u, read_code, false, true);
                const auto op = decode(thumb && (pc & 2) ? word >> 16 : word, thumb);
                auto& dest = lookup_page(page, thumb);
                if (!dest.entries)
                    dest.entries = std::make_unique<instruction[]>(thumb ? 2048 : 1024);
                dest.entries[index] = op;
                return op;
            }

            void execute_vfp_arithmetic(std::uint32_t bits) {
                vfp_register_view view { state_.fpu_registers };
                const auto exceptions = bits & (1u << 8) ? vfp_double_cpdo(&view, bits, state_.fpscr)
                                                         : vfp_single_cpdo(&view, bits, state_.fpscr, true);
                if (exceptions)
                    state_.fpscr = vfp_apply_exceptions(exceptions, bits, state_.fpscr);
            }

            [[gnu::noinline]] bool decode_arm_page_slot(code_page& slot, std::uint32_t base);
            [[gnu::noinline]] bool decode_thumb_page_slot(code_page& slot, std::uint32_t base);
            [[gnu::noinline]] void run_arm_page(std::uint32_t budget);
            [[gnu::noinline]] void run_thumb_page(std::uint32_t budget);

            void execute(instruction op, std::uint32_t pc, unsigned size);

        public:
            explicit interpreter(exclusive_monitor* monitor, bool enable_jit = true, std::uint32_t hot_threshold = 128)
                : monitor_(monitor) {
                js_.owner = this;
                state_.cpsr = 0x10;
                state_.set_sp(0x10000000);
                jit_helpers helpers {};
                helpers.rd8 = &jit_rd8;
                helpers.rd16 = &jit_rd16;
                helpers.rd32 = &jit_rd32;
                helpers.wr8 = &jit_wr8;
                helpers.wr16 = &jit_wr16;
                helpers.wr32 = &jit_wr32;
                helpers.vfp_math = &jit_vfp_math;
                jit_.init(helpers, enable_jit, hot_threshold);
            }
            ~interpreter() override {
                jit_.reset_all();
            }
            void run(std::uint32_t budget) override {
                stopped_ = false;
                retired_ = 0;
                bool skip_jit_once = false;
                while (!stopped_ && retired_ < budget) {
                    if (!skip_jit_once && jit_.enabled() && (budget - retired_) >= 32u && !(state_.cpsr & 0x200u)) {
                        std::uint64_t batch_dispatches = 0;
                        std::uint64_t batch_executed = 0;
                        while (!stopped_.load(std::memory_order_relaxed) && retired_ < budget) {
                            const std::uint32_t rem = budget - retired_;
                            if (rem < 32u || (state_.cpsr & 0x200u))
                                break;
                            const bool j_thumb = (state_.cpsr & T) != 0;
                            const auto j_pc = state_.get_pc() & (j_thumb ? ~1u : ~3u);
                            std::uint32_t slot = jit_.lookup_l1(j_pc, j_thumb, asid_);
                            if (slot == 0) [[unlikely]] {
                                if (!j_thumb && !(j_pc & 3u)) {
                                    const auto page = j_pc & ~4095u;
                                    const auto idx = tlb_idx(j_pc);
                                    const auto& ee = etlb_[idx];
                                    const auto& fe = ftlb_[idx];
                                    if (ee.execute_addr == page && ((j_pc + 7u) & ~4095u) == fe.read_addr) {
                                        const auto* p = ee.host_base + (j_pc & 4095u);
                                        std::uint32_t insn, target;
                                        std::memcpy(&insn, p, 4);
                                        if (insn == 0xe51ff004u) {
                                            std::memcpy(&target, p + 4, 4);
                                            ++retired_;
                                            exchange(target);
                                            continue;
                                        }
                                    }
                                }
                                if (jit_.is_rejected(j_pc, j_thumb, asid_))
                                    break;
                                if (!jit_.bump_hot(j_pc, j_thumb, 1u))
                                    break;
                                const auto base = j_pc & ~4095u;
                                const auto& ee = etlb_[tlb_idx(base)];
                                if (ee.execute_addr != base)
                                    break;
                                auto& cp = lookup_page(base >> 12, j_thumb);
                                if (j_thumb) {
                                    if (!cp.thumb_ops)
                                        decode_thumb_page_slot(cp, base);
                                    if (!cp.thumb_ops
                                        || cp.thumb_ops[(j_pc & 4095u) >> 1].kind == thumb::code::lut_loop)
                                        break;
                                } else {
                                    if (!cp.arm_ops)
                                        decode_arm_page_slot(cp, base);
                                    if (!cp.arm_ops)
                                        break;
                                    const auto& first_op = cp.arm_ops[(j_pc & 4095u) >> 2];
                                    if (first_op.cond >= 16 || first_op.code == arm_code::svc)
                                        break;
                                }
                                slot = jit_.lookup_or_compile(j_pc, j_thumb, asid_, ee.host_base,
                                    cp.arm_ops.get(), cp.thumb_ops.get(), is_read_only, is_shared_rom);
                                if (slot == 0)
                                    break;
                            }
                            const std::uint32_t slice = std::min(rem, 16384u);
                            const std::uint32_t done = jit_.dispatch_fast(slot, &js_, slice);
                            ++batch_dispatches;
                            batch_executed += done;
                            if (done >= rem) [[unlikely]] {
                                retired_ = (retired_ > 0xffffffffu - done) ? 0xffffffffu : (retired_ + done);
                                break;
                            }
                            retired_ += done;
                            if (js_.exit_flag || done == 0) [[unlikely]] {
                                skip_jit_once = true;
                                break;
                            }
                        }
                        if (batch_dispatches)
                            jit_.record_dispatch_batch(batch_dispatches, batch_executed);
                        if (stopped_.load(std::memory_order_relaxed) || retired_ >= budget)
                            break;
                    }

                    const bool thumb = state_.cpsr & T;
                    const auto pc = state_.get_pc() & (thumb ? ~1u : ~3u);
                    state_.set_pc(pc);
                    if (!(state_.cpsr & 0x200)) {
                        if (!thumb && !(pc & 3u)) {
                            const auto page = pc & ~4095u;
                            const auto idx = tlb_idx(pc);
                            const auto& ee = etlb_[idx];
                            const auto& fe = ftlb_[idx];
                            if (ee.execute_addr == page && ((pc + 7u) & ~4095u) == fe.read_addr) {
                                const auto* p = ee.host_base + (pc & 4095u);
                                std::uint32_t insn, target;
                                std::memcpy(&insn, p, 4);
                                if (insn == 0xe51ff004u) {
                                    std::memcpy(&target, p + 4, 4);
                                    ++retired_;
                                    exchange(target);
                                    continue;
                                }
                            }
                        }
                        const std::uint32_t rem = budget - retired_;
                        const bool single_step_bail = skip_jit_once;
                        skip_jit_once = false;
                        const auto before = retired_;
                        std::uint32_t tier0_slice;
#if defined(__EMSCRIPTEN__)
                        tier0_slice = single_step_bail ? 1u : std::min(rem, 16384u);
#else
                        (void)single_step_bail;
                        tier0_slice = std::min(rem, 256u);
#endif
                        const auto limit = before + tier0_slice;
                        if (thumb)
                            run_thumb_page(limit);
                        else
                            run_arm_page(limit);
                        if (retired_ != before || stopped_)
                            continue;
                    }
                    auto op = fetch(pc, thumb);
                    if (stopped_)
                        break;
                    ++retired_;
                    if (op.condition < 14 && !passes(op.condition, state_.cpsr))
                        state_.set_pc(pc + (thumb ? 2 : 4));
                    else
                        execute(op, pc, thumb ? 2 : 4);
                }
            }
            void stop() override { stopped_ = true; }
            void step() override { run(1); }
            void save_context(thread_context& ctx) override { ctx = state_; }
            void load_context(const thread_context& ctx) override {
                state_ = ctx;
                if (!tagged_)
                    clear_instruction_cache();
            }
            void set_asid(std::uint32_t asid) override {
                if (asid_ != asid) {
                    asid_ = asid;
                    ++page_gen_;
                }
                tagged_ = true;
            }
            void clear_instruction_cache() override {
                recent_.fill(nullptr);
                pages_.clear();
                code_page_bloom_.fill(0);
                ++page_gen_;
                jit_.reset_all();
            }
            void imb_range(address addr, std::size_t size) override {
                jit_.invalidate_range(addr, size);
                if (pages_.empty())
                    return;
                const std::size_t eff_size = size ? size : 1u;
                const std::uint64_t end64 = static_cast<std::uint64_t>(addr) + static_cast<std::uint64_t>(eff_size) - 1ull;
                if (end64 >= 0x100000000ull || eff_size > 65536u) {
                    recent_.fill(nullptr);
                    pages_.clear();
                    code_page_bloom_.fill(0);
                    ++page_gen_;
                    return;
                }
                const std::uint32_t first_page = addr >> 12;
                const std::uint32_t last_page = static_cast<std::uint32_t>(end64) >> 12;
                recent_.fill(nullptr);
                for (auto it = pages_.begin(); it != pages_.end(); ) {
                    const std::uint32_t p = static_cast<std::uint32_t>((it->first >> 1) & 0xfffffu);
                    if (p >= first_page && p <= last_page)
                        it = pages_.erase(it);
                    else
                        ++it;
                }
                ++page_gen_;
            }
            void flush_tlb() override {
                static_assert(r12l1::TLB_INVALID_ADDR == 0xffffffffu);
                static_assert(std::is_trivially_copyable_v<fast_tlb_entry>);
                static_assert(std::is_trivially_copyable_v<exec_tlb_entry>);
                std::memset(js_.ftlb, 0xff, sizeof(js_.ftlb));
                std::memset(etlb_, 0xff, sizeof(etlb_));
            }
            void set_tlb_page(address addr, std::uint8_t* ptr, prot perm) override {
                const std::size_t idx = tlb_idx(addr);
                const auto normed = addr & ~4095u;
                auto* const base = ptr - (addr & 4095u);
                auto& fe = ftlb_[idx];
                fe.read_addr = (perm & prot_read) ? normed : r12l1::TLB_INVALID_ADDR;
                fe.write_addr = (perm & prot_write) ? normed : r12l1::TLB_INVALID_ADDR;
                fe.host_bias = reinterpret_cast<std::uintptr_t>(base) - static_cast<std::uintptr_t>(normed);
                auto& ee = etlb_[idx];
                ee.execute_addr = (perm & prot_exec) ? normed : r12l1::TLB_INVALID_ADDR;
                ee.host_base = base;
            }
            void dirty_tlb_page(address addr) override {
                const std::size_t idx = tlb_idx(addr);
                const auto normed = addr & ~4095u;
                auto& fe = ftlb_[idx];
                auto& ee = etlb_[idx];
                if (fe.read_addr == normed || fe.write_addr == normed || ee.execute_addr == normed) {
                    fe.read_addr = r12l1::TLB_INVALID_ADDR;
                    fe.write_addr = r12l1::TLB_INVALID_ADDR;
                    fe.host_bias = 0;
                    ee.execute_addr = r12l1::TLB_INVALID_ADDR;
                    ee.host_base = nullptr;
                }
                // Unconditionally invalidate JIT regions and cached Tier-0 code pages on this page
                // across all ASIDs, even if flush_tlb() already cleared etlb_ or ASID changed.
                const std::uint32_t page_num = addr >> 12;
                jit_.invalidate_page(page_num);
                if (!pages_.empty()) {
                    const std::uint32_t bbit = page_num & 65535u;
                    if ((code_page_bloom_[bbit >> 6] >> (bbit & 63u)) & 1ull) {
                        bool erased = false;
                        for (auto it = pages_.begin(); it != pages_.end(); ) {
                            if (static_cast<std::uint32_t>((it->first >> 1) & 0xfffffu) == page_num) {
                                it = pages_.erase(it);
                                erased = true;
                            } else {
                                ++it;
                            }
                        }
                        if (erased) {
                            recent_.fill(nullptr);
                            ++page_gen_;
                        }
                    }
                }
            }
            bool should_clear_old_memory_map() const override { return false; }
            std::uint32_t get_num_instruction_executed() override { return retired_; }
            std::uint32_t get_pc() override { return get_reg(15); }
            std::uint32_t get_lr() override { return get_reg(14); }
            std::uint32_t get_sp() override { return get_reg(13); }
            void set_pc(std::uint32_t v) override { set_reg(15, v); }
            void set_lr(std::uint32_t v) override { set_reg(14, v); }
            void set_sp(std::uint32_t v) override { set_reg(13, v); }
            bool is_thumb_mode() override { return get_cpsr() & T; }
            std::uint32_t get_reg(std::size_t i) override { return state_.cpu_registers[i]; }
            void set_reg(std::size_t i, std::uint32_t v) override { state_.cpu_registers[i] = v; }
            std::uint32_t get_cpsr() override { return state_.cpsr; }
            void set_cpsr(std::uint32_t v) override { state_.cpsr = v; }
            std::uint32_t get_fpscr() override { return state_.fpscr; }
            void set_fpscr(std::uint32_t v) override { state_.fpscr = v; }
            std::uint32_t get_vfp(std::size_t i) override { return state_.fpu_registers[i]; }
            void set_vfp(std::size_t i, std::uint32_t v) override { state_.fpu_registers[i] = v; }
        };


        static void prescale_arm_op(arm_op& op) {
            using enum arm_code;
            switch (op.code) {
            case other: case data: case hint: case dual_multiply: case vfp_math: case vfp_fmstat:
            case word_loop_entry: case lut_loop_entry: case branch: case branch_local: case call: case call_local:
            case page_end: case widen_integer: case ldr_pc_literal: case svc:
                break;
            case mov_i: case movs_i: case ldr_pc_rel: case add_pc_imm: case mov_pc: case vmov_from: case vmov_to:
                op.d <<= 2;
                break;
            case write_flags: case bx: case blx: case ldr_pc_table: case mov_pc_r:
                op.b <<= 2;
                break;
            case vfp_load: case vfp_store: case ldm: case stm: case ldr_pc_reg: case ldr_pc_post:
            case cmp_i: case cmp_i_branch: case cmn_i: case tst_i: case tst_i_branch:
                op.a <<= 2;
                break;
            case mov_lsl: case mov_lsr: case movs_lsr: case movs_lsr_branch: case mov_asr: case clz:
                op.d <<= 2; op.b <<= 2;
                break;
            case mov_reg_shift:
                op.d <<= 2; op.b <<= 2; op.value <<= 2;
                break;
            case cmp_r: case cmp_branch: case cmp_asr: case tst_r: case sub_pc_lsl:
                op.a <<= 2; op.b <<= 2;
                break;
            case add_i: case sub_i: case rsb_i: case rsbs_i: case subs_i: case subs_i_branch:
            case adc_i: case adcs_i:
            case and_i: case ands_i: case orr_i: case eor_i:
            case ldr: case ldr_pair: case str: case ldrb: case strb:
            case ldr_pre: case str_pre: case ldrb_pre: case strb_pre:
            case ldr_post: case str_post: case ldrb_post: case strb_post:
            case ldrh: case ldrsh: case ldrsb: case strh:
            case ldrd: case strd: case ldrex:
            case vmov_pair_from: case vmov_pair_to:
                op.d <<= 2; op.a <<= 2;
                break;
            case mla: case smull: case umull: case str_pair:
            case orr_reg_shift: case alu_reg_shift:
                op.d <<= 2; op.a <<= 2; op.b <<= 2; op.value <<= 2;
                break;
            default:
                op.d <<= 2; op.a <<= 2; op.b <<= 2;
                break;
            }
        }

        bool interpreter::decode_arm_page_slot(code_page& slot, std::uint32_t base) {
            const auto& entry = etlb_[tlb_idx(base)];
            if (entry.execute_addr != base)
                return false;
            auto arm_ops = std::make_unique_for_overwrite<arm_op[]>(1025);
            for (unsigned i = 0; i < 1024; ++i) {
                std::uint32_t bits;
                std::memcpy(&bits, entry.host_base + 4 * i, 4);
                arm_ops[i] = decode_arm_page(bits);
                const auto branch = arm_ops[i];
                if (branch.code == arm_code::branch && branch.value > 0u - word_loop::capacity
                    && i >= 0u - branch.value) {
                    const auto start = i + branch.value;
                    if (auto loop = analyze_word_loop(arm_ops.get() + start, 1 - branch.value)) {
                        loop->first_prescaled = loop->body[0];
                        prescale_arm_op(loop->first_prescaled);
                        arm_ops[start].code = arm_code::word_loop_entry;
                        arm_ops[start].cond = 16;
                        arm_ops[start].value = static_cast<unsigned>(slot.loops.size());
                        slot.loops.push_back(*loop);
                    } else if (branch.cond == 1 && branch.value == static_cast<std::uint32_t>(-12)) {
                        if (auto lut = analyze_arm_lut_loop(arm_ops.get() + start)) {
                            lut->first_prescaled = arm_ops[start];
                            prescale_arm_op(lut->first_prescaled);
                            arm_ops[start].code = arm_code::lut_loop_entry;
                            arm_ops[start].cond = 17;
                            arm_ops[start].value = static_cast<unsigned>(slot.arm_lut_loops.size());
                            slot.arm_lut_loops.push_back(*lut);
                        }
                    }
                }
            }
            for (unsigned i = 0; i < 1024; ++i) {
                auto& op = arm_ops[i];
                if (op.code == arm_code::branch || op.code == arm_code::call) {
                    const auto target_idx = static_cast<std::int32_t>(i) + static_cast<std::int32_t>(op.value);
                    if (static_cast<std::uint32_t>(target_idx) < 1024u) {
                        op.code = (op.code == arm_code::call) ? arm_code::call_local : arm_code::branch_local;
                        op.value = static_cast<std::uint32_t>(target_idx);
                    }
                }
            }
            for (unsigned i = 1; i < 1024; ++i)
                fuse_arm(arm_ops[i - 1], arm_ops[i]);
            for (unsigned i = 0; i < 1024; ++i)
                prescale_arm_op(arm_ops[i]);
            for (unsigned i = 0; i + 2 < 1024; ++i)
                fuse_arm_block(arm_ops.get() + i, 1024 - i);
            arm_ops[1024] = { .code = arm_code::page_end, .cond = 14 };
            slot.arm_ops = std::move(arm_ops);
            return true;
        }

        void interpreter::run_arm_page(std::uint32_t budget) {
            const auto start = state_.get_pc();
            auto base = start & ~4095u;
            auto* slot_ptr = &lookup_page(base >> 12, false);
            if (!slot_ptr->arm_ops) [[unlikely]] {
                if (!decode_arm_page_slot(*slot_ptr, base))
                    return;
            }
            const auto* ops = slot_ptr->arm_ops.get();
            const auto* cur = ops + ((start & 4095) >> 2);
            auto pc_off = [&ops](const arm_op* p) -> std::uint32_t {
                static_assert(sizeof(arm_op) == 12);
                const auto diff = static_cast<std::uint32_t>(
                    reinterpret_cast<std::uintptr_t>(p) - reinterpret_cast<std::uintptr_t>(ops));
                return diff * 0xaaaaaaabu; // exact (diff / 12) * 4 since 3 * 0xaaaaaaab == 1 (mod 2^32)
            };
            auto& regs = state_.cpu_registers;
            auto* const regs_b = reinterpret_cast<std::uint8_t*>(regs.data());
            auto reg = [regs_b](std::uint32_t off) -> std::uint32_t& {
                return *reinterpret_cast<std::uint32_t*>(regs_b + off);
            };
            const auto* const ftlb = ftlb_;
            auto remaining = budget - retired_;
            auto flags = state_.cpsr;
            std::uint32_t jump_target = 0;
            auto ptr = [ftlb](unsigned addr, unsigned size, bool write) -> std::uint8_t* {
                const auto& entry = ftlb[tlb_idx(addr)];
                if (((addr + (size - 1)) & ~4095u) != (write ? entry.write_addr : entry.read_addr))
                    return nullptr;
                return reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(addr));
            };
            auto transfer = [ftlb]<bool write, bool byte>(unsigned addr, std::uint32_t& value) {
                const auto& entry = ftlb[tlb_idx(addr)];
                constexpr unsigned sz = byte ? 1 : 4;
                if (((addr + (sz - 1)) & ~4095u) != (write ? entry.write_addr : entry.read_addr))
                    return false;
                auto* p = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(addr));
                if constexpr (write && byte)
                    *p = static_cast<std::uint8_t>(value);
                else if constexpr (write)
                    std::memcpy(p, &value, 4);
                else if constexpr (byte)
                    value = *p;
                else
                    std::memcpy(&value, p, 4);
                return true;
            };
            const auto halfword = [ftlb, regs_b]<arm_code Code>(const arm_op& op) {
                using enum arm_code;
                constexpr bool indexed = Code == ldrh_index || Code == ldrsh_index || Code == ldrsb_index || Code == strh_index;
                constexpr bool store = Code == strh || Code == strh_index;
                constexpr bool sbyte = Code == ldrsb || Code == ldrsb_index;
                constexpr unsigned width = sbyte ? 1 : 2;
                const auto address = *reinterpret_cast<std::uint32_t*>(regs_b + op.a);
                const auto delta = indexed ? *reinterpret_cast<std::uint32_t*>(regs_b + op.b) : op.value;
                const auto updated = (indexed && (op.flags & 4u)) ? (address - delta) : (address + delta);
                const auto eff = (op.flags & 1u) ? address : updated;
                const auto& entry = ftlb[tlb_idx(eff)];
                if (((eff + (width - 1)) & ~4095u) != (store ? entry.write_addr : entry.read_addr))
                    return false;
                auto* p = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(eff));
                auto& dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.d);
                if constexpr (store) {
                    const auto value = static_cast<std::uint16_t>(dest);
                    std::memcpy(p, &value, sizeof(value));
                } else if constexpr (sbyte) {
                    dest = static_cast<std::int8_t>(*p);
                } else {
                    std::uint16_t value;
                    std::memcpy(&value, p, sizeof(value));
                    dest = (Code == ldrsh || Code == ldrsh_index) ? static_cast<std::int16_t>(value) : value;
                }
                if (op.flags & 2u)
                    *reinterpret_cast<std::uint32_t*>(regs_b + op.a) = updated;
                return true;
            };
            auto reg_shift = [](std::uint32_t v, unsigned st, unsigned n) -> std::uint32_t {
                switch (st) {
                case 0:
                    return n < 32 ? (v << n) : 0u;
                case 1:
                    return n < 32 ? (v >> n) : 0u;
                case 2:
                    return static_cast<std::uint32_t>(static_cast<std::int32_t>(v) >> (n < 32 ? n : 31u));
                default:
                    return std::rotr(v, static_cast<int>(n & 31u));
                }
            };
            const auto multiply_long = [regs_b](const arm_op& op) {
                const auto left = static_cast<std::int32_t>(*reinterpret_cast<std::uint32_t*>(regs_b + op.b));
                const auto right = static_cast<std::int32_t>(*reinterpret_cast<std::uint32_t*>(regs_b + op.value));
                const auto product = static_cast<std::uint64_t>(std::int64_t(left) * right);
                *reinterpret_cast<std::uint32_t*>(regs_b + op.d) = static_cast<std::uint32_t>(product);
                *reinterpret_cast<std::uint32_t*>(regs_b + op.a) = static_cast<std::uint32_t>(product >> 32);
            };
            const auto arithmetic = [regs_b, &multiply_long]<arm_code Code>(const arm_op& op) {
                using enum arm_code;
                auto& dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.d);
                if constexpr (Code == add_i)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.a) + op.value;
                else if constexpr (Code == add_lsl)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.a)
                        + (*reinterpret_cast<std::uint32_t*>(regs_b + op.b) << op.shift);
                else if constexpr (Code == orr_lsl)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.a)
                        | (*reinterpret_cast<std::uint32_t*>(regs_b + op.b) << op.shift);
                else if constexpr (Code == orr_lsr)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.a)
                        | (*reinterpret_cast<std::uint32_t*>(regs_b + op.b) >> op.shift);
                else if constexpr (Code == and_i)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.a) & op.value;
                else if constexpr (Code == mov_lsl)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.b) << op.shift;
                else if constexpr (Code == mov_lsr)
                    dest = *reinterpret_cast<std::uint32_t*>(regs_b + op.b) >> op.shift;
                else {
                    static_assert(Code == smull);
                    multiply_long(op);
                }
            };
            const auto run_block = [&]<arm_code First, arm_code... Rest>() {
                using enum arm_code;
                unsigned completed = 0;
                const auto step = [&]<arm_code Code>() {
                    const auto& op = cur[completed];
                    if constexpr (Code == ldrh_index || Code == strh_index || Code == strh) {
                        if (!halfword.template operator()<Code>(op))
                            return false;
                    } else if constexpr (Code == ldr) {
                        if (!transfer.template operator()<false, false>(reg(op.a) + op.value, reg(op.d)))
                            return false;
                    } else if constexpr (Code == data) {
                        auto tmp_flags = flags;
                        data_processing(op.value, regs, tmp_flags,
                            base + pc_off(cur) + 4u * completed, 4);
                        flags = tmp_flags;
                    } else {
                        arithmetic.template operator()<Code>(op);
                    }
                    ++completed;
                    return true;
                };
                // Leave PC and the budget at the first instruction needing the slow path.
                const bool success = step.template operator()<First>()
                    && (remaining < 1 + sizeof...(Rest) || (step.template operator()<Rest>() && ...));
                const auto skipped = success ? completed - 1 : completed;
                cur += skipped;
                remaining -= skipped;
                return success;
            };
            auto should_handoff_arm = [&](const arm_op* target_cur, std::uint32_t target_pc, bool backward) -> bool {
                if (!jit_.enabled() || remaining < 32u)
                    return false;
                if (target_cur && (target_cur->cond == 16 || target_cur->cond == 17))
                    return false;
                if (jit_.lookup_l1(target_pc, false, asid_) != 0)
                    return true;
                return backward && !jit_.is_rejected(target_pc, false, asid_) && jit_.bump_hot(target_pc, false, 16u);
            };
            while (remaining) {
                const auto* decoded = cur;
                if (decoded->cond != 14) [[unlikely]] {
                    if (decoded->cond == 16) {
                        const auto& loop = slot_ptr->loops[decoded->value];
                        if (const auto iterations = run_word_loop(loop, regs, remaining, ptr)) {
                            const auto left = regs[loop.reverse_compare ? loop.limit : loop.counter];
                            const auto right = regs[loop.reverse_compare ? loop.counter : loop.limit];
                            subtract(left, right, flags);
                            remaining -= iterations * loop.length;
                            if (regs[loop.counter] == regs[loop.limit])
                                cur += loop.length;
                            continue;
                        }
                        decoded = &loop.first_prescaled;
                    } else if (decoded->cond == 17) {
                        const auto& desc = slot_ptr->arm_lut_loops[decoded->value];
                        const auto cnt = regs[desc.r_cnt];
                        if (remaining >= 52 && cnt >= 4) {
                            const auto src_addr = regs[desc.r_src];
                            const auto dst_addr = regs[desc.r_dst];
                            const auto lut0_addr = regs[desc.r_lut0];
                            const auto lut1_addr = regs[desc.r_lut1];
                            const auto& s_e = ftlb[tlb_idx(src_addr)];
                            const auto& d_e = ftlb[tlb_idx(dst_addr)];
                            auto resolve_lut = [&](std::uint32_t addr, std::uint32_t span) -> const std::uint8_t* {
                                const auto p0 = addr & ~4095u;
                                const auto& e0 = ftlb[tlb_idx(addr)];
                                if (e0.read_addr != p0)
                                    return nullptr;
                                const auto base0 = e0.host_bias + static_cast<std::uintptr_t>(addr);
                                if (((addr + span - 1) & ~4095u) == p0)
                                    return reinterpret_cast<const std::uint8_t*>(base0);
                                const auto p1 = p0 + 4096u;
                                const auto& e1 = ftlb[tlb_idx(p1)];
                                if (e1.read_addr == p1 && e1.host_bias == e0.host_bias)
                                    return reinterpret_cast<const std::uint8_t*>(base0);
                                return nullptr;
                            };
                            const auto* lut0_p = resolve_lut(lut0_addr, 512u);
                            const auto* lut1_p = resolve_lut(lut1_addr, 1024u);
                            if (lut0_p && lut1_p && s_e.read_addr == (src_addr & ~4095u)
                                && d_e.write_addr == (dst_addr & ~4095u)) {
                                const unsigned max_s = (4096u - (src_addr & 4095u)) >> 1;
                                const unsigned max_d = (4096u - (dst_addr & 4095u)) >> 2;
                                const unsigned n = std::min({ remaining / 13u, cnt, max_s, max_d });
                                if (n >= 4) {
                                    const auto src_h = s_e.host_bias + static_cast<std::uintptr_t>(src_addr);
                                    const auto dst_h = d_e.host_bias + static_cast<std::uintptr_t>(dst_addr);
                                    const auto l0_h = reinterpret_cast<std::uintptr_t>(lut0_p);
                                    const auto l1_h = reinterpret_cast<std::uintptr_t>(lut1_p);
                                    const auto dst_end = dst_h + 4u * n;
                                    const bool alias = (dst_h < src_h + 2u * n && src_h < dst_end)
                                        || (dst_h < l0_h + 512u && l0_h < dst_end)
                                        || (dst_h < l1_h + 1024u && l1_h < dst_end);
                                    if (!alias) {
                                        const auto* sp = reinterpret_cast<const std::uint8_t*>(src_h);
                                        auto* dp = reinterpret_cast<std::uint8_t*>(dst_h);
                                        std::uint32_t prev = regs[desc.r_prev];
                                        std::uint32_t out = regs[desc.r_out];
                                        std::uint32_t lo_reg = regs[desc.r_lo];
                                        std::uint32_t px = 0;
                                        for (unsigned k = 0; k < n; ++k, sp += 2, dp += 4) {
                                            std::uint16_t raw;
                                            std::memcpy(&raw, sp, 2);
                                            px = raw;
                                            if (px != prev) {
                                                std::uint16_t l0;
                                                std::uint32_t l1;
                                                std::memcpy(&l0, lut0_p + ((px & 0xffu) << 1), 2);
                                                std::memcpy(&l1, lut1_p + ((px >> 8) << 2), 4);
                                                lo_reg = l0;
                                                out = l1 | l0;
                                                prev = px;
                                            }
                                            std::memcpy(dp, &out, 4);
                                        }
                                        regs[desc.r_src] = src_addr + 2u * n;
                                        regs[desc.r_dst] = dst_addr + 4u * n;
                                        const std::uint32_t new_cnt = cnt - n;
                                        regs[desc.r_cnt] = new_cnt;
                                        regs[desc.r_px] = px;
                                        regs[desc.r_prev] = prev;
                                        regs[desc.r_lo] = lo_reg;
                                        regs[desc.r_out] = out;
                                        subtract(new_cnt + 1u, 1u, flags);
                                        remaining -= n * 13u;
                                        if (new_cnt == 0)
                                            cur += 13;
                                        continue;
                                    }
                                }
                            }
                        }
                        decoded = &desc.first_prescaled;
                    } else if (decoded->cond < 14 && !passes(decoded->cond, flags))
                        goto advance_arm;
                }
                {
                const auto& op = *decoded;
                using enum arm_code;
#if defined(__GNUC__) && !defined(__EMSCRIPTEN__)
                // A label table avoids the jump-table base and offset arithmetic of the switch.
                // WebAssembly has no indirectbr, so Clang lowers computed goto into an extra
                // table load + state-machine branch; plain switch lowers to a direct br_table.
#define EKALYNX_HANDLER_ADDRESS(name) &&handle_##name,
                static const void* const handlers[] = { EKALYNX_ARM_CODES(EKALYNX_HANDLER_ADDRESS) };
#undef EKALYNX_HANDLER_ADDRESS
#define EKALYNX_CASE(name) \
    case name:             \
    handle_##name:
                goto *handlers[static_cast<unsigned>(op.code)];
#else
#define EKALYNX_CASE(name) case name:
#endif
                switch (op.code) {
#define EKALYNX_RUN_ARM_BLOCK(_, name, ...)              \
    EKALYNX_CASE(name)                                   \
        if (!run_block.template operator()<__VA_ARGS__>()) \
            goto done;                                   \
        break;
                EKALYNX_ARM_BLOCKS(EKALYNX_RUN_ARM_BLOCK, _)
#undef EKALYNX_RUN_ARM_BLOCK
                EKALYNX_CASE(data) {
                    auto tmp_flags = flags;
                    const auto next = data_processing(op.value, regs, tmp_flags,
                        base + pc_off(cur), 4);
                    flags = tmp_flags;
                    if (op.flags) [[unlikely]] {
                        jump_target = next;
                        goto do_jump_arm;
                    }
                    break;
                }
                EKALYNX_CASE(vfp_load)
                EKALYNX_CASE(vfp_store) {
                    const bool store = op.code == vfp_store;
                    const auto address = op.a == 60 ? base + pc_off(cur) + 8u : reg(op.a);
                    const auto updated = address + op.value;
                    const auto bytes = 4u * op.shift;
                    auto* memory = ptr(op.flags & 1 ? address : updated, bytes, store);
                    if (!memory)
                        goto done;
                    auto* words = state_.fpu_registers.data() + op.b;
                    if (store)
                        std::memcpy(memory, words, bytes);
                    else
                        std::memcpy(words, memory, bytes);
                    if (op.flags & 2)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(hint)
                    break;
                EKALYNX_CASE(dual_multiply) {
                    auto tmp_flags = flags;
                    ekalynx::dual_multiply(op.value, regs, tmp_flags);
                    flags = tmp_flags;
                    break;
                }
                EKALYNX_CASE(vfp_math)
                    execute_vfp_arithmetic(op.value);
                    break;
                EKALYNX_CASE(vfp_fmstat)
                    flags = (flags & 0x0fffffffu) | (state_.fpscr & 0xf0000000u);
                    break;
                EKALYNX_CASE(ldrex)
                    reg(op.d) = monitor_->exclusive_read32(this, reg(op.a));
                    break;
                EKALYNX_CASE(strex)
                    reg(op.d) = !monitor_->exclusive_write32(this, reg(op.a), reg(op.b));
                    break;
                EKALYNX_CASE(add_pc_imm)
                    reg(op.d) = base + pc_off(cur) + 8u + op.value;
                    break;
                EKALYNX_CASE(mov_pc)
                    reg(op.d) = base + pc_off(cur) + 8u;
                    break;
                EKALYNX_CASE(mov_pc_r) {
                    jump_target = reg(op.b) & ~3u;
                    goto do_jump_arm;
                }
                EKALYNX_CASE(sub_pc_lsl) {
                    const auto rhs = reg(op.b) << op.shift;
                    jump_target = (op.flags ? (reg(op.a) + rhs) : (reg(op.a) - rhs)) & ~3u;
                    goto do_jump_arm;
                }
                EKALYNX_CASE(movs_i) {
                    const auto result = op.value;
                    reg(op.d) = result;
                    flags = (flags & ~(N | Z)) | (result & N) | (result ? 0 : Z);
                    if (op.flags)
                        flags = (flags & ~C) | ((result & N) ? C : 0);
                    break;
                }
                EKALYNX_CASE(and_lsr)
                    reg(op.d) = reg(op.a) & (reg(op.b) >> op.shift);
                    break;
                EKALYNX_CASE(sub_lsr)
                    reg(op.d) = reg(op.a) - (reg(op.b) >> op.shift);
                    break;
                EKALYNX_CASE(sub_asr)
                    reg(op.d) = reg(op.a) - static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift);
                    break;
                EKALYNX_CASE(eor_asr)
                    reg(op.d) = reg(op.a) ^ static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift);
                    break;
                EKALYNX_CASE(bic_asr)
                    reg(op.d) = reg(op.a) & ~static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift);
                    break;
                EKALYNX_CASE(cmp_asr)
                    subtract(reg(op.a), static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift), flags);
                    break;
                EKALYNX_CASE(mov_reg_shift)
                    reg(op.d) = reg_shift(reg(op.b), op.flags, reg(op.value) & 255u);
                    break;
                EKALYNX_CASE(orr_reg_shift)
                    reg(op.d) = reg(op.a) | reg_shift(reg(op.b), op.flags, reg(op.value) & 255u);
                    break;
                EKALYNX_CASE(alu_reg_shift) {
                    const auto rhs = reg_shift(reg(op.b), op.flags & 3u, reg(op.value) & 255u);
                    const auto lhs = reg(op.a);
                    switch (op.flags >> 2) {
                    case 0:
                        reg(op.d) = lhs & rhs;
                        break;
                    case 1:
                        reg(op.d) = lhs ^ rhs;
                        break;
                    case 2:
                        reg(op.d) = lhs - rhs;
                        break;
                    case 4:
                        reg(op.d) = lhs + rhs;
                        break;
                    default:
                        reg(op.d) = lhs & ~rhs;
                        break;
                    }
                    break;
                }
                EKALYNX_CASE(write_flags)
                    flags = (flags & ~op.value) | (reg(op.b) & op.value);
                    break;
                EKALYNX_CASE(vmov_from)
                    reg(op.d) = state_.fpu_registers[op.value];
                    break;
                EKALYNX_CASE(vmov_to)
                    state_.fpu_registers[op.value] = reg(op.d);
                    break;
                EKALYNX_CASE(vmov_pair_from)
                    reg(op.d) = state_.fpu_registers[op.value];
                    reg(op.a) = state_.fpu_registers[op.value + 1];
                    break;
                EKALYNX_CASE(vmov_pair_to)
                    state_.fpu_registers[op.value] = reg(op.d);
                    state_.fpu_registers[op.value + 1] = reg(op.a);
                    break;
                EKALYNX_CASE(widen_integer)
                    convert_integer_to_double(state_.fpu_registers, op.value, op.b, op.flags);
                    break;
                EKALYNX_CASE(page_end)
                    goto done;
                EKALYNX_CASE(svc) {
                    const auto next_pc = base + pc_off(cur) + 4u;
                    --remaining;
                    retired_ = budget - remaining;
                    state_.cpsr = flags;
                    regs[15] = next_pc;
                    const auto gen = page_gen_;
                    system_call_handler(op.value);
                    monitor_->clear_exclusive();
                    if (stopped_.load(std::memory_order_relaxed) || !remaining)
                        return;
                    flags = state_.cpsr;
                    if (flags & (T | 0x200u))
                        return;
                    const auto target = regs[15];
                    if (jit_.enabled() && remaining >= 32u) {
                        if (jit_.lookup_l1(target, false, asid_) != 0)
                            return;
                    }
                    if (target == next_pc && page_gen_ == gen) [[likely]] {
                        ++cur;
                        continue;
                    }
                    if ((target & 3u) || page_gen_ != gen)
                        return;
                    const auto next_base = target & ~4095u;
                    if (next_base == base) {
                        cur = ops + ((target - base) >> 2);
                        continue;
                    }
                    auto& next_slot = lookup_page(next_base >> 12, false);
                    if (!next_slot.arm_ops) [[unlikely]]
                        return;
                    base = next_base;
                    slot_ptr = &next_slot;
                    ops = next_slot.arm_ops.get();
                    cur = ops + ((target - base) >> 2);
                    continue;
                }
                EKALYNX_CASE(word_loop_entry)
                EKALYNX_CASE(lut_loop_entry)
                EKALYNX_CASE(other) {
                    const auto pc = base + pc_off(cur);
                    retired_ = budget - remaining + 1;
                    state_.cpsr = flags;
                    state_.set_pc(pc);
                    execute({ op.value, op.generic, op.cond }, pc, 4);
                    return;
                }
                EKALYNX_CASE(add_i)
                    reg(op.d) = reg(op.a) + op.value;
                    break;
                EKALYNX_CASE(sub_i)
                    reg(op.d) = reg(op.a) - op.value;
                    break;
                EKALYNX_CASE(sub_lsl)
                    reg(op.d) = reg(op.a) - (reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(mul)
                    reg(op.d) = reg(op.a) * reg(op.b);
                    break;
                EKALYNX_CASE(mla)
                    reg(op.d) = reg(op.a) * reg(op.b) + reg(op.value);
                    break;
                EKALYNX_CASE(smull)
                    multiply_long(op);
                    break;
                EKALYNX_CASE(umull) {
                    const auto product = std::uint64_t(reg(op.b)) * reg(op.value);
                    reg(op.d) = static_cast<std::uint32_t>(product);
                    reg(op.a) = static_cast<std::uint32_t>(product >> 32);
                    break;
                }
                EKALYNX_CASE(clz)
                    reg(op.d) = static_cast<std::uint32_t>(std::countl_zero(reg(op.b)));
                    break;
                EKALYNX_CASE(adc_r)
                    reg(op.d) = reg(op.a) + reg(op.b) + ((flags & C) != 0);
                    break;
                EKALYNX_CASE(adc_i)
                    reg(op.d) = reg(op.a) + op.value + ((flags & C) != 0);
                    break;
                EKALYNX_CASE(adcs_i)
                EKALYNX_CASE(adcs_lsl)
                EKALYNX_CASE(sbcs_r) {
                    const auto lhs = reg(op.a);
                    const auto rhs = op.code == adcs_i ? op.value
                        : op.code == sbcs_r ? ~reg(op.b)
                                            : (reg(op.b) << op.shift);
                    const auto sum = std::uint64_t(lhs) + rhs + ((flags & C) != 0);
                    const auto result = static_cast<std::uint32_t>(sum);
                    reg(op.d) = result;
                    flags = (flags & 0x0fffffffu) | (result & N) | (result ? 0 : Z) | ((sum >> 32) ? C : 0)
                        | ((~(lhs ^ rhs) & (lhs ^ result)) >> 31 ? V : 0);
                    break;
                }
                EKALYNX_CASE(sbc_r)
                    reg(op.d) = reg(op.a) - reg(op.b) - ((flags & C) == 0);
                    break;
                EKALYNX_CASE(adds_r)
                EKALYNX_CASE(adds_adc) {
                    reg(op.d) = add_flags(reg(op.a), reg(op.b) << op.shift, flags);
                    if (op.code == adds_adc && remaining > 1) {
                        const auto& next = *(++cur);
                        --remaining;
                        reg(next.d) = reg(next.a) + reg(next.b) + ((flags & C) != 0);
                    }
                    break;
                }
                EKALYNX_CASE(subs_r)
                EKALYNX_CASE(subs_sbc) {
                    reg(op.d) = subtract(reg(op.a), reg(op.b) << op.shift, flags);
                    if (op.code == subs_sbc && remaining > 1) {
                        const auto& next = *(++cur);
                        --remaining;
                        reg(next.d) = reg(next.a) - reg(next.b) - ((flags & C) == 0);
                    }
                    break;
                }
                EKALYNX_CASE(add_lsl)
                    reg(op.d) = reg(op.a) + (reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(add_lsr)
                    reg(op.d) = reg(op.a) + (reg(op.b) >> op.shift);
                    break;
                EKALYNX_CASE(add_asr)
                    reg(op.d) = reg(op.a) + static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift);
                    break;
                EKALYNX_CASE(orr_lsl)
                    reg(op.d) = reg(op.a) | (reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(orr_lsr)
                    reg(op.d) = reg(op.a) | (reg(op.b) >> op.shift);
                    break;
                EKALYNX_CASE(orr_asr)
                    reg(op.d) = reg(op.a) | static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(op.b)) >> op.shift);
                    break;
                EKALYNX_CASE(subs_i)
                EKALYNX_CASE(subs_i_branch) {
                    reg(op.d) = subtract(reg(op.a), op.value, flags);
                    if (op.code == subs_i_branch)
                        goto do_fused_branch;
                    break;
                }
                EKALYNX_CASE(mov_i)
                    reg(op.d) = op.value;
                    break;
                EKALYNX_CASE(mov_lsl)
                    reg(op.d) = reg(op.b) << op.shift;
                    break;
                EKALYNX_CASE(mov_asr)
                    reg(op.d) = static_cast<std::int32_t>(reg(op.b)) >> op.shift;
                    break;
                EKALYNX_CASE(mov_lsr)
                    reg(op.d) = reg(op.b) >> op.shift;
                    break;
                EKALYNX_CASE(movs_lsr)
                EKALYNX_CASE(movs_lsr_branch) {
                    const auto val = reg(op.b);
                    const auto result = val >> op.shift;
                    reg(op.d) = result;
                    flags = (flags & ~(N | Z | C)) | (result & N) | (result ? 0 : Z)
                        | (((val >> (op.shift - 1)) & 1) ? C : 0);
                    if (op.code == movs_lsr_branch)
                        goto do_fused_branch;
                    break;
                }
                EKALYNX_CASE(rsbs_i)
                    reg(op.d) = subtract(op.value, reg(op.a), flags);
                    break;
                EKALYNX_CASE(rsbs_lsr)
                    reg(op.d) = subtract(reg(op.b) >> op.shift, reg(op.a), flags);
                    break;
                EKALYNX_CASE(cmn_i)
                    add_flags(reg(op.a), op.value, flags);
                    break;
                EKALYNX_CASE(cmp_branch)
                EKALYNX_CASE(cmp_r) {
                    subtract(reg(op.a), reg(op.b), flags);
                    if (op.code == cmp_branch)
                        goto do_fused_branch;
                    break;
                }
                EKALYNX_CASE(cmp_i_branch)
                EKALYNX_CASE(cmp_i) {
                    subtract(reg(op.a), op.value, flags);
                    if (op.code == cmp_i_branch)
                        goto do_fused_branch;
                    break;
                }
                EKALYNX_CASE(and_i)
                    reg(op.d) = reg(op.a) & op.value;
                    break;
                EKALYNX_CASE(orr_i)
                    reg(op.d) = reg(op.a) | op.value;
                    break;
                EKALYNX_CASE(eor_i)
                    reg(op.d) = reg(op.a) ^ op.value;
                    break;
                EKALYNX_CASE(and_lsl)
                    reg(op.d) = reg(op.a) & (reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(eor_lsl)
                    reg(op.d) = reg(op.a) ^ (reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(bic_lsl)
                    reg(op.d) = reg(op.a) & ~(reg(op.b) << op.shift);
                    break;
                EKALYNX_CASE(rsb_i)
                    reg(op.d) = op.value - reg(op.a);
                    break;
                EKALYNX_CASE(rsb_r)
                    reg(op.d) = (reg(op.b) << op.shift) - reg(op.a);
                    break;
                EKALYNX_CASE(tst_r) {
                    const auto result = reg(op.a) & reg(op.b);
                    flags = (flags & ~(N | Z)) | (result & N) | (result ? 0 : Z);
                    break;
                }
                EKALYNX_CASE(tst_i)
                EKALYNX_CASE(tst_i_branch)
                EKALYNX_CASE(ands_i) {
                    const auto result = reg(op.a) & op.value;
                    if (op.code == ands_i)
                        reg(op.d) = result;
                    flags = (flags & ~(N | Z)) | (result & N) | (result ? 0 : Z);
                    if (op.flags)
                        flags = (flags & ~C) | ((op.value & N) ? C : 0);
                    if (op.code == tst_i_branch)
                        goto do_fused_branch;
                    break;
                }
                EKALYNX_CASE(call_local)
                    regs[14] = base + pc_off(cur) + 4u;
                    [[fallthrough]];
                EKALYNX_CASE(branch_local) {
                    const auto* target_cur = ops + op.value;
                    const bool backward = target_cur <= cur;
                    cur = target_cur;
                    --remaining;
                    if (should_handoff_arm(cur, base + 4u * op.value, backward))
                        goto done;
                    continue;
                }
                EKALYNX_CASE(call)
                    regs[14] = base + pc_off(cur) + 4u;
                    [[fallthrough]];
                EKALYNX_CASE(branch) {
                    jump_target = base + pc_off(cur) + 4u * op.value;
                    goto do_jump_arm;
                }
                EKALYNX_CASE(ldr_pc_rel) {
                    if (!transfer.template operator()<false, false>(
                            base + pc_off(cur) + op.value, reg(op.d)))
                        goto done;
                    break;
                }
                EKALYNX_CASE(blx)
                EKALYNX_CASE(bx)
                EKALYNX_CASE(ldr_pc_reg)
                EKALYNX_CASE(ldr_pc_post)
                EKALYNX_CASE(ldr_pc_literal)
                EKALYNX_CASE(ldr_pc_table) {
                    std::uint32_t target = 0;
                    if (op.code == ldr_pc_reg) {
                        if (!transfer.template operator()<false, false>(reg(op.a) + op.value, target))
                            goto done;
                    } else if (op.code == ldr_pc_post) {
                        const auto addr = reg(op.a);
                        if (!transfer.template operator()<false, false>(addr, target))
                            goto done;
                        reg(op.a) = addr + op.value;
                    } else if (op.code == ldr_pc_literal) {
                        if (!transfer.template operator()<false, false>(
                                base + pc_off(cur) + op.value, target))
                            goto done;
                    } else if (op.code == ldr_pc_table) {
                        const auto offset = 8 + (reg(op.b) << op.shift);
                        if (!transfer.template operator()<false, false>(
                                base + pc_off(cur) + offset, target))
                            goto done;
                    } else {
                        target = reg(op.b);
                    }
                    if (op.code == blx)
                        regs[14] = base + pc_off(cur) + 4u;
                    if (target & 1) {
                        retired_ = budget - remaining + 1;
                        state_.cpsr = flags | T;
                        state_.set_pc(target & ~1u);
                        return;
                    }
                    jump_target = target & ~3u;
                    goto do_jump_arm;
                }
                EKALYNX_CASE(ldr_pair)
                EKALYNX_CASE(ldr) {
                    const auto updated = reg(op.a) + op.value;
                    if (!transfer.template operator()<false, false>(updated, reg(op.d)))
                        goto done;
                    if (op.code == ldr_pair && remaining > 1) {
                        const auto& second = *(++cur);
                        --remaining;
                        if (!transfer.template operator()<false, false>(reg(second.a) + second.value, reg(second.d)))
                            goto done;
                    }
                    break;
                }
                EKALYNX_CASE(str) {
                    if (!transfer.template operator()<true, false>(reg(op.a) + op.value, reg(op.d)))
                        goto done;
                    break;
                }
                EKALYNX_CASE(ldrb) {
                    if (!transfer.template operator()<false, true>(reg(op.a) + op.value, reg(op.d)))
                        goto done;
                    break;
                }
                EKALYNX_CASE(strb) {
                    if (!transfer.template operator()<true, true>(reg(op.a) + op.value, reg(op.d)))
                        goto done;
                    break;
                }
                EKALYNX_CASE(ldr_pre) {
                    const auto updated = reg(op.a) + op.value;
                    if (!transfer.template operator()<false, false>(updated, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(str_pre) {
                    const auto updated = reg(op.a) + op.value;
                    if (!transfer.template operator()<true, false>(updated, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldrb_pre) {
                    const auto updated = reg(op.a) + op.value;
                    if (!transfer.template operator()<false, true>(updated, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(strb_pre) {
                    const auto updated = reg(op.a) + op.value;
                    if (!transfer.template operator()<true, true>(updated, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldrh)
                    if (!halfword.template operator()<ldrh>(op))
                        goto done;
                    break;
                EKALYNX_CASE(ldrsh)
                    if (!halfword.template operator()<ldrsh>(op))
                        goto done;
                    break;
                EKALYNX_CASE(ldrsb)
                    if (!halfword.template operator()<ldrsb>(op))
                        goto done;
                    break;
                EKALYNX_CASE(strh)
                    if (!halfword.template operator()<strh>(op))
                        goto done;
                    break;
                EKALYNX_CASE(ldrh_index)
                    if (!halfword.template operator()<ldrh_index>(op))
                        goto done;
                    break;
                EKALYNX_CASE(ldrsh_index)
                    if (!halfword.template operator()<ldrsh_index>(op))
                        goto done;
                    break;
                EKALYNX_CASE(ldrsb_index)
                    if (!halfword.template operator()<ldrsb_index>(op))
                        goto done;
                    break;
                EKALYNX_CASE(strh_index)
                    if (!halfword.template operator()<strh_index>(op))
                        goto done;
                    break;
                EKALYNX_CASE(transfer_index_ex) {
                    const auto base_addr = reg(op.a);
                    const auto raw = reg(op.b);
                    const auto st = op.flags & 3u;
                    const std::uint32_t off = st == 0 ? (raw << op.shift)
                        : st == 1                     ? (raw >> op.shift)
                                                      : static_cast<std::uint32_t>(static_cast<std::int32_t>(raw) >> op.shift);
                    const auto updated = (op.flags & 4u) ? (base_addr - off) : (base_addr + off);
                    const auto eff = (op.flags & 8u) ? base_addr : updated;
                    bool ok;
                    if (op.flags & 64u) {
                        ok = (op.flags & 32u) ? transfer.template operator()<false, true>(eff, reg(op.d))
                                              : transfer.template operator()<false, false>(eff, reg(op.d));
                    } else {
                        ok = (op.flags & 32u) ? transfer.template operator()<true, true>(eff, reg(op.d))
                                              : transfer.template operator()<true, false>(eff, reg(op.d));
                    }
                    if (!ok)
                        goto done;
                    if (op.flags & 16u)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldrd)
                EKALYNX_CASE(strd) {
                    const bool store = op.code == strd;
                    const auto base_addr = reg(op.a);
                    const auto updated = base_addr + op.value;
                    const auto eff = (op.flags & 1u) ? base_addr : updated;
                    auto* p = ptr(eff, 8, store);
                    if (!p)
                        goto done;
                    if (store) {
                        std::memcpy(p, &reg(op.d), 4);
                        std::memcpy(p + 4, &reg(op.d + 4), 4);
                    } else {
                        std::memcpy(&reg(op.d), p, 4);
                        std::memcpy(&reg(op.d + 4), p + 4, 4);
                    }
                    if (op.flags & 2u)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldrb_index) {
                    const auto updated = reg(op.a) + (reg(op.b) << op.shift);
                    if (!transfer.template operator()<false, true>(updated, reg(op.d)))
                        goto done;
                    if (op.flags)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(strb_index) {
                    const auto updated = reg(op.a) + (reg(op.b) << op.shift);
                    if (!transfer.template operator()<true, true>(updated, reg(op.d)))
                        goto done;
                    if (op.flags)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldr_index) {
                    const auto updated = reg(op.a) + (reg(op.b) << op.shift);
                    if (!transfer.template operator()<false, false>(updated, reg(op.d)))
                        goto done;
                    if (op.flags)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(str_pair) {
                    const auto updated = reg(op.a) + (reg(op.b) << op.shift);
                    if (remaining > 1) {
                        if (auto* dest = ptr(updated, 8, true)) {
                            const std::uint32_t pair[] = { reg(op.d), reg(op.value) };
                            std::memcpy(dest, pair, sizeof(pair));
                            reg(op.a) = updated;
                            ++cur;
                            --remaining;
                            break;
                        }
                    }
                    if (!transfer.template operator()<true, false>(updated, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(str_index) {
                    const auto updated = reg(op.a) + (reg(op.b) << op.shift);
                    if (!transfer.template operator()<true, false>(updated, reg(op.d)))
                        goto done;
                    if (op.flags)
                        reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldrb_post) {
                    const auto addr = reg(op.a);
                    const auto updated = addr + op.value;
                    if (!transfer.template operator()<false, true>(addr, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(strb_post) {
                    const auto addr = reg(op.a);
                    const auto updated = addr + op.value;
                    if (!transfer.template operator()<true, true>(addr, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldr_post) {
                    const auto addr = reg(op.a);
                    const auto updated = addr + op.value;
                    if (!transfer.template operator()<false, false>(addr, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(str_post) {
                    const auto addr = reg(op.a);
                    const auto updated = addr + op.value;
                    if (!transfer.template operator()<true, false>(addr, reg(op.d)))
                        goto done;
                    reg(op.a) = updated;
                    break;
                }
                EKALYNX_CASE(ldm)
                EKALYNX_CASE(stm) {
                    const bool store = op.code == stm;
                    const auto base_reg = reg(op.a);
                    const auto start_addr = base_reg + static_cast<std::int8_t>(op.flags);
                    const auto bytes = 4u * op.shift;
                    auto* p = ptr(start_addr, bytes, store);
                    if (p) [[likely]] {
                        if (store && (op.value & 0x8000))
                            regs[15] = base + pc_off(cur) + 8u;
                        for (auto mask = op.value; mask; mask &= mask - 1, p += 4) {
                            auto& r = regs[std::countr_zero(mask)];
                            if (store)
                                std::memcpy(p, &r, 4);
                            else
                                std::memcpy(&r, p, 4);
                        }
                    } else {
                        if ((start_addr & 3u) != 0)
                            goto done;
                        const auto page0 = start_addr & ~4095u;
                        const auto page1 = (start_addr + bytes - 4u) & ~4095u;
                        if (page1 != page0 + 4096u)
                            goto done;
                        const auto& e0 = ftlb[tlb_idx(page0)];
                        const auto& e1 = ftlb[tlb_idx(page1)];
                        if ((store ? e0.write_addr : e0.read_addr) != page0
                            || (store ? e1.write_addr : e1.read_addr) != page1)
                            goto done;
                        if (store && (op.value & 0x8000))
                            regs[15] = base + pc_off(cur) + 8u;
                        auto addr = start_addr;
                        for (auto mask = op.value; mask; mask &= mask - 1, addr += 4) {
                            auto& r = regs[std::countr_zero(mask)];
                            const auto bias = ((addr & ~4095u) == page0) ? e0.host_bias : e1.host_bias;
                            auto* wp = reinterpret_cast<std::uint8_t*>(bias + static_cast<std::uintptr_t>(addr));
                            if (store)
                                std::memcpy(wp, &r, 4);
                            else
                                std::memcpy(&r, wp, 4);
                        }
                    }
                    if (op.b)
                        reg(op.a) = base_reg + static_cast<std::int8_t>(op.b);
                    if (!store && (op.value & 0x8000)) {
                        const auto target = regs[15];
                        if (target & 1) {
                            retired_ = budget - remaining + 1;
                            state_.cpsr = flags | T;
                            state_.set_pc(target & ~1u);
                            return;
                        }
                        jump_target = target & ~3u;
                        goto do_jump_arm;
                    }
                    break;
                }
                default:
#if defined(_MSC_VER)
                    __assume(0);
#else
                    __builtin_unreachable();
#endif
                }
#undef EKALYNX_CASE
                }
            advance_arm:
                ++cur;
                --remaining;
                continue;
            do_fused_branch:
                if (remaining > 1) {
                    const auto& br = *(++cur);
                    --remaining;
                    if (passes(br.cond, flags)) {
                        if (br.code == arm_code::branch_local) {
                            const auto* target_cur = ops + br.value;
                            const bool backward = target_cur <= cur;
                            cur = target_cur;
                            --remaining;
                            if (should_handoff_arm(cur, base + 4u * br.value, backward))
                                goto done;
                            continue;
                        }
                        jump_target = base + pc_off(cur) + 4u * br.value;
                        goto do_jump_arm;
                    }
                }
                ++cur;
                --remaining;
                continue;
            do_jump_arm: {
                if (jit_.enabled() && remaining >= 32u) {
                    if (jit_.lookup_l1(jump_target, false, asid_) != 0
                        || (!jit_.is_rejected(jump_target, false, asid_) && jit_.bump_hot(jump_target, false, 1u))) {
                        retired_ = budget - remaining + 1;
                        state_.cpsr = flags;
                        state_.set_pc(jump_target);
                        return;
                    }
                }
                const auto next_base = jump_target & ~4095u;
                if (next_base == base) {
                    cur = ops + ((jump_target - base) >> 2);
                    --remaining;
                    continue;
                }
                auto& next_slot = lookup_page(next_base >> 12, false);
                if (!next_slot.arm_ops) [[unlikely]] {
                    retired_ = budget - remaining + 1;
                    state_.cpsr = flags;
                    state_.set_pc(jump_target);
                    return;
                }
                base = next_base;
                slot_ptr = &next_slot;
                ops = next_slot.arm_ops.get();
                cur = ops + ((jump_target - base) >> 2);
                --remaining;
            }
            }
        done:
            retired_ = budget - remaining;
            state_.cpsr = flags;
            state_.set_pc(base + pc_off(cur));
        }

        bool interpreter::decode_thumb_page_slot(code_page& slot, std::uint32_t base) {
            const auto& entry = etlb_[tlb_idx(base)];
            if (entry.execute_addr != base)
                return false;
            auto thumb_ops = std::make_unique_for_overwrite<thumb::op[]>(2048);
            for (unsigned i = 0; i < 2048; ++i) {
                std::uint16_t bits;
                std::memcpy(&bits, entry.host_base + 2 * i, sizeof(bits));
                thumb_ops[i] = thumb::decode(bits);
            }
            for (unsigned i = 0; i + 11 <= 2048; ++i) {
                thumb::lut_loop_desc desc {};
                if (slot.thumb_loops.size() < 255
                    && thumb::match_lut_loop(thumb_ops.get(), i, 2048, desc)) {
                    thumb_ops[i].kind = thumb::code::lut_loop;
                    thumb_ops[i].rhs = static_cast<std::uint8_t>(slot.thumb_loops.size());
                    slot.thumb_loops.push_back(desc);
                }
            }
            for (unsigned i = 1; i < 2048; ++i)
                thumb::fuse(thumb_ops[i - 1], thumb_ops[i]);
            slot.thumb_ops = std::move(thumb_ops);
            return true;
        }

        void interpreter::run_thumb_page(std::uint32_t budget) {
            const auto start = state_.get_pc();
            auto base = start & ~4095u;
            auto* slot_ptr = &lookup_page(base >> 12, true);
            if (!slot_ptr->thumb_ops) [[unlikely]] {
                if (!decode_thumb_page_slot(*slot_ptr, base))
                    return;
            }
            auto& regs = state_.cpu_registers;
            const auto* const ftlb = ftlb_;
            const auto* ops = slot_ptr->thumb_ops.get();
            unsigned index = (start & 4095) >> 1;
            // Keep an incoming N=Z=1 representable until a guest ALU operation replaces both flags.
            std::int64_t nz = (state_.cpsr & N ? -(1ll << 32) : 0) + !(state_.cpsr & Z);
            bool c = state_.cpsr & C, v = state_.cpsr & V;
            std::uint32_t jump_target = 0;
            auto transfer = [ftlb, &regs]<typename U, bool store>(address addr, unsigned dst) {
                const auto& entry = ftlb[tlb_idx(addr)];
                if (((addr + (sizeof(U) - 1)) & ~4095u) != (store ? entry.write_addr : entry.read_addr))
                    return false;
                auto* ptr = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(addr));
                U value;
                if constexpr (store) {
                    value = static_cast<U>(regs[dst]);
                    std::memcpy(ptr, &value, sizeof(U));
                } else {
                    std::memcpy(&value, ptr, sizeof(U));
                    regs[dst] = value;
                }
                return true;
            };
            auto remaining = budget - retired_;
            auto should_handoff_thumb = [&](std::uint32_t target_idx, std::uint32_t target_pc, bool backward) -> bool {
                if (!jit_.enabled() || remaining < 32u)
                    return false;
                if (target_idx < 2048u && ops[target_idx].kind == thumb::code::lut_loop)
                    return false;
                if (jit_.lookup_l1(target_pc, true, asid_) != 0)
                    return true;
                return backward && !jit_.is_rejected(target_pc, true, asid_) && jit_.bump_hot(target_pc, true, 16u);
            };
            while (index < 2048 && remaining) {
                const auto op = ops[index];
                using enum thumb::code;
                const unsigned rhs = op.rhs;
                std::uint32_t result;
                switch (op.kind) {
                case thumb::code::hint:
                    goto advance;
                case lut_loop: {
                    const auto& desc = slot_ptr->thumb_loops[rhs];
                    const auto cnt = regs[desc.r_cnt];
                    if (remaining >= 44 && cnt >= 4) {
                        const auto src_addr = regs[desc.r_src];
                        const auto dst_addr = regs[desc.r_dst];
                        const auto lut0_addr = regs[desc.r_lut0];
                        const auto lut1_addr = regs[desc.r_lut1];
                        const auto& s_e = ftlb[tlb_idx(src_addr)];
                        const auto& d_e = ftlb[tlb_idx(dst_addr)];
                        auto resolve_lut = [&](std::uint32_t addr, std::uint32_t span) -> const std::uint8_t* {
                            const auto p0 = addr & ~4095u;
                            const auto& e0 = ftlb[tlb_idx(addr)];
                            if (e0.read_addr != p0)
                                return nullptr;
                            const auto base0 = e0.host_bias + static_cast<std::uintptr_t>(addr);
                            if (((addr + span - 1) & ~4095u) == p0)
                                return reinterpret_cast<const std::uint8_t*>(base0);
                            const auto p1 = p0 + 4096u;
                            const auto& e1 = ftlb[tlb_idx(p1)];
                            if (e1.read_addr == p1 && e1.host_bias == e0.host_bias)
                                return reinterpret_cast<const std::uint8_t*>(base0);
                            return nullptr;
                        };
                        const std::uint32_t lut0_span = (255u << desc.sh_b) + 2u;
                        const std::uint32_t lut1_span = (255u << desc.sh_a) + 4u;
                        const auto* lut0_p = resolve_lut(lut0_addr, lut0_span);
                        const auto* lut1_p = resolve_lut(lut1_addr, lut1_span);
                        if (lut0_p && lut1_p && s_e.read_addr == (src_addr & ~4095u)
                            && d_e.write_addr == (dst_addr & ~4095u)) {
                            const unsigned max_s = (4096u - (src_addr & 4095u)) >> 1;
                            const unsigned max_d = (4096u - (dst_addr & 4095u)) >> 2;
                            const unsigned n = std::min({ remaining / 11u, cnt, max_s, max_d });
                            if (n >= 4) {
                                const auto src_h = s_e.host_bias + static_cast<std::uintptr_t>(src_addr);
                                const auto dst_h = d_e.host_bias + static_cast<std::uintptr_t>(dst_addr);
                                const auto l0_h = reinterpret_cast<std::uintptr_t>(lut0_p);
                                const auto l1_h = reinterpret_cast<std::uintptr_t>(lut1_p);
                                const auto dst_end = dst_h + 4u * n;
                                const bool alias = (dst_h < src_h + 2u * n && src_h < dst_end)
                                    || (dst_h < l0_h + lut0_span && l0_h < dst_end)
                                    || (dst_h < l1_h + lut1_span && l1_h < dst_end);
                                if (!alias) {
                                    const auto* sp = reinterpret_cast<const std::uint8_t*>(src_h);
                                    auto* dp = reinterpret_cast<std::uint8_t*>(dst_h);
                                    const unsigned off_a = desc.off_a, sh_a = desc.sh_a;
                                    const unsigned off_b = desc.off_b, sh_b = desc.sh_b;
                                    std::uint32_t last_a = 0, last_b = 0;
                                    for (unsigned k = 0; k < n; ++k, sp += 2, dp += 4) {
                                        std::uint16_t lo;
                                        std::uint32_t hi;
                                        std::memcpy(&lo, lut0_p + (std::uint32_t(sp[off_b]) << sh_b), 2);
                                        std::memcpy(&hi, lut1_p + (std::uint32_t(sp[off_a]) << sh_a), 4);
                                        const std::uint32_t px = lo | hi;
                                        std::memcpy(dp, &px, 4);
                                        last_a = hi;
                                        last_b = px;
                                    }
                                    regs[desc.r_src] = src_addr + 2u * n;
                                    regs[desc.r_dst] = dst_addr + 4u * n;
                                    const std::uint32_t new_cnt = cnt - n;
                                    const std::uint32_t prev_cnt = new_cnt + 1u;
                                    regs[desc.r_cnt] = new_cnt;
                                    if (desc.r_out == desc.r_b) {
                                        regs[desc.r_a] = last_a;
                                        regs[desc.r_b] = last_b;
                                    } else {
                                        regs[desc.r_b] = last_b; // note: r_out == r_a gets px, r_b gets lo
                                        regs[desc.r_a] = last_b;
                                        std::uint16_t last_lo;
                                        std::memcpy(&last_lo, lut0_p + (std::uint32_t((sp - 2)[off_b]) << sh_b), 2);
                                        regs[desc.r_b] = last_lo;
                                    }
                                    nz = static_cast<std::int32_t>(new_cnt);
                                    c = true;
                                    v = ((prev_cnt ^ 1u) & (prev_cnt ^ new_cnt)) >> 31;
                                    remaining -= n * 11u;
                                    continue;
                                }
                            }
                        }
                    }
                    // Fallback: execute original ldrb (and let ops[index+1] continue normally).
                    const auto& orig = desc.first_op;
                    if (!transfer.template operator()<std::uint8_t, false>(regs[orig.lhs] + orig.rhs, orig.dst))
                        goto done;
                    goto advance;
                }
                case sxth:
                    regs[op.dst] = static_cast<std::uint32_t>(static_cast<std::int16_t>(regs[op.lhs]));
                    goto advance;
                case sxtb:
                    regs[op.dst] = static_cast<std::uint32_t>(static_cast<std::int8_t>(regs[op.lhs]));
                    goto advance;
                case uxth:
                    regs[op.dst] = regs[op.lhs] & 0xffffu;
                    goto advance;
                case uxtb:
                    regs[op.dst] = regs[op.lhs] & 0xffu;
                    goto advance;
                case ldr_post: {
                    const auto addr = regs[op.lhs];
                    if (!transfer.template operator()<std::uint32_t, false>(addr, op.dst))
                        goto done;
                    regs[op.lhs] = addr + 4;
                    goto advance;
                }
                case str_post: {
                    const auto addr = regs[op.lhs];
                    if (!transfer.template operator()<std::uint32_t, true>(addr, op.dst))
                        goto done;
                    regs[op.lhs] = addr + 4;
                    goto advance;
                }
                case orr_str_post: {
                    const auto res = regs[op.lhs] | regs[rhs];
                    regs[op.dst] = res;
                    nz = static_cast<std::int32_t>(res);
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    const auto addr = regs[next.lhs];
                    if (!transfer.template operator()<std::uint32_t, true>(addr, next.dst))
                        goto done;
                    regs[next.lhs] = addr + 4;
                    goto advance;
                }
                case ldrb_lsl: {
                    if (!transfer.template operator()<std::uint8_t, false>(regs[op.lhs] + rhs, op.dst))
                        goto done;
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    const auto val = regs[next.lhs];
                    const auto shifted = val << next.rhs;
                    regs[next.dst] = shifted;
                    nz = static_cast<std::int32_t>(shifted);
                    c = (val >> (32 - next.rhs)) & 1;
                    goto advance;
                }
                case ldrh_ldr_r: {
                    if (!transfer.template operator()<std::uint16_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    if (!transfer.template operator()<std::uint32_t, false>(regs[next.lhs] + regs[next.rhs], next.dst))
                        goto done;
                    goto advance;
                }
                case load_pair:
                case load_move: {
                    if (!transfer.template operator()<std::uint32_t, false>(regs[op.lhs] + 4 * rhs, op.dst))
                        goto done;
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    if (op.kind == load_move) {
                        auto value = regs[next.lhs];
                        regs[next.dst] = value;
                        nz = static_cast<std::int32_t>(value);
                    } else if (!transfer.template operator()<std::uint32_t, false>(
                                   regs[next.lhs] + 4 * next.rhs, next.dst))
                        goto done;
                    goto advance;
                }
                case shift_load_half: {
                    const auto lhs = regs[op.lhs];
                    const auto shifted = lhs << rhs;
                    regs[op.dst] = shifted;
                    nz = static_cast<std::int32_t>(shifted);
                    c = (lhs >> (32 - rhs)) & 1;
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    if (!transfer.template operator()<std::uint16_t, false>(regs[next.lhs] + regs[next.rhs], next.dst))
                        goto done;
                    goto advance;
                }
                case store_add: {
                    if (!transfer.template operator()<std::uint32_t, true>(regs[op.lhs] + 4 * rhs, op.dst))
                        goto done;
                    if (remaining == 1)
                        goto advance;
                    const auto next = ops[++index];
                    --remaining;
                    const auto a = regs[next.lhs], b = regs[next.rhs];
                    const auto sum = a + b;
                    c = sum < a;
                    v = (~(a ^ b) & (a ^ sum)) >> 31;
                    regs[next.dst] = sum;
                    nz = static_cast<std::int32_t>(sum);
                    goto advance;
                }
                case mov_lsl: {
                    const auto lhs = regs[op.lhs];
                    result = lhs;
                    if (remaining > 1) {
                        const auto amount = ops[++index].rhs;
                        c = (lhs >> (32 - amount)) & 1;
                        result <<= amount;
                        --remaining;
                    }
                    break;
                }
                case sub_i_branch: {
                    const auto a = regs[op.lhs];
                    const auto res = a - rhs;
                    c = a >= rhs;
                    v = ((a ^ rhs) & (a ^ res)) >> 31;
                    regs[op.dst] = res;
                    nz = static_cast<std::int32_t>(res);
                    if (remaining > 1) {
                        const auto branch = ops[++index];
                        --remaining;
                        if (eval_thumb_cond(branch.dst, nz, c, v)) {
                            const auto next_idx = static_cast<std::int32_t>(index) + 2 + static_cast<std::int8_t>(branch.rhs);
                            --remaining;
                            if (static_cast<std::uint32_t>(next_idx) < 2048u) [[likely]] {
                                const bool backward = static_cast<unsigned>(next_idx) <= index;
                                index = static_cast<unsigned>(next_idx);
                                if (should_handoff_thumb(index, base + 2u * index, backward))
                                    goto done;
                                continue;
                            }
                            jump_target = base + static_cast<std::uint32_t>(next_idx * 2);
                            goto do_jump_thumb;
                        }
                    }
                    goto advance;
                }
                case cmp_i_branch: {
                    const auto a = regs[op.lhs];
                    const auto res = a - rhs;
                    c = a >= rhs;
                    v = ((a ^ rhs) & (a ^ res)) >> 31;
                    nz = static_cast<std::int32_t>(res);
                    if (remaining > 1) {
                        const auto branch = ops[++index];
                        --remaining;
                        if (eval_thumb_cond(branch.dst, nz, c, v)) {
                            const auto next_idx = static_cast<std::int32_t>(index) + 2 + static_cast<std::int8_t>(branch.rhs);
                            --remaining;
                            if (static_cast<std::uint32_t>(next_idx) < 2048u) [[likely]] {
                                const bool backward = static_cast<unsigned>(next_idx) <= index;
                                index = static_cast<unsigned>(next_idx);
                                if (should_handoff_thumb(index, base + 2u * index, backward))
                                    goto done;
                                continue;
                            }
                            jump_target = base + static_cast<std::uint32_t>(next_idx * 2);
                            goto do_jump_thumb;
                        }
                    }
                    goto advance;
                }
                case cmp_branch: {
                    const auto lhs = regs[op.lhs];
                    const auto right = regs[rhs];
                    result = lhs - right;
                    c = lhs >= right;
                    v = ((lhs ^ right) & (lhs ^ result)) >> 31;
                    nz = static_cast<std::int32_t>(result);
                    if (remaining > 1) {
                        const auto branch = ops[++index];
                        --remaining;
                        bool take;
                        switch (branch.dst >> 1) {
                        case 0:
                            take = static_cast<std::uint32_t>(nz) == 0;
                            break;
                        case 1:
                            take = c;
                            break;
                        case 2:
                            take = nz < 0;
                            break;
                        case 3:
                            take = v;
                            break;
                        case 4:
                            take = lhs > right;
                            break;
                        case 5:
                            take = static_cast<std::int32_t>(lhs) >= static_cast<std::int32_t>(right);
                            break;
                        default:
                            take = static_cast<std::int32_t>(lhs) > static_cast<std::int32_t>(right);
                            break;
                        }
                        if (take != bool(branch.dst & 1)) {
                            const auto next_idx = static_cast<std::int32_t>(index) + 2 + static_cast<std::int8_t>(branch.rhs);
                            --remaining;
                            if (static_cast<std::uint32_t>(next_idx) < 2048u) [[likely]] {
                                const bool backward = static_cast<unsigned>(next_idx) <= index;
                                index = static_cast<unsigned>(next_idx);
                                if (should_handoff_thumb(index, base + 2u * index, backward))
                                    goto done;
                                continue;
                            }
                            jump_target = base + static_cast<std::uint32_t>(next_idx * 2);
                            goto do_jump_thumb;
                        }
                    }
                    goto advance;
                }
                case mov_i:
                    result = rhs;
                    break;
                case lsl: {
                    const auto lhs = regs[op.lhs];
                    result = lhs << rhs;
                    if (rhs)
                        c = (lhs >> (32 - rhs)) & 1;
                    break;
                }
                case lsr:
                case asr: {
                    bool tmp_c = c;
                    result = shift(regs[op.lhs], op.kind == lsr ? 1 : 2, rhs, true, tmp_c);
                    c = tmp_c;
                    break;
                }
                case lsl_r:
                case lsr_r:
                case asr_r:
                case ror: {
                    bool tmp_c = c;
                    unsigned type = op.kind == ror ? 3 : static_cast<unsigned>(op.kind) - static_cast<unsigned>(lsl_r);
                    result = shift(regs[op.lhs], type, regs[rhs] & 255, false, tmp_c);
                    c = tmp_c;
                    break;
                }
                case add_i: {
                    const auto a = regs[op.lhs];
                    result = a + rhs;
                    c = result < a;
                    v = (~(a ^ rhs) & (a ^ result)) >> 31;
                    break;
                }
                case sub_i: {
                    const auto a = regs[op.lhs];
                    result = a - rhs;
                    c = a >= rhs;
                    v = ((a ^ rhs) & (a ^ result)) >> 31;
                    break;
                }
                case cmp_i: {
                    const auto a = regs[op.lhs];
                    const auto res = a - rhs;
                    c = a >= rhs;
                    v = ((a ^ rhs) & (a ^ res)) >> 31;
                    nz = static_cast<std::int32_t>(res);
                    goto advance;
                }
                case thumb::code::add: {
                    const auto a = regs[op.lhs], b = regs[rhs];
                    result = a + b;
                    c = result < a;
                    v = (~(a ^ b) & (a ^ result)) >> 31;
                    break;
                }
                case thumb::code::sub: {
                    const auto a = regs[op.lhs], b = regs[rhs];
                    result = a - b;
                    c = a >= b;
                    v = ((a ^ b) & (a ^ result)) >> 31;
                    break;
                }
                case cmp:
                case cmp_high: {
                    const auto a = regs[op.lhs], b = regs[rhs];
                    const auto res = a - b;
                    c = a >= b;
                    v = ((a ^ b) & (a ^ res)) >> 31;
                    nz = static_cast<std::int32_t>(res);
                    goto advance;
                }
                case adc: {
                    const auto lhs = regs[op.lhs];
                    const auto right = regs[rhs];
                    result = lhs + right + c;
                    c = result < lhs || (c && result == lhs);
                    v = (~(lhs ^ right) & (lhs ^ result)) >> 31;
                    break;
                }
                case sbc: {
                    const auto lhs = regs[op.lhs];
                    const auto right = regs[rhs];
                    result = lhs - right - !c;
                    c = lhs > right || (c && lhs == right);
                    v = ((lhs ^ right) & (lhs ^ result)) >> 31;
                    break;
                }
                case neg: {
                    const auto b = regs[rhs];
                    result = 0u - b;
                    c = 0u >= b;
                    v = (b & result) >> 31;
                    break;
                }
                case cmn: {
                    const auto a = regs[op.lhs], b = regs[rhs];
                    const auto res = a + b;
                    c = res < a;
                    v = (~(a ^ b) & (a ^ res)) >> 31;
                    nz = static_cast<std::int32_t>(res);
                    goto advance;
                }
                case mul:
                    result = regs[op.lhs] * regs[rhs];
                    break;
                case bit_and:
                    result = regs[op.lhs] & regs[rhs];
                    break;
                case tst:
                    nz = static_cast<std::int32_t>(regs[op.lhs] & regs[rhs]);
                    goto advance;
                case bit_xor:
                    result = regs[op.lhs] ^ regs[rhs];
                    break;
                case bit_or:
                    result = regs[op.lhs] | regs[rhs];
                    break;
                case mvn:
                    result = ~regs[rhs];
                    break;
                case bic:
                    result = regs[op.lhs] & ~regs[rhs];
                    break;
                case mov:
                    regs[op.dst] = regs[rhs];
                    goto advance;
                case add_high:
                    regs[op.dst] += regs[rhs];
                    goto advance;
                case adr:
                    regs[op.dst] = (op.lhs == 15 ? (base + 2 * index + 4) & ~3u : regs[op.lhs]) + 4 * rhs;
                    goto advance;
                case sp_add:
                    regs[13] += 4 * rhs;
                    goto advance;
                case sp_sub:
                    regs[13] -= 4 * rhs;
                    goto advance;
                case call_pair:
                case call_arm_pair: {
                    const auto pc = base + 2 * index;
                    const auto high = static_cast<std::int32_t>(((op.lhs << 8) | rhs) << 21) >> 21;
                    regs[14] = pc + 4 + (static_cast<std::uint32_t>(high) << 12);
                    if (remaining == 1)
                        goto advance;
                    const auto low = ops[index + 1];
                    const auto target = regs[14] + (((low.lhs << 8) | low.rhs) << 1);
                    regs[14] = (pc + 4) | 1;
                    remaining -= 2;
                    if (op.kind == call_arm_pair) {
                        jump_target = target & ~3u;
                        goto do_exchange_arm;
                    }
                    jump_target = target;
                    goto do_jump_thumb;
                }
                case call_hi:
                    regs[14] = base + 2 * index + 4 + (static_cast<std::uint32_t>((op.lhs << 8) | rhs) << 12);
                    if (op.lhs & 4)
                        regs[14] -= 1u << 23;
                    goto advance;
                case thumb::code::exchange:
                case call_exchange:
                case call_arm: {
                    const auto target = op.kind == call_arm ? (regs[14] + (((op.lhs << 8) | rhs) << 1)) & ~3u : regs[op.lhs];
                    if (op.kind != thumb::code::exchange)
                        regs[14] = (base + 2 * index + 2) | 1;
                    --remaining;
                    if (target & 1) {
                        jump_target = target & ~1u;
                        goto do_jump_thumb;
                    }
                    jump_target = target;
                    goto do_exchange_arm;
                }
                case call_lo: {
                    const auto target = regs[14] + (((op.lhs << 8) | rhs) << 1);
                    regs[14] = (base + 2 * index + 2) | 1;
                    --remaining;
                    jump_target = target;
                    goto do_jump_thumb;
                }
                case push_range:
                case pop_range: {
                    const bool load = op.kind == pop_range;
                    const auto lhs = regs[op.lhs];
                    const auto count = rhs >> 4, bytes = 4u * (count + op.dst);
                    const auto address = load ? lhs : lhs - bytes;
                    const auto& entry = ftlb[tlb_idx(address)];
                    if (((address + (bytes - 1)) & ~4095u) != (load ? entry.read_addr : entry.write_addr))
                        goto done;
                    auto* ptr = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(address));
                    auto* low = regs.data() + (rhs & 7);
                    regs[13] = load ? lhs + bytes : address;
                    if (load) {
                        transfer_low_registers<false>(ptr, low, count);
                        if (op.dst) {
                            std::uint32_t target;
                            std::memcpy(&target, ptr + count * 4, 4);
                            --remaining;
                            if (target & 1) {
                                jump_target = target & ~1u;
                                goto do_jump_thumb;
                            }
                            jump_target = target;
                            goto do_exchange_arm;
                        }
                    } else {
                        transfer_low_registers<true>(ptr, low, count);
                        if (op.dst)
                            std::memcpy(ptr + count * 4, &regs[14], 4);
                    }
                    goto advance;
                }
                case multi_load:
                case multi_store: {
                    const bool stack = op.lhs == 13;
                    const bool load = op.kind == multi_load;
                    const auto lhs = regs[op.lhs];
                    const unsigned mask = rhs | (op.dst << (load ? 15 : 14));
                    const auto bytes = 4u * std::popcount(mask);
                    const auto address = stack && !load ? lhs - bytes : lhs;
                    const auto& entry = ftlb[tlb_idx(address)];
                    if (((address + (bytes - 1)) & ~4095u) != (load ? entry.read_addr : entry.write_addr))
                        goto done;
                    auto* ptr = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(address));
                    regs[op.lhs] = stack && !load ? address : lhs + bytes;
                    for (auto pending = mask; pending; pending &= pending - 1, ptr += 4) {
                        const auto r = std::countr_zero(pending);
                        if (load)
                            std::memcpy(&regs[r], ptr, 4);
                        else
                            std::memcpy(ptr, &regs[r], 4);
                    }
                    if (load && (mask & 0x8000)) {
                        auto target = regs[15];
                        --remaining;
                        if (target & 1) {
                            jump_target = target & ~1u;
                            goto do_jump_thumb;
                        }
                        jump_target = target;
                        goto do_exchange_arm;
                    }
                    goto advance;
                }
                case branch_cond: {
                    if (eval_thumb_cond(op.dst, nz, c, v)) {
                        const auto next_idx = static_cast<std::int32_t>(index) + 2 + static_cast<std::int8_t>(rhs);
                        --remaining;
                        if (static_cast<std::uint32_t>(next_idx) < 2048u) [[likely]] {
                            const bool backward = static_cast<unsigned>(next_idx) <= index;
                            index = static_cast<unsigned>(next_idx);
                            if (should_handoff_thumb(index, base + 2u * index, backward))
                                goto done;
                            continue;
                        }
                        jump_target = base + static_cast<std::uint32_t>(next_idx * 2);
                        goto do_jump_thumb;
                    }
                    goto advance;
                }
                case branch: {
                    const auto next_idx = static_cast<std::int32_t>(index) + 2
                        + (static_cast<std::int32_t>(((op.lhs << 8) | rhs) << 21) >> 21);
                    --remaining;
                    if (static_cast<std::uint32_t>(next_idx) < 2048u) [[likely]] {
                        const bool backward = static_cast<unsigned>(next_idx) <= index;
                        index = static_cast<unsigned>(next_idx);
                        if (should_handoff_thumb(index, base + 2u * index, backward))
                            goto done;
                        continue;
                    }
                    jump_target = base + static_cast<std::uint32_t>(next_idx * 2);
                    goto do_jump_thumb;
                }
                case ldr_pc:
                    if (!transfer.template operator()<std::uint32_t, false>(((base + 2 * index + 4) & ~3u) + 4 * rhs, op.dst))
                        goto done;
                    goto advance;
                case ldr:
                    if (!transfer.template operator()<std::uint32_t, false>(regs[op.lhs] + 4 * rhs, op.dst))
                        goto done;
                    goto advance;
                case str:
                    if (!transfer.template operator()<std::uint32_t, true>(regs[op.lhs] + 4 * rhs, op.dst))
                        goto done;
                    goto advance;
                case ldrb:
                    if (!transfer.template operator()<std::uint8_t, false>(regs[op.lhs] + rhs, op.dst))
                        goto done;
                    goto advance;
                case strb:
                    if (!transfer.template operator()<std::uint8_t, true>(regs[op.lhs] + rhs, op.dst))
                        goto done;
                    goto advance;
                case ldrh:
                    if (!transfer.template operator()<std::uint16_t, false>(regs[op.lhs] + 2 * rhs, op.dst))
                        goto done;
                    goto advance;
                case strh:
                    if (!transfer.template operator()<std::uint16_t, true>(regs[op.lhs] + 2 * rhs, op.dst))
                        goto done;
                    goto advance;
                case ldr_r:
                    if (!transfer.template operator()<std::uint32_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case str_r:
                    if (!transfer.template operator()<std::uint32_t, true>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case ldrb_r:
                    if (!transfer.template operator()<std::uint8_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case strb_r:
                    if (!transfer.template operator()<std::uint8_t, true>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case ldrh_r:
                    if (!transfer.template operator()<std::uint16_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case strh_r:
                    if (!transfer.template operator()<std::uint16_t, true>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case ldrsb_r:
                    if (!transfer.template operator()<std::int8_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                case ldrsh_r:
                    if (!transfer.template operator()<std::int16_t, false>(regs[op.lhs] + regs[rhs], op.dst))
                        goto done;
                    goto advance;
                default:
                    goto done;
                }
                nz = static_cast<std::int32_t>(result);
                regs[op.dst] = result;
            advance:
                ++index;
                --remaining;
                continue;
            do_jump_thumb: {
                if (jit_.enabled() && remaining >= 32u) {
                    if (jit_.lookup_l1(jump_target, true, asid_) != 0
                        || (!jit_.is_rejected(jump_target, true, asid_) && jit_.bump_hot(jump_target, true, 1u))) {
                        base = jump_target & ~4095u;
                        index = (jump_target - base) >> 1;
                        goto done;
                    }
                }
                const auto next_base = jump_target & ~4095u;
                if (next_base == base) {
                    index = (jump_target - base) >> 1;
                    continue;
                }
                auto& next_slot = lookup_page(next_base >> 12, true);
                if (!next_slot.thumb_ops) [[unlikely]] {
                    base = next_base;
                    index = (jump_target - next_base) >> 1;
                    goto done;
                }
                base = next_base;
                slot_ptr = &next_slot;
                ops = next_slot.thumb_ops.get();
                index = (jump_target - base) >> 1;
            }
            }
        done:
            retired_ = budget - remaining;
            state_.set_pc(base + 2 * index);
            state_.cpsr = (state_.cpsr & ~(N | Z | C | V)) | (nz < 0 ? N : 0)
                | (static_cast<std::uint32_t>(nz) == 0 ? Z : 0) | (c ? C : 0) | (v ? V : 0);
            return;
        do_exchange_arm:
            retired_ = budget - remaining;
            state_.cpsr = (state_.cpsr & ~(N | Z | C | V)) | (nz < 0 ? N : 0)
                | (static_cast<std::uint32_t>(nz) == 0 ? Z : 0) | (c ? C : 0) | (v ? V : 0);
            this->exchange(jump_target);
        }

        void interpreter::execute(instruction op, std::uint32_t pc, unsigned size) {
            const auto bits = op.bits;
            const unsigned rn = bits >> 16 & 15, rd = bits >> 12 & 15, rm = bits & 15;
            auto& regs = state_.cpu_registers;
            const auto next = pc + size;
            auto reg = [&](unsigned index) { return index == 15 ? pc + 2 * size : regs[index]; };
            auto& flags = state_.cpsr;
            auto nz = [&](std::uint32_t value) { flags = (flags & ~(N | Z)) | (value & N) | (value ? 0 : Z); };
            switch (op.op) {
            case opcode::thumb_prefix:
                regs[14] = pc + 4 + (static_cast<std::uint32_t>(static_cast<std::int32_t>(bits << 21) >> 21) << 12);
                break;
            case opcode::thumb_call: {
                auto target = regs[14] + ((bits & 2047) << 1);
                regs[14] = next | 1;
                exchange((bits >> 11) == 31 ? target | 1 : target & ~3u);
                return;
            }
            case opcode::thumb_branch: {
                const auto off = (bits >> 11) == 28 ? static_cast<std::int32_t>(bits << 21) >> 20
                                                    : static_cast<std::int32_t>(bits << 24) >> 23;
                regs[15] = pc + 4 + off;
                return;
            }
            case opcode::branch: {
                auto target = pc + 8 + (static_cast<std::int32_t>(bits << 8) >> 6);
                if (op.condition == 15) {
                    regs[14] = next;
                    exchange(target | ((bits >> 23) & 2) | 1);
                } else {
                    if (bits & (1 << 24))
                        regs[14] = next;
                    regs[15] = target;
                }
                return;
            }
            case opcode::exchange: {
                const auto target = reg(rm);
                if ((bits & 0x30) == 0x30)
                    regs[14] = next | (size == 2);
                exchange(target);
                return;
            }
            case opcode::hint:
                break;
            case opcode::read_status:
                regs[rd] = flags;
                break;
            case opcode::write_flags: {
                const auto mask = user_status_mask(bits);
                const auto value = bits & (1u << 25) ? std::rotr(bits & 255u, int((bits >> 7) & 30)) : regs[rm];
                flags = (flags & ~mask) | (value & mask);
                break;
            }
            case opcode::barrier:
                std::atomic_thread_fence(std::memory_order_seq_cst);
                break;
            case opcode::feature_register:
                if ((bits & 0xf00) == 0xf00)
                    regs[rd] = 0; // The HLE kernel only initializes TPIDRURW.
                else if (rn == 0)
                    regs[rd] = arm11_fpsid;
                else
                    regs[rd] = rn == 7 ? arm11_mvfr0 : arm11_mvfr1;
                break;
            case opcode::swap: {
                const auto addr = regs[rn];
                const bool byte = bits & (1u << 22);
                if (!byte && (addr & 3)) {
                    exception_handler(exception_type_access_violation_read, addr);
                    stopped_ = true;
                    return;
                }
                const bool ok = byte
                    ? swap_memory(addr, static_cast<std::uint8_t>(regs[rm]), regs[rd], read_8bit, exclusive_write_8bit)
                    : swap_memory(addr, regs[rm], regs[rd], read_32bit, exclusive_write_32bit);
                if (!ok) {
                    stopped_ = true;
                    return;
                }
                break;
            }
            case opcode::dual_multiply:
                dual_multiply(bits, regs, flags);
                break;
            case opcode::multiply_accumulate_words: {
                const auto product = std::uint64_t(regs[rm]) * regs[(bits >> 8) & 15];
                const auto sum = product + regs[rd] + regs[rn];
                regs[rd] = static_cast<std::uint32_t>(sum);
                regs[rn] = static_cast<std::uint32_t>(sum >> 32);
                break;
            }
            case opcode::multiply_high: {
                const auto left = static_cast<std::int32_t>(regs[rm]);
                const auto right = static_cast<std::int32_t>(regs[(bits >> 8) & 15]);
                const auto product = static_cast<std::uint64_t>(std::int64_t(left) * right);
                const auto acc = (rd == 15 ? 0 : std::uint64_t(regs[rd])) << 32;
                const auto result = (bits & 64 ? acc - product : acc + product) + (bits & 32 ? 0x80000000u : 0u);
                regs[rn] = static_cast<std::uint32_t>(result >> 32);
                break;
            }
            case opcode::long_multiply: {
                const auto a = regs[rm], b = regs[bits >> 8 & 15];
                std::uint64_t value = bits & (1u << 22)
                    ? static_cast<std::uint64_t>(
                          std::int64_t(static_cast<std::int32_t>(a)) * static_cast<std::int32_t>(b))
                    : std::uint64_t(a) * b;
                if (bits & (1u << 21))
                    value += (std::uint64_t(regs[rn]) << 32) | regs[rd];
                regs[rd] = static_cast<std::uint32_t>(value);
                regs[rn] = static_cast<std::uint32_t>(value >> 32);
                if (bits & (1u << 20))
                    flags = (flags & ~(N | Z)) | (regs[rn] & N) | (value ? 0 : Z);
                break;
            }
            case opcode::breakpoint:
                exception_handler(exception_type_breakpoint, pc);
                if (stopped_ || state_.get_pc() != pc)
                    return;
                break;
            case opcode::reverse_bytes: {
                const auto value = regs[rm];
                if (!(bits & 128))
                    regs[rd] = std::rotl(value & 0xff00ff00, 8) | std::rotr(value & 0x00ff00ff, 8);
                else {
                    const auto halves = ((value & 0x00ff00ff) << 8) | ((value & 0xff00ff00) >> 8);
                    regs[rd] = bits & (1u << 22) ? static_cast<std::int16_t>(halves) : halves;
                }
                break;
            }
            case opcode::extend: {
                const auto value = std::rotr(regs[rm], int((bits >> 10) & 3) * 8);
                const auto base = rn == 15 ? 0u : regs[rn];
                const bool sign = !(bits & (1u << 22));
                auto byte = [sign](std::uint32_t v) -> std::uint32_t {
                    return sign ? static_cast<std::int8_t>(v) : static_cast<std::uint8_t>(v);
                };
                switch ((bits >> 20) & 3) {
                case 0:
                    regs[rd] = ((base + byte(value)) & 65535) | (((base >> 16) + byte(value >> 16)) << 16);
                    break;
                case 2:
                    regs[rd] = base + byte(value);
                    break;
                default:
                    regs[rd] = base + (sign ? static_cast<std::int16_t>(value) : static_cast<std::uint16_t>(value));
                    break;
                }
                break;
            }
            case opcode::set_endian:
                flags = (flags & ~0x200u) | (bits & 0x200u);
                break;
            case opcode::count_leading_zeros:
                regs[rd] = std::countl_zero(regs[rm]);
                break;
            case opcode::thread_id:
                if (bits & (1u << 20))
                    regs[rd] = state_.uprw;
                else
                    state_.uprw = regs[rd];
                break;
            case opcode::parallel_arithmetic:
                regs[rd] = parallel_arithmetic(bits, regs[rn], regs[rm], flags);
                break;
            case opcode::pack_halves: {
                const auto amount = (bits >> 7) & 31;
                if (bits & 64) {
                    const auto low = static_cast<std::int32_t>(regs[rm]) >> (amount ? amount : 31);
                    regs[rd] = (regs[rn] & 0xffff0000) | (low & 0xffff);
                } else {
                    regs[rd] = (regs[rn] & 0xffff) | ((regs[rm] << amount) & 0xffff0000);
                }
                break;
            }
            case opcode::saturate:
                regs[rd] = saturate_operand(bits, regs[rm], flags);
                break;
            case opcode::sum_byte_distances: {
                auto sum = rd == 15 ? 0 : regs[rd];
                const auto right = regs[(bits >> 8) & 15];
                for (unsigned offset = 0; offset < 32; offset += 8) {
                    const int a = (regs[rm] >> offset) & 255, b = (right >> offset) & 255;
                    sum += static_cast<unsigned>(std::abs(a - b));
                }
                regs[rn] = sum;
                break;
            }
            case opcode::select_bytes: {
                std::uint32_t mask = 0;
                for (unsigned i = 0; i < 4; ++i)
                    if (flags & (1u << (16 + i)))
                        mask |= 0xffu << (8 * i);
                regs[rd] = (regs[rn] & mask) | (regs[rm] & ~mask);
                break;
            }
            case opcode::signed_multiply:
                signed_multiply(bits, regs, flags);
                break;
            case opcode::saturating_add_sub: {
                auto right = static_cast<std::int32_t>(regs[rn]);
                if (bits & (1u << 22))
                    right = saturate_signed(std::int64_t(right) * 2, flags);
                const auto left = std::int64_t(static_cast<std::int32_t>(regs[rm]));
                regs[rd] = saturate_signed(bits & (1u << 21) ? left - right : left + right, flags);
                break;
            }
            case opcode::vfp_arithmetic:
                execute_vfp_arithmetic(bits);
                break;
            case opcode::vfp_move_double: {
                const unsigned first = vfp_move_pair(bits);
                if (bits & (1u << 20)) {
                    regs[rd] = state_.fpu_registers[first];
                    regs[rn] = state_.fpu_registers[first + 1];
                } else {
                    state_.fpu_registers[first] = regs[rd];
                    state_.fpu_registers[first + 1] = regs[rn];
                }
                break;
            }
            case opcode::vfp_int_to_double: {
                convert_integer_to_double(state_.fpu_registers, 2 * rd + ((bits & (1u << 22)) ? 32 : 0),
                    2 * rm + ((bits >> 5) & 1), bits & 128);
                break;
            }
            case opcode::vfp_move: {
                auto& single = state_.fpu_registers[vfp_move_word(bits)];
                if (bits & (1u << 20))
                    regs[rd] = single;
                else
                    single = regs[rd];
                break;
            }
            case opcode::vfp_status:
                if (!(bits & (1u << 20)))
                    state_.fpscr = regs[rd];
                else if (rd == 15)
                    flags = (flags & 0x0fffffffu) | (state_.fpscr & 0xf0000000u);
                else
                    regs[rd] = state_.fpscr;
                break;
            case opcode::vfp_multiple:
            case opcode::vfp_transfer: {
                const bool multiple = op.op == opcode::vfp_multiple;
                const bool load = bits & (1u << 20), wide = bits & (1u << 8);
                const unsigned high = (bits >> 22) & 1;
                const unsigned first = 2 * rd + (wide ? 32 * high : high);
                const auto offset = (bits & 255) * 4;
                const auto base = rn == 15 ? reg(rn) & ~3u : reg(rn);
                const auto updated = bits & (1u << 23) ? base + offset : base - offset;
                const auto addr = multiple && (bits & (1u << 23)) ? base : updated;
                const auto count = multiple ? vfp_payload_words(bits) : wide ? 2u : 1u;
                auto* words = state_.fpu_registers.data() + first;
                const auto& entry = ftlb_[tlb_idx(addr)];
                if (!(flags & 0x200) && (load ? entry.read_addr : entry.write_addr) == (addr & ~4095u)
                    && (addr & 4095) + count * 4 <= 4096) {
                    auto* host = reinterpret_cast<std::uint8_t*>(entry.host_bias + static_cast<std::uintptr_t>(addr));
                    if (load)
                        std::memcpy(words, host, 4 * count);
                    else
                        std::memcpy(host, words, 4 * count);
                } else {
                    for (unsigned i = 0; i < count; ++i) {
                        const auto lane = (wide && (flags & 0x200)) ? i ^ 1u : i;
                        if (load)
                            words[lane] = memory<std::uint32_t>(addr + 4 * i, true);
                        else
                            memory<std::uint32_t>(addr + 4 * i, false, words[lane]);
                    }
                }
                if (multiple && (bits & (1u << 21)))
                    regs[rn] = updated;
                break;
            }
            case opcode::clear_exclusive:
                monitor_->clear_exclusive();
                break;
            case opcode::exclusive_read: {
                const auto addr = regs[rn];
                switch ((bits >> 21) & 3) {
                case 0:
                    regs[rd] = data_order(monitor_->exclusive_read32(this, addr));
                    break;
                case 1: {
                    const auto value = monitor_->exclusive_read64(this, addr);
                    regs[rd] = data_order(static_cast<std::uint32_t>(value));
                    regs[rd + 1] = data_order(static_cast<std::uint32_t>(value >> 32));
                    break;
                }
                case 2:
                    regs[rd] = monitor_->exclusive_read8(this, addr);
                    break;
                case 3:
                    regs[rd] = data_order(monitor_->exclusive_read16(this, addr));
                    break;
                }
                break;
            }
            case opcode::exclusive_write: {
                const auto addr = regs[rn];
                bool success;
                switch ((bits >> 21) & 3) {
                case 0:
                    success = monitor_->exclusive_write32(this, addr, data_order(regs[rm]));
                    break;
                case 1:
                    success = monitor_->exclusive_write64(
                        this, addr, (std::uint64_t(data_order(regs[rm + 1])) << 32) | data_order(regs[rm]));
                    break;
                case 2:
                    success = monitor_->exclusive_write8(this, addr, static_cast<std::uint8_t>(regs[rm]));
                    break;
                default:
                    success = monitor_->exclusive_write16(this, addr, data_order(static_cast<std::uint16_t>(regs[rm])));
                    break;
                }
                regs[rd] = !success;
                break;
            }
            case opcode::supervisor:
                regs[15] = next;
                system_call_handler(bits & 0xffffff);
                monitor_->clear_exclusive();
                return;
            case opcode::data:
                regs[15] = data_processing(bits, regs, flags, pc, size);
                return;
            case opcode::multiply: {
                auto result = regs[rm] * regs[bits >> 8 & 15];
                if (bits & (1 << 21))
                    result += regs[rd];
                regs[rn] = result;
                if (bits & (1 << 20))
                    nz(result);
                break;
            }
            case opcode::double_transfer:
            case opcode::transfer:
            case opcode::half: {
                const bool half = op.op != opcode::transfer, load = bits & (1 << 20);
                const bool pre = bits & (1 << 24), wb = !pre || (bits & (1 << 21));
                std::uint32_t offset;
                if (half)
                    offset = bits & (1 << 22) ? ((bits >> 4) & 0xf0) | rm : regs[rm];
                else if (bits & (1 << 25)) {
                    bool carry = flags & C;
                    offset = shift(reg(rm), bits >> 5 & 3, bits >> 7 & 31, true, carry);
                } else
                    offset = bits & 4095;
                auto base = reg(rn);
                if (rn == 15 && size == 2)
                    base &= ~3u;
                const auto updated = bits & (1 << 23) ? base + offset : base - offset;
                const auto addr = pre ? updated : base;
                const auto value = reg(rd);
                if (wb)
                    regs[rn] = updated;
                if (op.op == opcode::double_transfer) {
                    if (bits & 32) {
                        memory<std::uint32_t>(addr, false, value);
                        memory<std::uint32_t>(addr + 4, false, regs[rd + 1]);
                    } else {
                        regs[rd] = memory<std::uint32_t>(addr, true);
                        regs[rd + 1] = memory<std::uint32_t>(addr + 4, true);
                    }
                    break;
                }
                std::uint32_t result;
                if (half && (bits & 0x60) == 0x40)
                    result = static_cast<std::int8_t>(memory<std::uint8_t>(addr, true));
                else if (half) {
                    auto h = memory<std::uint16_t>(addr, load, static_cast<std::uint16_t>(value));
                    result = bits & 0x40 ? static_cast<std::int16_t>(h) : h;
                } else if (bits & (1 << 22))
                    result = memory<std::uint8_t>(addr, load, static_cast<std::uint8_t>(value));
                else
                    result = memory<std::uint32_t>(addr, load, value);
                if (load) {
                    if (rd == 15) {
                        exchange(result);
                        return;
                    }
                    regs[rd] = result;
                }
                break;
            }
            case opcode::multiple: {
                const unsigned mask = bits & 0xffff;
                const auto bytes = std::popcount(mask) * 4;
                const auto base = regs[rn];
                const bool up = bits & (1 << 23), pre = bits & (1 << 24), load = bits & (1 << 20);
                auto addr = (up ? base : base - bytes) + (up == pre ? 4 : 0);
                const auto updated = up ? base + bytes : base - bytes;
                if (bits & (1 << 21))
                    regs[rn] = updated;
                for (auto pending = mask; pending; pending &= pending - 1) {
                    const unsigned index = std::countr_zero(pending);
                    const auto value = memory<std::uint32_t>(addr, load, index == rn ? base : reg(index));
                    if (load) {
                        if (index == 15) {
                            exchange(value);
                            return;
                        }
                        regs[index] = value;
                    }
                    addr += 4;
                }
                break;
            }
            case opcode::empty:
            case opcode::undefined:
                stopped_ = true;
                exception_handler(exception_type_undefined_inst, pc);
                return;
            }
            regs[15] = next;
        }
    }
    std::unique_ptr<core> make_ekalynx_interpreter(exclusive_monitor* monitor) {
        return std::make_unique<interpreter>(monitor);
    }
    std::unique_ptr<core> make_ekalynx_interpreter(exclusive_monitor* monitor, bool enable_jit, std::uint32_t hot_threshold) {
        return std::make_unique<interpreter>(monitor, enable_jit, hot_threshold);
    }
}
