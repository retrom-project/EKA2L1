// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include "decode.h"
#include "thumb.h"
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

namespace eka2l1::arm::ekalynx {
    inline constexpr std::uint32_t JIT_MAX_BBS = 24;
    inline constexpr std::uint32_t JIT_MAX_INSNS = 256;
    inline constexpr std::uint32_t JIT_MAX_BB_INSNS = 64;

    inline constexpr std::uint8_t FLAG_N = 1u << 0;
    inline constexpr std::uint8_t FLAG_Z = 1u << 1;
    inline constexpr std::uint8_t FLAG_C = 1u << 2;
    inline constexpr std::uint8_t FLAG_V = 1u << 3;
    inline constexpr std::uint8_t FLAG_ALL = 0x0fu;

    inline constexpr std::uint8_t cond_read_flags(unsigned cond) {
        if (cond >= 14)
            return 0;
        switch (cond >> 1) {
        case 0: return FLAG_Z;
        case 1: return FLAG_C;
        case 2: return FLAG_N;
        case 3: return FLAG_V;
        case 4: return FLAG_C | FLAG_Z;
        case 5: return FLAG_N | FLAG_V;
        default: return FLAG_N | FLAG_Z | FLAG_V;
        }
    }

    enum class bb_term_kind : std::uint8_t {
        fallthrough_exit,
        jump_bb,
        cond_bb,
        direct_exit,
        dynamic_exit,
    };

    inline constexpr std::uint8_t INSN_INFO_CALL = 1u << 0;
    inline constexpr std::uint8_t INSN_INFO_MAY_EXIT = 1u << 1;
    inline constexpr std::uint8_t INSN_INFO_TERM_BRANCH = 1u << 2;

    struct jit_insn {
        std::uint32_t bits {};
        std::uint16_t idx {};
        std::uint8_t op {};         // ekalynx::opcode (ARM) or thumb::code (Thumb)
        std::uint8_t cond { 14 };   // ARM cond (0..15) or Thumb branch cond
        std::uint8_t live_after { FLAG_ALL };
        std::uint8_t info {};       // INSN_INFO_* flags
    };

    struct jit_bb {
        std::uint16_t start_idx {};
        std::uint16_t insn_count {};
        std::uint16_t first_pos {};
        bb_term_kind term { bb_term_kind::fallthrough_exit };
        std::uint8_t term_cond { 14 };
        std::uint8_t succ_taken { 0xff };
        std::uint8_t succ_fall { 0xff };
        std::uint32_t exit_taken_pc {};
        std::uint32_t exit_fall_pc {};
        std::uint8_t live_in { FLAG_ALL };
        std::uint8_t live_out { FLAG_ALL };
        bool term_is_call {};
    };

    struct jit_region {
        std::uint32_t base_pc {};
        bool thumb {};
        std::uint16_t used_regs {};
        std::uint16_t written_regs {};
        bool reads_cpsr {};
        bool writes_cpsr {};
        bool may_interwork {};
        std::uint32_t num_bbs {};
        std::uint32_t total_insns {};
        std::array<jit_bb, JIT_MAX_BBS> bbs {};
        std::array<jit_insn, JIT_MAX_INSNS> insns {};

        // Scratch arrays for CFG construction (reused across compiles, zero heap churn)
        std::array<std::uint8_t, 2048> idx_to_bb {};
        std::array<std::uint16_t, JIT_MAX_BBS> leaders {};

        void reset(std::uint32_t page_base, bool is_thumb) {
            base_pc = page_base;
            thumb = is_thumb;
            used_regs = 0;
            written_regs = 0;
            reads_cpsr = false;
            writes_cpsr = false;
            may_interwork = false;
            num_bbs = 0;
            total_insns = 0;
        }

        void use_reg(unsigned r) {
            if (r < 15)
                used_regs |= static_cast<std::uint16_t>(1u << r);
        }

        void write_reg(unsigned r) {
            if (r < 15) {
                const auto bit = static_cast<std::uint16_t>(1u << r);
                used_regs |= bit;
                written_regs |= bit;
            }
        }
    };

    inline bool arm_is_lowerable(instruction ins) {
        const auto bits = ins.bits;
        const unsigned rn = (bits >> 16) & 15u;
        const unsigned rd = (bits >> 12) & 15u;
        const unsigned rs = (bits >> 8) & 15u;
        const unsigned rm = bits & 15u;
        switch (ins.op) {
        case opcode::data:
        case opcode::branch:
        case opcode::exchange:
        case opcode::hint:
        case opcode::thread_id:
        case opcode::vfp_move:
        case opcode::vfp_move_double:
        case opcode::vfp_int_to_double:
        case opcode::vfp_transfer:
        case opcode::vfp_multiple:
        case opcode::vfp_arithmetic:
        case opcode::vfp_status:
            return true;
        case opcode::transfer:
            // Exclude !pre && wb_bit (LDRT/STRT) just like Tier-0 specialize_arm.
            return (bits & (1u << 24)) || !(bits & (1u << 21));
        case opcode::half:
            // Exclude unpredictable rd == 15 (Tier-0 executes exchange(result)).
            return rd != 15;
        case opcode::double_transfer: {
            // Exclude unpredictable base/destination aliasing with writeback (matches Tier-0).
            const bool wb = !(bits & (1u << 24)) || ((bits & (1u << 21)) != 0);
            return !wb || (rn != rd && rn != rd + 1u);
        }
        case opcode::multiple:
            // Exclude unpredictable rn == 15 (Tier-0 reads pc, not pc + 8).
            return rn != 15;
        case opcode::multiply:
            return rn != 15 && rm != 15 && rs != 15 && (!(bits & (1u << 21)) || rd != 15);
        case opcode::long_multiply:
            return rd != 15 && rn != 15 && rm != 15 && rs != 15;
        case opcode::count_leading_zeros:
        case opcode::reverse_bytes:
        case opcode::extend:
            return rd != 15 && rm != 15;
        case opcode::pack_halves:
        case opcode::select_bytes:
            return rd != 15 && rn != 15 && rm != 15;
        case opcode::read_status:
            return rd != 15;
        case opcode::write_flags:
            // Exclude endian-bit modifications (CPSR.E).
            return !(bits & (1u << 17));
        default:
            return false;
        }
    }

    inline bool arm_is_dynamic_pc_write(instruction ins) {
        const auto bits = ins.bits;
        switch (ins.op) {
        case opcode::exchange:
            return true;
        case opcode::data: {
            const unsigned kind = (bits >> 21) & 15u;
            const unsigned rd = (bits >> 12) & 15u;
            return rd == 15 && (kind < 8 || kind > 11);
        }
        case opcode::transfer:
            return (bits & (1u << 20)) && (((bits >> 12) & 15u) == 15);
        case opcode::multiple:
            return (bits & (1u << 20)) && (bits & 0x8000u);
        default:
            return false;
        }
    }

    inline void arm_insn_effects(instruction ins, jit_region &reg,
        std::uint8_t &flags_read, std::uint8_t &flags_written, bool &can_fault_or_exit) {
        const auto bits = ins.bits;
        const unsigned rn = (bits >> 16) & 15u;
        const unsigned rd = (bits >> 12) & 15u;
        const unsigned rs = (bits >> 8) & 15u;
        const unsigned rm = bits & 15u;
        const bool is_cond = ins.condition < 14;

        flags_read = cond_read_flags(ins.condition);
        flags_written = 0;
        can_fault_or_exit = false;
        if (is_cond)
            reg.reads_cpsr = true;

        switch (ins.op) {
        case opcode::data: {
            const unsigned kind = (bits >> 21) & 15u;
            const bool imm = (bits & (1u << 25)) != 0;
            const bool set_flags = (bits & (1u << 20)) != 0;
            if (kind != 13 && kind != 15)
                reg.use_reg(rn);
            if (!imm) {
                reg.use_reg(rm);
                if (bits & 16u) {
                    reg.use_reg(rs);
                } else {
                    const unsigned shift_type = (bits >> 5) & 3u;
                    const unsigned shift_imm = (bits >> 7) & 31u;
                    if (shift_type == 3 && shift_imm == 0) {
                        flags_read |= FLAG_C;
                        reg.reads_cpsr = true;
                    }
                }
            }
            if (kind >= 5 && kind <= 7) {
                flags_read |= FLAG_C;
                reg.reads_cpsr = true;
            }
            if (kind < 8 || kind > 11) {
                if (rd == 15) {
                    if (is_cond)
                        can_fault_or_exit = true;
                } else {
                    reg.write_reg(rd);
                }
            }
            if (set_flags) {
                reg.writes_cpsr = true;
                if (is_cond)
                    reg.reads_cpsr = true;
                const bool is_logic = (kind == 0 || kind == 1 || kind == 8 || kind == 9 || kind >= 12);
                if (!is_cond) {
                    if (is_logic) {
                        flags_written = FLAG_N | FLAG_Z;
                        if (imm) {
                            if ((bits >> 7) & 30u)
                                flags_written |= FLAG_C;
                        } else if ((bits & 16u) == 0) {
                            const unsigned st = (bits >> 5) & 3u;
                            const unsigned sh = (bits >> 7) & 31u;
                            if (!(st == 0 && sh == 0))
                                flags_written |= FLAG_C;
                        }
                        // Note: reg-shift with rs==0 leaves C unchanged, so don't claim C is unconditionally overwritten.
                    } else {
                        flags_written = FLAG_ALL;
                    }
                }
            }
            break;
        }
        case opcode::transfer: {
            const bool load = (bits & (1u << 20)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);
            const bool reg_off = (bits & (1u << 25)) != 0;
            can_fault_or_exit = true;
            reg.use_reg(rn);
            if (wb)
                reg.write_reg(rn);
            if (reg_off) {
                reg.use_reg(rm);
                if (((bits >> 5) & 3u) == 3 && ((bits >> 7) & 31u) == 0) {
                    flags_read |= FLAG_C;
                    reg.reads_cpsr = true;
                }
            }
            if (load) {
                if (rd == 15)
                    reg.may_interwork = true;
                else
                    reg.write_reg(rd);
            } else {
                reg.use_reg(rd);
            }
            break;
        }
        case opcode::half: {
            const bool load = (bits & (1u << 20)) != 0;
            const bool imm = (bits & (1u << 22)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);
            can_fault_or_exit = true;
            reg.use_reg(rn);
            if (wb)
                reg.write_reg(rn);
            if (!imm)
                reg.use_reg(rm);
            if (load)
                reg.write_reg(rd);
            else
                reg.use_reg(rd);
            break;
        }
        case opcode::double_transfer: {
            const bool store = (bits & 32u) != 0;
            const bool imm = (bits & (1u << 22)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);
            can_fault_or_exit = true;
            reg.use_reg(rn);
            if (wb)
                reg.write_reg(rn);
            if (!imm)
                reg.use_reg(rm);
            if (store) {
                reg.use_reg(rd);
                reg.use_reg(rd + 1);
            } else {
                reg.write_reg(rd);
                reg.write_reg(rd + 1);
            }
            break;
        }
        case opcode::multiple: {
            const bool load = (bits & (1u << 20)) != 0;
            const bool wb = (bits & (1u << 21)) != 0;
            const unsigned mask = bits & 0xffffu;
            can_fault_or_exit = true;
            reg.use_reg(rn);
            if (wb)
                reg.write_reg(rn);
            for (unsigned m = mask & 0x7fffu; m; m &= m - 1) {
                const unsigned r = static_cast<unsigned>(std::countr_zero(m));
                if (load)
                    reg.write_reg(r);
                else
                    reg.use_reg(r);
            }
            if (load && (mask & 0x8000u))
                reg.may_interwork = true;
            break;
        }
        case opcode::branch: {
            if (ins.condition == 15) {
                reg.write_reg(14);
                reg.may_interwork = true;
                reg.writes_cpsr = true;
                reg.reads_cpsr = true;
            } else if (bits & (1u << 24)) {
                reg.write_reg(14);
            }
            if (is_cond)
                can_fault_or_exit = true;
            break;
        }
        case opcode::exchange: {
            reg.use_reg(rm);
            if ((bits & 0x30u) == 0x30u)
                reg.write_reg(14);
            reg.may_interwork = true;
            reg.writes_cpsr = true;
            reg.reads_cpsr = true;
            if (is_cond)
                can_fault_or_exit = true;
            break;
        }
        case opcode::multiply: {
            reg.use_reg(rm);
            reg.use_reg(rs);
            if (bits & (1u << 21))
                reg.use_reg(rd);
            reg.write_reg(rn);
            if (bits & (1u << 20)) {
                reg.writes_cpsr = true;
                reg.reads_cpsr = true;
                if (!is_cond)
                    flags_written = FLAG_N | FLAG_Z;
            }
            break;
        }
        case opcode::long_multiply: {
            reg.use_reg(rm);
            reg.use_reg(rs);
            if (bits & (1u << 21)) {
                reg.use_reg(rd);
                reg.use_reg(rn);
            }
            reg.write_reg(rd);
            reg.write_reg(rn);
            if (bits & (1u << 20)) {
                reg.writes_cpsr = true;
                reg.reads_cpsr = true;
                if (!is_cond)
                    flags_written = FLAG_N | FLAG_Z;
            }
            break;
        }
        case opcode::count_leading_zeros:
        case opcode::reverse_bytes:
            reg.use_reg(rm);
            reg.write_reg(rd);
            break;
        case opcode::extend:
            reg.use_reg(rm);
            if (rn != 15)
                reg.use_reg(rn);
            reg.write_reg(rd);
            break;
        case opcode::pack_halves:
            reg.use_reg(rn);
            reg.use_reg(rm);
            reg.write_reg(rd);
            break;
        case opcode::select_bytes:
            reg.use_reg(rn);
            reg.use_reg(rm);
            reg.write_reg(rd);
            reg.reads_cpsr = true;
            break;
        case opcode::read_status:
            reg.reads_cpsr = true;
            reg.write_reg(rd);
            flags_read = FLAG_ALL;
            break;
        case opcode::write_flags:
            if (!(bits & (1u << 25)))
                reg.use_reg(rm);
            reg.reads_cpsr = true;
            reg.writes_cpsr = true;
            if (!is_cond && (bits & 0x80000u))
                flags_written = FLAG_ALL;
            break;
        case opcode::thread_id:
            if (bits & (1u << 20))
                reg.write_reg(rd);
            else
                reg.use_reg(rd);
            break;
        case opcode::vfp_move:
            if (bits & (1u << 20))
                reg.write_reg(rd);
            else
                reg.use_reg(rd);
            break;
        case opcode::vfp_move_double:
            if (bits & (1u << 20)) {
                reg.write_reg(rd);
                reg.write_reg(rn);
            } else {
                reg.use_reg(rd);
                reg.use_reg(rn);
            }
            break;
        case opcode::vfp_status:
            if (!(bits & (1u << 20))) {
                reg.use_reg(rd);
            } else if (rd == 15) {
                reg.reads_cpsr = true;
                reg.writes_cpsr = true;
                if (!is_cond)
                    flags_written = FLAG_ALL;
            } else {
                reg.write_reg(rd);
            }
            break;
        case opcode::vfp_transfer:
        case opcode::vfp_multiple:
            can_fault_or_exit = true;
            reg.use_reg(rn);
            if (ins.op == opcode::vfp_multiple && (bits & (1u << 21)))
                reg.write_reg(rn);
            break;
        case opcode::vfp_int_to_double:
        case opcode::vfp_arithmetic:
        case opcode::hint:
            break;
        default:
            break;
        }
    }

    // Build an ARM32 Tier-1 CFG region starting at entry_idx within a 4KB code page.
    // Returns false if no compilable region can be formed (e.g. entry is SVC, bulk loop, or unsupported).
    inline bool build_arm_region(jit_region &reg, std::uint32_t page_base, std::uint32_t entry_idx,
        const std::uint8_t *host_page, const arm_op *tier0_ops, bool allow_single_insn) {
        reg.reset(page_base, false);
        if (entry_idx >= 1024u)
            return false;

        auto is_bulk = [tier0_ops](std::uint32_t i) -> bool {
            return tier0_ops && (tier0_ops[i].cond == 16 || tier0_ops[i].cond == 17);
        };
        auto read_word = [host_page](std::uint32_t i) -> std::uint32_t {
            std::uint32_t w;
            std::memcpy(&w, host_page + 4u * i, 4);
            return w;
        };

        if (is_bulk(entry_idx))
            return false;
        const auto first_word = read_word(entry_idx);
        if (first_word == 0xe51ff004u)
            return false; // ARM import PLT stub handled inline in run()
        const auto first_ins = decode(first_word, false);
        if (!arm_is_lowerable(first_ins))
            return false;

        // Pass 1: Discover BB leaders via BFS.
        std::memset(reg.idx_to_bb.data(), 0xff, 1024);
        std::uint32_t num_leaders = 0;
        auto add_leader = [&](std::uint32_t idx) -> bool {
            if (idx >= 1024u || reg.idx_to_bb[idx] != 0xff)
                return reg.idx_to_bb[idx] != 0xff;
            if (num_leaders >= JIT_MAX_BBS)
                return false;
            if (is_bulk(idx))
                return false;
            if (!arm_is_lowerable(decode(read_word(idx), false)))
                return false;
            reg.idx_to_bb[idx] = static_cast<std::uint8_t>(num_leaders);
            reg.leaders[num_leaders++] = static_cast<std::uint16_t>(idx);
            return true;
        };

        add_leader(entry_idx);
        for (std::uint32_t qi = 0; qi < num_leaders; ++qi) {
            std::uint32_t idx = reg.leaders[qi];
            for (std::uint32_t step = 0; step < JIT_MAX_BB_INSNS && idx < 1024u; ++step, ++idx) {
                if (step > 0 && reg.idx_to_bb[idx] != 0xff)
                    break;
                if (is_bulk(idx))
                    break;
                const auto ins = decode(read_word(idx), false);
                if (!arm_is_lowerable(ins))
                    break;
                if (ins.op == opcode::branch) {
                    if (ins.condition == 15)
                        break; // BLX imm -> external exit
                    const auto off = 2 + (static_cast<std::int32_t>(ins.bits << 8) >> 8);
                    const auto target = static_cast<std::int32_t>(idx) + off;
                    const bool in_page = (static_cast<std::uint32_t>(target) < 1024u);
                    if (ins.condition == 14) {
                        if (in_page)
                            add_leader(static_cast<std::uint32_t>(target));
                        break;
                    } else if (in_page) {
                        if (add_leader(static_cast<std::uint32_t>(target))) {
                            if (idx + 1 < 1024u)
                                add_leader(idx + 1);
                            break;
                        }
                    }
                    // Out-of-page conditional branch -> inline early exit; keep scanning BB!
                } else if (arm_is_dynamic_pc_write(ins)) {
                    if (ins.condition == 14)
                        break;
                    // Conditional dynamic exit -> inline early exit; keep scanning BB!
                }
            }
        }

        // Pass 2: Materialize finalized BBs and instructions.
        reg.num_bbs = num_leaders;
        std::array<std::uint8_t, JIT_MAX_INSNS> insn_flags_read {};
        std::array<std::uint8_t, JIT_MAX_INSNS> insn_flags_written {};

        for (std::uint32_t bi = 0; bi < num_leaders; ++bi) {
            auto &bb = reg.bbs[bi];
            bb = {};
            bb.start_idx = reg.leaders[bi];
            bb.first_pos = static_cast<std::uint16_t>(reg.total_insns);
            bb.term = bb_term_kind::fallthrough_exit;
            bb.succ_taken = 0xff;
            bb.succ_fall = 0xff;

            std::uint32_t idx = bb.start_idx;
            std::uint32_t count = 0;
            bool ended = false;
            while (count < JIT_MAX_BB_INSNS && idx < 1024u && reg.total_insns < JIT_MAX_INSNS) {
                if (count > 0 && reg.idx_to_bb[idx] != 0xff) {
                    bb.term = bb_term_kind::jump_bb;
                    bb.succ_taken = reg.idx_to_bb[idx];
                    ended = true;
                    break;
                }
                if (is_bulk(idx)) {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 4u * idx;
                    ended = true;
                    break;
                }
                const auto bits = read_word(idx);
                const auto ins = decode(bits, false);
                if (!arm_is_lowerable(ins)) {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 4u * idx;
                    ended = true;
                    break;
                }

                std::uint8_t fr = 0, fw = 0;
                bool can_fault = false;
                arm_insn_effects(ins, reg, fr, fw, can_fault);

                const std::uint32_t pos = reg.total_insns++;
                auto &ji = reg.insns[pos];
                ji.bits = bits;
                ji.idx = static_cast<std::uint16_t>(idx);
                ji.op = static_cast<std::uint8_t>(ins.op);
                ji.cond = ins.condition;
                ji.live_after = FLAG_ALL;
                ji.info = (can_fault ? 2u : 0u);
                insn_flags_read[pos] = fr;
                insn_flags_written[pos] = fw;
                ++count;

                if (ins.op == opcode::branch) {
                    if (ins.condition == 15) {
                        const auto target = page_base + 4u * idx + 8u
                            + static_cast<std::uint32_t>(static_cast<std::int32_t>(bits << 8) >> 6);
                        bb.term = bb_term_kind::direct_exit;
                        bb.exit_taken_pc = (target | ((bits >> 23) & 2u)) & ~1u;
                        bb.term_is_call = true;
                        ended = true;
                        break;
                    }
                    const auto off = 2 + (static_cast<std::int32_t>(bits << 8) >> 8);
                    const auto target_idx = static_cast<std::int32_t>(idx) + off;
                    const auto target_pc = page_base + 4u * static_cast<std::uint32_t>(target_idx);
                    const bool is_call = (bits & (1u << 24)) != 0;
                    if (is_call)
                        ji.info |= 1u;

                    if (ins.condition == 14) {
                        ji.info |= INSN_INFO_TERM_BRANCH;
                        if (static_cast<std::uint32_t>(target_idx) < 1024u && reg.idx_to_bb[target_idx] != 0xff) {
                            bb.term = bb_term_kind::jump_bb;
                            bb.succ_taken = reg.idx_to_bb[target_idx];
                            bb.term_is_call = is_call;
                        } else {
                            bb.term = bb_term_kind::direct_exit;
                            bb.exit_taken_pc = target_pc;
                            bb.term_is_call = is_call;
                        }
                        ended = true;
                        break;
                    } else if (static_cast<std::uint32_t>(target_idx) < 1024u && reg.idx_to_bb[target_idx] != 0xff) {
                        ji.info |= INSN_INFO_TERM_BRANCH;
                        bb.term = bb_term_kind::cond_bb;
                        bb.term_cond = ins.condition;
                        bb.term_is_call = is_call;
                        bb.succ_taken = reg.idx_to_bb[target_idx];
                        if (idx + 1 < 1024u && reg.idx_to_bb[idx + 1] != 0xff)
                            bb.succ_fall = reg.idx_to_bb[idx + 1];
                        else
                            bb.exit_fall_pc = page_base + 4u * (idx + 1);
                        ended = true;
                        break;
                    }
                    // Out-of-page conditional branch stays mid-BB (inline early exit).
                } else if (arm_is_dynamic_pc_write(ins) && ins.condition == 14) {
                    bb.term = bb_term_kind::dynamic_exit;
                    ended = true;
                    break;
                }
                ++idx;
            }
            bb.insn_count = static_cast<std::uint16_t>(count);
            if (!ended) {
                if (count > 0 && idx < 1024u && reg.idx_to_bb[idx] != 0xff) {
                    bb.term = bb_term_kind::jump_bb;
                    bb.succ_taken = reg.idx_to_bb[idx];
                } else {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 4u * idx;
                }
            }
        }

        if (reg.bbs[0].insn_count == 0)
            return false;
        // Avoid wasting JIT slots on tiny non-loop snippets/thunks in normal execution.
        if (!allow_single_insn && reg.total_insns <= 3u) {
            bool has_loop = false;
            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
                const auto &bb = reg.bbs[bi];
                if ((bb.succ_taken != 0xff && bb.succ_taken <= bi)
                    || (bb.succ_fall != 0xff && bb.succ_fall <= bi)) {
                    has_loop = true;
                    break;
                }
            }
            if (!has_loop)
                return false;
        }

        // Pass 3: Inter-BB backward NZCV flag liveness analysis (4 bits x <=24 BBs).
        std::array<std::uint8_t, JIT_MAX_BBS> bb_gen {};
        std::array<std::uint8_t, JIT_MAX_BBS> bb_kill {};
        for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
            const auto &bb = reg.bbs[bi];
            std::uint8_t gen = 0, kill = 0;
            for (std::uint32_t k = 0; k < bb.insn_count; ++k) {
                const std::uint32_t pos = bb.first_pos + k;
                // Any potentially faulting or early-exiting op requires all live flags before it!
                const std::uint8_t fr = insn_flags_read[pos] | ((reg.insns[pos].info & 2u) ? FLAG_ALL : 0u);
                gen |= static_cast<std::uint8_t>(fr & ~kill);
                kill |= insn_flags_written[pos];
            }
            bb_gen[bi] = gen;
            bb_kill[bi] = kill;
            reg.bbs[bi].live_in = FLAG_ALL;
            reg.bbs[bi].live_out = FLAG_ALL;
        }

        for (unsigned iter = 0; iter < JIT_MAX_BBS + 2; ++iter) {
            bool changed = false;
            for (std::int32_t bi = static_cast<std::int32_t>(reg.num_bbs) - 1; bi >= 0; --bi) {
                auto &bb = reg.bbs[bi];
                std::uint8_t out = 0;
                switch (bb.term) {
                case bb_term_kind::jump_bb:
                    // Back-edges (succ <= bi) check rem <= 0 and may exit; keep all NZCV live there.
                    out = (bb.succ_taken != 0xff && bb.succ_taken > bi) ? reg.bbs[bb.succ_taken].live_in : FLAG_ALL;
                    break;
                case bb_term_kind::cond_bb:
                    out = ((bb.succ_taken != 0xff && bb.succ_taken > bi) ? reg.bbs[bb.succ_taken].live_in : FLAG_ALL)
                        | ((bb.succ_fall != 0xff && bb.succ_fall > bi) ? reg.bbs[bb.succ_fall].live_in : FLAG_ALL);
                    break;
                default:
                    out = FLAG_ALL;
                    break;
                }
                const std::uint8_t in = static_cast<std::uint8_t>(bb_gen[bi] | (out & ~bb_kill[bi]));
                if (out != bb.live_out || in != bb.live_in) {
                    bb.live_out = out;
                    bb.live_in = in;
                    changed = true;
                }
            }
            if (!changed)
                break;
        }

        for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
            const auto &bb = reg.bbs[bi];
            std::uint8_t live = bb.live_out;
            for (std::int32_t k = static_cast<std::int32_t>(bb.insn_count) - 1; k >= 0; --k) {
                const std::uint32_t pos = bb.first_pos + static_cast<std::uint32_t>(k);
                reg.insns[pos].live_after = live;
                live = static_cast<std::uint8_t>(live & ~insn_flags_written[pos]);
                live |= insn_flags_read[pos];
                if (reg.insns[pos].info & 2u)
                    live = FLAG_ALL;
            }
        }
        return true;
    }

    // ---- Thumb16 Region Discovery (Milestone C2) ----
    inline bool thumb_is_lowerable(std::uint16_t half, thumb::op op) {
        using enum thumb::code;
        if (op.kind != other)
            return op.kind != lut_loop;
        // Also support high-reg MOV (0x46xx) and ADD (0x44xx) involving PC!
        if ((half & 0xff00u) == 0x4600u || (half & 0xff00u) == 0x4400u) {
            const unsigned rd = (half & 7u) | ((half >> 4) & 8u);
            const unsigned rs = (half >> 3) & 15u;
            if (rd == 15 && rs != 15)
                return true; // mov/add pc, rs
            if (rs == 15 && rd != 15)
                return true; // mov/add rd, pc
        }
        return false;
    }

    inline bool thumb_is_uncond_terminator(std::uint16_t half, thumb::op op) {
        using enum thumb::code;
        switch (op.kind) {
        case branch:
        case call_lo:
        case call_arm:
        case exchange:
        case call_exchange:
            return true;
        case pop_range:
        case multi_load:
            return op.dst != 0; // pops PC!
        case other:
            return (((half & 0xff00u) == 0x4600u || (half & 0xff00u) == 0x4400u)
                && (((half & 7u) | ((half >> 4) & 8u)) == 15));
        default:
            return false;
        }
    }

    inline void thumb_insn_effects(std::uint16_t half, thumb::op op, jit_region &reg,
        std::uint8_t &flags_read, std::uint8_t &flags_written, bool &can_fault_or_exit) {
        using enum thumb::code;
        flags_read = 0;
        flags_written = 0;
        can_fault_or_exit = false;

        switch (op.kind) {
        case lsl:
            reg.use_reg(op.lhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = op.rhs ? (FLAG_N | FLAG_Z | FLAG_C) : (FLAG_N | FLAG_Z);
            break;
        case lsr:
        case asr:
            reg.use_reg(op.lhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = FLAG_N | FLAG_Z | FLAG_C;
            break;
        case lsl_r:
        case lsr_r:
        case asr_r:
        case ror:
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            reg.reads_cpsr = true; // rs==0 preserves C!
            reg.writes_cpsr = true;
            flags_written = FLAG_N | FLAG_Z;
            break;
        case add:
        case sub:
        case bit_and:
        case bit_xor:
        case bit_or:
        case bic:
        case mul:
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = (op.kind == add || op.kind == sub) ? FLAG_ALL : (FLAG_N | FLAG_Z);
            break;
        case adc:
        case sbc:
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            reg.reads_cpsr = true;
            reg.writes_cpsr = true;
            flags_read = FLAG_C;
            flags_written = FLAG_ALL;
            break;
        case add_i:
        case sub_i:
            reg.use_reg(op.lhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = FLAG_ALL;
            break;
        case mov_i:
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = FLAG_N | FLAG_Z;
            break;
        case neg:
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = FLAG_ALL;
            break;
        case mvn:
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            reg.writes_cpsr = true;
            flags_written = FLAG_N | FLAG_Z;
            break;
        case cmp_i:
            reg.use_reg(op.lhs);
            reg.writes_cpsr = true;
            flags_written = FLAG_ALL;
            break;
        case cmp:
        case cmp_high:
        case cmn:
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.writes_cpsr = true;
            flags_written = FLAG_ALL;
            break;
        case tst:
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.writes_cpsr = true;
            flags_written = FLAG_N | FLAG_Z;
            break;
        case mov:
        case sxth:
        case sxtb:
        case uxth:
        case uxtb:
            reg.use_reg(op.kind == mov ? op.rhs : op.lhs);
            reg.write_reg(op.dst);
            break;
        case add_high:
            reg.use_reg(op.dst);
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            break;
        case adr:
            if (op.lhs != 15)
                reg.use_reg(op.lhs);
            reg.write_reg(op.dst);
            break;
        case sp_add:
        case sp_sub:
            reg.use_reg(13);
            reg.write_reg(13);
            break;
        case ldr_pc:
            can_fault_or_exit = true;
            reg.write_reg(op.dst);
            break;
        case ldr:
        case ldrb:
        case ldrh:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.write_reg(op.dst);
            break;
        case str:
        case strb:
        case strh:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.use_reg(op.dst);
            break;
        case ldr_r:
        case ldrb_r:
        case ldrh_r:
        case ldrsb_r:
        case ldrsh_r:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.write_reg(op.dst);
            break;
        case str_r:
        case strb_r:
        case strh_r:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.use_reg(op.rhs);
            reg.use_reg(op.dst);
            break;
        case ldr_post:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.write_reg(op.lhs);
            reg.write_reg(op.dst);
            break;
        case str_post:
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.write_reg(op.lhs);
            reg.use_reg(op.dst);
            break;
        case push_range:
        case pop_range: {
            const bool load = (op.kind == pop_range);
            const unsigned count = op.rhs >> 4;
            const unsigned start = op.rhs & 7u;
            can_fault_or_exit = true;
            reg.use_reg(13);
            reg.write_reg(13);
            for (unsigned r = start; r < start + count; ++r) {
                if (load) reg.write_reg(r);
                else reg.use_reg(r);
            }
            if (op.dst) {
                if (load) {
                    reg.may_interwork = true;
                    reg.writes_cpsr = true;
                    reg.reads_cpsr = true;
                } else {
                    reg.use_reg(14);
                }
            }
            break;
        }
        case multi_load:
        case multi_store: {
            const bool load = (op.kind == multi_load);
            can_fault_or_exit = true;
            reg.use_reg(op.lhs);
            reg.write_reg(op.lhs);
            for (unsigned m = op.rhs; m; m &= m - 1) {
                const unsigned r = static_cast<unsigned>(std::countr_zero(m));
                if (load) reg.write_reg(r);
                else reg.use_reg(r);
            }
            if (op.dst) {
                if (load) {
                    reg.may_interwork = true;
                    reg.writes_cpsr = true;
                    reg.reads_cpsr = true;
                } else {
                    reg.use_reg(14);
                }
            }
            break;
        }
        case branch_cond:
            flags_read = cond_read_flags(op.dst);
            reg.reads_cpsr = true;
            can_fault_or_exit = true;
            break;
        case branch:
        case hint:
            break;
        case call_hi:
            reg.write_reg(14);
            break;
        case call_lo:
            reg.use_reg(14);
            reg.write_reg(14);
            break;
        case call_arm:
            reg.use_reg(14);
            reg.write_reg(14);
            reg.may_interwork = true;
            reg.writes_cpsr = true;
            reg.reads_cpsr = true;
            break;
        case exchange:
        case call_exchange:
            reg.use_reg(op.lhs);
            if (op.kind == call_exchange)
                reg.write_reg(14);
            reg.may_interwork = true;
            reg.writes_cpsr = true;
            reg.reads_cpsr = true;
            break;
        case other:
            if ((half & 0xff00u) == 0x4600u) {
                const unsigned rd = (half & 7u) | ((half >> 4) & 8u);
                const unsigned rs = (half >> 3) & 15u;
                if (rd == 15) reg.use_reg(rs);
                else reg.write_reg(rd);
            } else if ((half & 0xff00u) == 0x4400u) {
                const unsigned rd = (half & 7u) | ((half >> 4) & 8u);
                const unsigned rs = (half >> 3) & 15u;
                if (rd == 15) {
                    reg.use_reg(rs);
                } else {
                    reg.use_reg(rd);
                    reg.write_reg(rd);
                }
            }
            break;
        default:
            break;
        }
    }

    inline bool build_thumb_region(jit_region &reg, std::uint32_t page_base, std::uint32_t entry_idx,
        const std::uint8_t *host_page, const thumb::op *tier0_ops, bool allow_single_insn) {
        reg.reset(page_base, true);
        if (entry_idx >= 2048u)
            return false;

        auto is_bulk = [tier0_ops](std::uint32_t i) -> bool {
            return tier0_ops && tier0_ops[i].kind == thumb::code::lut_loop;
        };
        auto read_half = [host_page](std::uint32_t i) -> std::uint16_t {
            std::uint16_t h;
            std::memcpy(&h, host_page + 2u * i, 2);
            return h;
        };

        if (is_bulk(entry_idx))
            return false;
        const auto h0 = read_half(entry_idx);
        if (!thumb_is_lowerable(h0, thumb::decode(h0)))
            return false;

        // Pass 1: Discover BB leaders via BFS.
        std::memset(reg.idx_to_bb.data(), 0xff, 2048);
        std::uint32_t num_leaders = 0;
        auto add_leader = [&](std::uint32_t idx) -> bool {
            if (idx >= 2048u || reg.idx_to_bb[idx] != 0xff)
                return reg.idx_to_bb[idx] != 0xff;
            if (num_leaders >= JIT_MAX_BBS)
                return false;
            if (is_bulk(idx))
                return false;
            const auto h = read_half(idx);
            if (!thumb_is_lowerable(h, thumb::decode(h)))
                return false;
            reg.idx_to_bb[idx] = static_cast<std::uint8_t>(num_leaders);
            reg.leaders[num_leaders++] = static_cast<std::uint16_t>(idx);
            return true;
        };

        add_leader(entry_idx);
        for (std::uint32_t qi = 0; qi < num_leaders; ++qi) {
            std::uint32_t idx = reg.leaders[qi];
            for (std::uint32_t step = 0; step < JIT_MAX_BB_INSNS && idx < 2048u; ++step, ++idx) {
                if (step > 0 && reg.idx_to_bb[idx] != 0xff)
                    break;
                if (is_bulk(idx))
                    break;
                const auto h = read_half(idx);
                const auto op = thumb::decode(h);
                if (!thumb_is_lowerable(h, op))
                    break;
                if (op.kind == thumb::code::branch) {
                    const auto off = static_cast<std::int32_t>(((op.lhs << 8) | op.rhs) << 21) >> 21;
                    const auto target = static_cast<std::int32_t>(idx) + 2 + off;
                    if (static_cast<std::uint32_t>(target) < 2048u)
                        add_leader(static_cast<std::uint32_t>(target));
                    break;
                } else if (op.kind == thumb::code::branch_cond) {
                    const auto target = static_cast<std::int32_t>(idx) + 2 + static_cast<std::int8_t>(op.rhs);
                    if (static_cast<std::uint32_t>(target) < 2048u) {
                        if (add_leader(static_cast<std::uint32_t>(target))) {
                            if (idx + 1 < 2048u)
                                add_leader(idx + 1);
                            break;
                        }
                    }
                    // Out-of-page conditional branch -> inline early exit!
                } else if (op.kind == thumb::code::call_hi) {
                    // Guard call_hi at page offset 0xffe: do not read past page end!
                    if (idx == 2047u)
                        break;
                    const auto h2 = read_half(idx + 1);
                    const auto op2 = thumb::decode(h2);
                    if (op2.kind == thumb::code::call_lo) {
                        if (step + 1 < JIT_MAX_BB_INSNS && !is_bulk(idx + 1) && reg.idx_to_bb[idx + 1] == 0xff) {
                            const std::int32_t hi = static_cast<std::int32_t>(((op.lhs << 8) | op.rhs) << 21) >> 21;
                            const std::uint32_t lo = (static_cast<std::uint32_t>(op2.lhs) << 8) | op2.rhs;
                            const std::int32_t target = static_cast<std::int32_t>(idx) + 2 + (hi << 11) + static_cast<std::int32_t>(lo);
                            if (static_cast<std::uint32_t>(target) < 2048u)
                                add_leader(static_cast<std::uint32_t>(target));
                        }
                        break; // call_lo terminates this BB
                    }
                } else if (thumb_is_uncond_terminator(h, op)) {
                    break;
                }
            }
        }

        // Pass 2: Materialize finalized BBs and instructions.
        reg.num_bbs = num_leaders;
        std::array<std::uint8_t, JIT_MAX_INSNS> insn_flags_read {};
        std::array<std::uint8_t, JIT_MAX_INSNS> insn_flags_written {};

        for (std::uint32_t bi = 0; bi < num_leaders; ++bi) {
            auto &bb = reg.bbs[bi];
            bb = {};
            bb.start_idx = reg.leaders[bi];
            bb.first_pos = static_cast<std::uint16_t>(reg.total_insns);
            bb.term = bb_term_kind::fallthrough_exit;
            bb.succ_taken = 0xff;
            bb.succ_fall = 0xff;

            std::uint32_t idx = bb.start_idx;
            std::uint32_t count = 0;
            bool ended = false;
            while (count < JIT_MAX_BB_INSNS && idx < 2048u && reg.total_insns < JIT_MAX_INSNS) {
                if (count > 0 && reg.idx_to_bb[idx] != 0xff) {
                    bb.term = bb_term_kind::jump_bb;
                    bb.succ_taken = reg.idx_to_bb[idx];
                    ended = true;
                    break;
                }
                if (is_bulk(idx)) {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 2u * idx;
                    ended = true;
                    break;
                }
                const auto h = read_half(idx);
                const auto op = thumb::decode(h);
                if (!thumb_is_lowerable(h, op)) {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 2u * idx;
                    ended = true;
                    break;
                }

                std::uint8_t fr = 0, fw = 0;
                bool can_fault = false;
                thumb_insn_effects(h, op, reg, fr, fw, can_fault);

                const std::uint32_t pos = reg.total_insns++;
                auto &ji = reg.insns[pos];
                ji.bits = h;
                ji.idx = static_cast<std::uint16_t>(idx);
                ji.op = static_cast<std::uint8_t>(op.kind);
                ji.cond = (op.kind == thumb::code::branch_cond) ? op.dst : 14u;
                ji.live_after = FLAG_ALL;
                ji.info = (can_fault ? 2u : 0u);
                insn_flags_read[pos] = fr;
                insn_flags_written[pos] = fw;
                ++count;

                if (op.kind == thumb::code::branch) {
                    ji.info |= INSN_INFO_TERM_BRANCH;
                    const auto off = static_cast<std::int32_t>(((op.lhs << 8) | op.rhs) << 21) >> 21;
                    const auto target_idx = static_cast<std::int32_t>(idx) + 2 + off;
                    if (static_cast<std::uint32_t>(target_idx) < 2048u && reg.idx_to_bb[target_idx] != 0xff) {
                        bb.term = bb_term_kind::jump_bb;
                        bb.succ_taken = reg.idx_to_bb[target_idx];
                    } else {
                        bb.term = bb_term_kind::direct_exit;
                        bb.exit_taken_pc = page_base + static_cast<std::uint32_t>(target_idx * 2);
                    }
                    ended = true;
                    break;
                } else if (op.kind == thumb::code::branch_cond) {
                    const auto target_idx = static_cast<std::int32_t>(idx) + 2 + static_cast<std::int8_t>(op.rhs);
                    if (static_cast<std::uint32_t>(target_idx) < 2048u && reg.idx_to_bb[target_idx] != 0xff) {
                        ji.info |= INSN_INFO_TERM_BRANCH;
                        bb.term = bb_term_kind::cond_bb;
                        bb.term_cond = op.dst;
                        bb.succ_taken = reg.idx_to_bb[target_idx];
                        if (idx + 1 < 2048u && reg.idx_to_bb[idx + 1] != 0xff)
                            bb.succ_fall = reg.idx_to_bb[idx + 1];
                        else
                            bb.exit_fall_pc = page_base + 2u * (idx + 1);
                        ended = true;
                        break;
                    }
                    // Out-of-page conditional branch stays mid-BB (inline early exit).
                } else if (op.kind == thumb::code::call_hi && idx == 2047u) {
                    // Explicit page-boundary guard at offset 0xffe.
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 4096u;
                    ended = true;
                    break;
                } else if (op.kind == thumb::code::call_lo) {
                    if (count >= 2 && reg.insns[pos - 1].op == static_cast<std::uint8_t>(thumb::code::call_hi)
                        && reg.insns[pos - 1].idx + 1u == idx) {
                        const auto prev_op = thumb::decode(static_cast<std::uint16_t>(reg.insns[pos - 1].bits));
                        const std::int32_t hi = static_cast<std::int32_t>(((prev_op.lhs << 8) | prev_op.rhs) << 21) >> 21;
                        const std::uint32_t lo = (static_cast<std::uint32_t>(op.lhs) << 8) | op.rhs;
                        const std::int32_t target_idx = static_cast<std::int32_t>(idx - 1u) + 2 + (hi << 11) + static_cast<std::int32_t>(lo);
                        ji.info |= INSN_INFO_TERM_BRANCH | INSN_INFO_CALL;
                        if (static_cast<std::uint32_t>(target_idx) < 2048u && reg.idx_to_bb[target_idx] != 0xff) {
                            bb.term = bb_term_kind::jump_bb;
                            bb.succ_taken = reg.idx_to_bb[target_idx];
                            bb.term_is_call = true;
                        } else {
                            bb.term = bb_term_kind::direct_exit;
                            bb.exit_taken_pc = page_base + static_cast<std::uint32_t>(target_idx * 2);
                            bb.term_is_call = true;
                        }
                        ended = true;
                        break;
                    }
                    bb.term = bb_term_kind::dynamic_exit;
                    ended = true;
                    break;
                } else if (thumb_is_uncond_terminator(h, op)) {
                    bb.term = bb_term_kind::dynamic_exit;
                    ended = true;
                    break;
                }
                ++idx;
            }
            bb.insn_count = static_cast<std::uint16_t>(count);
            if (!ended) {
                if (count > 0 && idx < 2048u && reg.idx_to_bb[idx] != 0xff) {
                    bb.term = bb_term_kind::jump_bb;
                    bb.succ_taken = reg.idx_to_bb[idx];
                } else {
                    bb.term = bb_term_kind::fallthrough_exit;
                    bb.exit_fall_pc = page_base + 2u * idx;
                }
            }
        }

        if (reg.bbs[0].insn_count == 0)
            return false;
        if (!allow_single_insn && reg.total_insns <= 3u) {
            bool has_loop = false;
            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
                const auto &bb = reg.bbs[bi];
                if ((bb.succ_taken != 0xff && bb.succ_taken <= bi)
                    || (bb.succ_fall != 0xff && bb.succ_fall <= bi)) {
                    has_loop = true;
                    break;
                }
            }
            if (!has_loop)
                return false;
        }

        // Pass 3: Inter-BB backward NZCV flag liveness analysis.
        std::array<std::uint8_t, JIT_MAX_BBS> bb_gen {};
        std::array<std::uint8_t, JIT_MAX_BBS> bb_kill {};
        for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
            const auto &bb = reg.bbs[bi];
            std::uint8_t gen = 0, kill = 0;
            for (std::uint32_t k = 0; k < bb.insn_count; ++k) {
                const std::uint32_t pos = bb.first_pos + k;
                const std::uint8_t fr = insn_flags_read[pos] | ((reg.insns[pos].info & 2u) ? FLAG_ALL : 0u);
                gen |= static_cast<std::uint8_t>(fr & ~kill);
                kill |= insn_flags_written[pos];
            }
            bb_gen[bi] = gen;
            bb_kill[bi] = kill;
            reg.bbs[bi].live_in = FLAG_ALL;
            reg.bbs[bi].live_out = FLAG_ALL;
        }

        for (unsigned iter = 0; iter < JIT_MAX_BBS + 2; ++iter) {
            bool changed = false;
            for (std::int32_t bi = static_cast<std::int32_t>(reg.num_bbs) - 1; bi >= 0; --bi) {
                auto &bb = reg.bbs[bi];
                std::uint8_t out = 0;
                switch (bb.term) {
                case bb_term_kind::jump_bb:
                    // Back-edges (succ <= bi) check rem <= 0 and may exit; keep all NZCV live there.
                    out = (bb.succ_taken != 0xff && bb.succ_taken > bi) ? reg.bbs[bb.succ_taken].live_in : FLAG_ALL;
                    break;
                case bb_term_kind::cond_bb:
                    out = ((bb.succ_taken != 0xff && bb.succ_taken > bi) ? reg.bbs[bb.succ_taken].live_in : FLAG_ALL)
                        | ((bb.succ_fall != 0xff && bb.succ_fall > bi) ? reg.bbs[bb.succ_fall].live_in : FLAG_ALL);
                    break;
                default:
                    out = FLAG_ALL;
                    break;
                }
                const std::uint8_t in = static_cast<std::uint8_t>(bb_gen[bi] | (out & ~bb_kill[bi]));
                if (out != bb.live_out || in != bb.live_in) {
                    bb.live_out = out;
                    bb.live_in = in;
                    changed = true;
                }
            }
            if (!changed)
                break;
        }

        for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
            const auto &bb = reg.bbs[bi];
            std::uint8_t live = bb.live_out;
            for (std::int32_t k = static_cast<std::int32_t>(bb.insn_count) - 1; k >= 0; --k) {
                const std::uint32_t pos = bb.first_pos + static_cast<std::uint32_t>(k);
                reg.insns[pos].live_after = live;
                live = static_cast<std::uint8_t>(live & ~insn_flags_written[pos]);
                live |= insn_flags_read[pos];
                if (reg.insns[pos].info & 2u)
                    live = FLAG_ALL;
            }
        }
        return true;
    }
}
