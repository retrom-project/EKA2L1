// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include "jit_lower_common.h"
#include <bit>
#include <cstdint>
#include <cstring>

namespace eka2l1::arm::ekalynx {
    inline void lower_arm_insn(jit_lower_ctx &c, const jit_bb &bb, std::uint32_t k,
        std::uint32_t bi, std::int32_t self_loop_level) {
        auto &e = c.e;
        const auto &ji = c.reg.insns[bb.first_pos + k];
        const auto bits = ji.bits;
        const auto op = static_cast<opcode>(ji.op);
        const std::uint32_t pc = c.reg.base_pc + 4u * ji.idx;

        // If this is the terminating local branch (jump_bb / cond_bb / direct_exit), the BB
        // terminator emits the branch/dispatch after lowering; handle BL/BLX side effects here!
        if (op == opcode::branch) {
            if (ji.cond == 15) {
                // BLX <imm>: unconditional switch to Thumb, lr = pc + 4
                e.i32_const_u(pc + 4u);
                c.set_reg(14);
                e.local_get(L_CPSR);
                e.i32_const(0x20);
                e.i32_or();
                e.local_set(L_CPSR);
                c.emit_const_exit(bb.exit_taken_pc, k + 1);
                return;
            }
            if (ji.info & INSN_INFO_TERM_BRANCH) {
                // Handled by BB terminator emitter below (including BL lr write!).
                return;
            }
            // Mid-BB conditional branch to out-of-page target (inline early exit!).
            const auto off = 2 + (static_cast<std::int32_t>(bits << 8) >> 8);
            const std::uint32_t target_pc = c.reg.base_pc + 4u * static_cast<std::uint32_t>(static_cast<std::int32_t>(ji.idx) + off);
            c.emit_cond_eval(ji.cond);
            e.if_();
            {
                if (bits & (1u << 24)) {
                    e.i32_const_u(pc + 4u);
                    c.set_reg(14);
                }
                c.emit_const_exit(target_pc, k + 1);
            }
            e.end();
            return;
        }

        const bool conditional = (ji.cond < 14);
        if (conditional) {
            c.emit_cond_eval(ji.cond);
            e.if_();
        }

        const unsigned rn = (bits >> 16) & 15u;
        const unsigned rd = (bits >> 12) & 15u;
        const unsigned rs = (bits >> 8) & 15u;
        const unsigned rm = bits & 15u;
        const std::uint8_t live = ji.live_after;

        switch (op) {
        case opcode::hint:
            break;

        case opcode::data: {
            const unsigned kind = (bits >> 21) & 15u;
            const bool imm = (bits & (1u << 25)) != 0;
            const bool set_flags = (bits & (1u << 20)) != 0;
            const bool is_logic = (kind == 0 || kind == 1 || kind == 8 || kind == 9 || kind >= 12);
            bool want_shifter_c = set_flags && is_logic && ((live & FLAG_C) != 0);
            std::uint8_t eff_live = live;

            // Step 1: Compute rhs -> L_T1 (and shifter carry -> L_T4 if want_shifter_c).
            if (imm) {
                const unsigned rot = (bits >> 7) & 30u;
                const std::uint32_t val = std::rotr(bits & 255u, static_cast<int>(rot));
                e.i32_const_u(val);
                e.local_set(L_T1);
                if (want_shifter_c) {
                    if (rot != 0) {
                        e.i32_const(static_cast<std::int32_t>(val >> 31));
                        e.local_set(L_T4);
                    } else {
                        want_shifter_c = false;
                        eff_live &= ~FLAG_C;
                    }
                }
            } else if (!(bits & 16u)) {
                const unsigned st = (bits >> 5) & 3u;
                const unsigned sh = (bits >> 7) & 31u;
                c.get_reg(rm, pc + 8u);
                e.local_set(L_T1);
                if (st == 0 && sh == 0) {
                    if (want_shifter_c) {
                        want_shifter_c = false;
                        eff_live &= ~FLAG_C;
                    }
                } else {
                    c.emit_imm_shift(st, sh, L_T1, L_T1, want_shifter_c, L_T4);
                }
            } else {
                const unsigned st = (bits >> 5) & 3u;
                if (want_shifter_c) {
                    e.local_get(L_CPSR);
                    e.i32_const(29);
                    e.i32_shr_u();
                    e.i32_const(1);
                    e.i32_and();
                    e.local_set(L_T4);
                }
                // Register-shifted operand reads PC+12 when rm == 15!
                c.get_reg(rm, pc + 12u);
                e.local_set(L_T1);
                c.get_reg(rs, pc + 8u);
                e.local_set(L_T2);
                c.emit_reg_shift(st, L_T1, L_T2, L_T1, want_shifter_c, L_T4);
            }

            // Step 2: Load lhs -> L_T0 (if used).
            if (kind != 13 && kind != 15) {
                c.get_reg(rn, pc + 8u);
                e.local_set(L_T0);
            }

            // Step 3: ALU operation -> L_T2 + flags.
            switch (kind) {
            case 0: // AND
            case 8: // TST
                e.local_get(L_T0); e.local_get(L_T1); e.i32_and(); e.local_set(L_T2);
                break;
            case 1: // EOR
            case 9: // TEQ
                e.local_get(L_T0); e.local_get(L_T1); e.i32_xor(); e.local_set(L_T2);
                break;
            case 12: // ORR
                e.local_get(L_T0); e.local_get(L_T1); e.i32_or(); e.local_set(L_T2);
                break;
            case 13: // MOV
                e.local_get(L_T1); e.local_set(L_T2);
                break;
            case 14: // BIC
                e.local_get(L_T0); e.local_get(L_T1); e.i32_const(-1); e.i32_xor(); e.i32_and(); e.local_set(L_T2);
                break;
            case 15: // MVN
                e.local_get(L_T1); e.i32_const(-1); e.i32_xor(); e.local_set(L_T2);
                break;
            case 4:  // ADD
            case 11: // CMN
                e.local_get(L_T0); e.local_get(L_T1); e.i32_add(); e.local_set(L_T2);
                if (set_flags)
                    c.emit_arith_flags(L_T0, L_T1, L_T2, false, false, 0, eff_live);
                break;
            case 2:  // SUB
            case 10: // CMP
                e.local_get(L_T0); e.local_get(L_T1); e.i32_sub(); e.local_set(L_T2);
                if (set_flags)
                    c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, eff_live);
                break;
            case 3: // RSB
                e.local_get(L_T1); e.local_get(L_T0); e.i32_sub(); e.local_set(L_T2);
                if (set_flags)
                    c.emit_arith_flags(L_T1, L_T0, L_T2, true, false, 0, eff_live);
                break;
            case 5: { // ADC
                e.local_get(L_T0); e.i64_extend_i32_u();
                e.local_get(L_T1); e.i64_extend_i32_u();
                e.i64_add();
                e.local_get(L_CPSR); e.i32_const(29); e.i32_shr_u(); e.i32_const(1); e.i32_and();
                e.i64_extend_i32_u();
                e.i64_add();
                e.local_tee(c.l_i64);
                e.i32_wrap_i64();
                e.local_set(L_T2);
                if (set_flags) {
                    if (eff_live & FLAG_C) {
                        e.local_get(c.l_i64); e.i64_const(32); e.i64_shr_u(); e.i32_wrap_i64(); e.local_set(L_T4);
                    }
                    c.emit_arith_flags(L_T0, L_T1, L_T2, false, true, L_T4, eff_live);
                }
                break;
            }
            case 6: { // SBC
                e.local_get(L_T0); e.i64_extend_i32_u();
                e.local_get(L_T1); e.i32_const(-1); e.i32_xor(); e.i64_extend_i32_u();
                e.i64_add();
                e.local_get(L_CPSR); e.i32_const(29); e.i32_shr_u(); e.i32_const(1); e.i32_and();
                e.i64_extend_i32_u();
                e.i64_add();
                e.local_tee(c.l_i64);
                e.i32_wrap_i64();
                e.local_set(L_T2);
                if (set_flags) {
                    if (eff_live & FLAG_C) {
                        e.local_get(c.l_i64); e.i64_const(32); e.i64_shr_u(); e.i32_wrap_i64(); e.local_set(L_T4);
                    }
                    c.emit_arith_flags(L_T0, L_T1, L_T2, true, true, L_T4, eff_live);
                }
                break;
            }
            case 7: { // RSC
                e.local_get(L_T1); e.i64_extend_i32_u();
                e.local_get(L_T0); e.i32_const(-1); e.i32_xor(); e.i64_extend_i32_u();
                e.i64_add();
                e.local_get(L_CPSR); e.i32_const(29); e.i32_shr_u(); e.i32_const(1); e.i32_and();
                e.i64_extend_i32_u();
                e.i64_add();
                e.local_tee(c.l_i64);
                e.i32_wrap_i64();
                e.local_set(L_T2);
                if (set_flags) {
                    if (eff_live & FLAG_C) {
                        e.local_get(c.l_i64); e.i64_const(32); e.i64_shr_u(); e.i32_wrap_i64(); e.local_set(L_T4);
                    }
                    c.emit_arith_flags(L_T1, L_T0, L_T2, true, true, L_T4, eff_live);
                }
                break;
            }
            default:
                break;
            }

            if (set_flags && is_logic) {
                if (want_shifter_c)
                    c.emit_update_nzc(L_T2, L_T4, eff_live);
                else
                    c.emit_update_nz(L_T2, eff_live);
            }

            if (kind < 8 || kind > 11) {
                if (rd == 15) {
                    e.local_get(L_T2);
                    e.i32_const(-4);
                    e.i32_and();
                    e.local_set(L_EXIT_PC);
                    c.emit_sub_rem(k + 1);
                    e.br_exit();
                } else {
                    e.local_get(L_T2);
                    c.set_reg(rd);
                }
            }
            break;
        }

        case opcode::transfer: {
            const bool load = (bits & (1u << 20)) != 0;
            const bool byte = (bits & (1u << 22)) != 0;
            const bool up = (bits & (1u << 23)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool imm_off = (bits & (1u << 25)) == 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);

            // PC-relative literal pool folding (restricted to lit_page == code_page and is_read_only!).
            if (load && !byte && !wb && pre && imm_off && rn == 15 && rd != 15) {
                const std::uint32_t imm = bits & 4095u;
                const std::uint32_t lit_addr = up ? (pc + 8u + imm) : (pc + 8u - imm);
                if ((lit_addr >> 12) == (c.reg.base_pc >> 12) && (lit_addr & 3u) == 0
                    && c.is_read_only && c.is_read_only(lit_addr)) {
                    std::uint32_t lit_val = 0;
                    std::memcpy(&lit_val, c.host_page + (lit_addr & 4095u), 4);
                    e.i32_const_u(lit_val);
                    c.set_reg(rd);
                    break;
                }
            }

            c.get_reg(rn, pc + 8u);
            e.local_set(L_T0);
            if (imm_off) {
                const std::uint32_t imm = bits & 4095u;
                if (imm == 0) {
                    e.local_get(L_T0);
                    e.local_set(L_T2);
                } else {
                    e.local_get(L_T0);
                    e.i32_const_u(imm);
                    up ? e.i32_add() : e.i32_sub();
                    e.local_set(L_T2);
                }
            } else {
                const unsigned st = (bits >> 5) & 3u;
                const unsigned sh = (bits >> 7) & 31u;
                c.get_reg(rm, pc + 8u);
                e.local_set(L_T1);
                c.emit_imm_shift(st, sh, L_T1, L_T1, false, 0);
                e.local_get(L_T0);
                e.local_get(L_T1);
                up ? e.i32_add() : e.i32_sub();
                e.local_set(L_T2);
            }
            // Effective address in L_T0, updated base in L_T2.
            if (pre) {
                e.local_get(L_T2);
                e.local_set(L_T0);
            }
            if (load) {
                c.emit_mem_load(byte ? 1u : 4u, false, L_T0, L_T1, pc, k);
                if (wb && rn < 15) {
                    e.local_get(L_T2);
                    c.set_reg(rn);
                }
                if (rd == 15) {
                    c.emit_interwork_exit(L_T1, k + 1);
                } else {
                    e.local_get(L_T1);
                    c.set_reg(rd);
                }
            } else {
                c.get_reg(rd, pc + 8u);
                e.local_set(L_T1);
                c.emit_mem_store(byte ? 1u : 4u, L_T0, L_T1, pc, k);
                if (wb && rn < 15) {
                    e.local_get(L_T2);
                    c.set_reg(rn);
                }
            }
            break;
        }

        case opcode::half: {
            const bool load = (bits & (1u << 20)) != 0;
            const bool imm = (bits & (1u << 22)) != 0;
            const bool up = (bits & (1u << 23)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);
            const unsigned hkind = (bits >> 5) & 3u; // 1=H, 2=SB, 3=SH

            c.get_reg(rn, pc + 8u);
            e.local_set(L_T0);
            if (imm) {
                const std::uint32_t off = ((bits >> 4) & 0xf0u) | (bits & 15u);
                e.local_get(L_T0);
                if (off) {
                    e.i32_const_u(off);
                    up ? e.i32_add() : e.i32_sub();
                }
                e.local_set(L_T2);
            } else {
                e.local_get(L_T0);
                c.get_reg(rm, pc + 8u);
                up ? e.i32_add() : e.i32_sub();
                e.local_set(L_T2);
            }
            if (pre) {
                e.local_get(L_T2);
                e.local_set(L_T0);
            }
            if (load) {
                const std::uint32_t w = (hkind == 2) ? 1u : 2u;
                const bool sgn = (hkind == 2 || hkind == 3);
                c.emit_mem_load(w, sgn, L_T0, L_T1, pc, k);
                if (wb && rn < 15) {
                    e.local_get(L_T2);
                    c.set_reg(rn);
                }
                if (rd < 15) {
                    e.local_get(L_T1);
                    c.set_reg(rd);
                }
            } else {
                c.get_reg(rd, pc + 8u);
                e.local_set(L_T1);
                c.emit_mem_store(2u, L_T0, L_T1, pc, k);
                if (wb && rn < 15) {
                    e.local_get(L_T2);
                    c.set_reg(rn);
                }
            }
            break;
        }

        case opcode::double_transfer: {
            const bool store = (bits & 32u) != 0;
            const bool imm = (bits & (1u << 22)) != 0;
            const bool up = (bits & (1u << 23)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const bool wb = !pre || ((bits & (1u << 21)) != 0);

            c.get_reg(rn, pc + 8u);
            e.local_set(L_T0);
            if (imm) {
                const std::uint32_t off = ((bits >> 4) & 0xf0u) | (bits & 15u);
                e.local_get(L_T0);
                if (off) {
                    e.i32_const_u(off);
                    up ? e.i32_add() : e.i32_sub();
                }
                e.local_set(L_T2);
            } else {
                e.local_get(L_T0);
                c.get_reg(rm, pc + 8u);
                up ? e.i32_add() : e.i32_sub();
                e.local_set(L_T2);
            }
            if (pre) {
                e.local_get(L_T2);
                e.local_set(L_T0);
            }
            c.emit_ftlb_check(L_T0, 8u, store);
            e.if_();
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(L_T0);
                e.i32_add();
                e.local_set(L_T4);
                if (store) {
                    e.local_get(L_T4); c.get_reg(rd, pc + 8u); e.i32_store(0, 0);
                    e.local_get(L_T4); c.get_reg(rd + 1, pc + 8u); e.i32_store(4, 0);
                    if (wb && rn < 15) {
                        e.local_get(L_T2);
                        c.set_reg(rn);
                    }
                } else {
                    if (wb && rn < 15) {
                        e.local_get(L_T2);
                        c.set_reg(rn);
                    }
                    e.local_get(L_T4); e.i32_load(0, 0); c.set_reg(rd);
                    e.local_get(L_T4); e.i32_load(4, 0); c.set_reg(rd + 1);
                }
            }
            e.else_();
            {
                c.emit_fault_exit(pc, k);
            }
            e.end();
            break;
        }

        case opcode::multiple: {
            const unsigned mask = bits & 0xffffu;
            const std::uint32_t count = static_cast<std::uint32_t>(std::popcount(mask));
            const std::uint32_t bytes = 4u * count;
            const bool load = (bits & (1u << 20)) != 0;
            const bool wb = (bits & (1u << 21)) != 0;
            const bool up = (bits & (1u << 23)) != 0;
            const bool pre = (bits & (1u << 24)) != 0;
            const std::int32_t start_off = (up ? 0 : -static_cast<std::int32_t>(bytes)) + (up == pre ? 4 : 0);
            const std::int32_t wb_off = up ? static_cast<std::int32_t>(bytes) : -static_cast<std::int32_t>(bytes);

            c.get_reg(rn, pc + 8u);
            e.local_tee(L_T2); // save original base in L_T2
            if (start_off != 0) {
                e.i32_const(start_off);
                e.i32_add();
            }
            e.local_set(L_T0); // start_addr in L_T0

            c.emit_ftlb_check(L_T0, bytes, !load);
            e.if_();
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(L_T0);
                e.i32_add();
                e.local_set(L_T4); // host_ptr in L_T4

                std::uint32_t word_off = 0;
                for (unsigned m = mask; m; m &= m - 1, word_off += 4u) {
                    const unsigned r = static_cast<unsigned>(std::countr_zero(m));
                    if (load) {
                        e.local_get(L_T4);
                        e.i32_load(word_off, 0);
                        if (r == 15)
                            e.local_set(L_T1);
                        else
                            c.set_reg(r);
                    } else {
                        e.local_get(L_T4);
                        if (r == rn)
                            e.local_get(L_T2); // store original base value
                        else
                            c.get_reg(r, pc + 8u);
                        e.i32_store(word_off, 0);
                    }
                }
                if (wb && rn < 15 && !(load && (mask & (1u << rn)))) {
                    e.local_get(L_T2);
                    e.i32_const(wb_off);
                    e.i32_add();
                    c.set_reg(rn);
                }
                if (load && (mask & 0x8000u)) {
                    c.emit_interwork_exit(L_T1, k + 1);
                }
            }
            e.else_();
            {
                c.emit_fault_exit(pc, k);
            }
            e.end();
            break;
        }

        case opcode::exchange: {
            c.get_reg(rm, pc + 8u);
            e.local_set(L_T0);
            if ((bits & 0x30u) == 0x30u) {
                e.i32_const_u(pc + 4u);
                c.set_reg(14);
            }
            c.emit_interwork_exit(L_T0, k + 1);
            break;
        }

        case opcode::multiply: {
            c.get_reg(rm, pc + 8u);
            c.get_reg(rs, pc + 8u);
            e.i32_mul();
            if (bits & (1u << 21)) {
                c.get_reg(rd, pc + 8u);
                e.i32_add();
            }
            e.local_tee(L_T0);
            c.set_reg(rn);
            if (bits & (1u << 20))
                c.emit_update_nz(L_T0, live);
            break;
        }

        case opcode::long_multiply: {
            const bool is_signed = (bits & (1u << 22)) != 0;
            const bool acc = (bits & (1u << 21)) != 0;
            const bool set_flags = (bits & (1u << 20)) != 0;

            c.get_reg(rm, pc + 8u);
            is_signed ? e.i64_extend_i32_s() : e.i64_extend_i32_u();
            c.get_reg(rs, pc + 8u);
            is_signed ? e.i64_extend_i32_s() : e.i64_extend_i32_u();
            e.i64_mul();
            if (acc) {
                c.get_reg(rn, pc + 8u);
                e.i64_extend_i32_u();
                e.i64_const(32);
                e.i64_shl();
                c.get_reg(rd, pc + 8u);
                e.i64_extend_i32_u();
                e.i64_or();
                e.i64_add();
            }
            e.local_tee(c.l_i64);
            e.i32_wrap_i64();
            c.set_reg(rd);
            e.local_get(c.l_i64);
            e.i64_const(32);
            e.i64_shr_u();
            e.i32_wrap_i64();
            e.local_tee(L_T0);
            c.set_reg(rn);

            if (set_flags && (live & (FLAG_N | FLAG_Z))) {
                std::uint32_t clear = 0;
                if (live & FLAG_N) clear |= 0x80000000u;
                if (live & FLAG_Z) clear |= 0x40000000u;
                e.local_get(L_CPSR);
                e.i32_const_u(~clear);
                e.i32_and();
                if (live & FLAG_N) {
                    e.local_get(L_T0);
                    e.i32_const_u(0x80000000u);
                    e.i32_and();
                    e.i32_or();
                }
                if (live & FLAG_Z) {
                    e.local_get(c.l_i64);
                    e.i64_eqz();
                    e.i32_const(30);
                    e.i32_shl();
                    e.i32_or();
                }
                e.local_set(L_CPSR);
            }
            break;
        }

        case opcode::count_leading_zeros:
            c.get_reg(rm, pc + 8u);
            e.i32_clz();
            c.set_reg(rd);
            break;

        case opcode::reverse_bytes: {
            c.get_reg(rm, pc + 8u);
            e.local_set(L_T0);
            if (!(bits & 128u)) {
                // REV
                e.local_get(L_T0); e.i32_const_u(0xff00ff00u); e.i32_and(); e.i32_const(8); e.i32_rotl();
                e.local_get(L_T0); e.i32_const_u(0x00ff00ffu); e.i32_and(); e.i32_const(8); e.i32_rotr();
                e.i32_or();
                c.set_reg(rd);
            } else {
                // REV16 / REVSH
                e.local_get(L_T0); e.i32_const_u(0x00ff00ffu); e.i32_and(); e.i32_const(8); e.i32_shl();
                e.local_get(L_T0); e.i32_const_u(0xff00ff00u); e.i32_and(); e.i32_const(8); e.i32_shr_u();
                e.i32_or();
                if (bits & (1u << 22))
                    e.i32_extend16_s();
                c.set_reg(rd);
            }
            break;
        }

        case opcode::extend: {
            const unsigned rot = ((bits >> 10) & 3u) * 8u;
            const bool sign = (bits & (1u << 22)) == 0;
            const unsigned ekind = (bits >> 20) & 3u;
            c.get_reg(rm, pc + 8u);
            if (rot) {
                e.i32_const(static_cast<std::int32_t>(rot));
                e.i32_rotr();
            }
            e.local_set(L_T0);
            if (ekind == 0) {
                // SXTB16 / UXTB16 / SXTAB16 / UXTAB16
                if (rn == 15) {
                    e.i32_const(0);
                    e.local_set(L_T1);
                } else {
                    c.get_reg(rn, pc + 8u);
                    e.local_set(L_T1);
                }
                // low16 = (base + ext8(val)) & 0xffff
                e.local_get(L_T1);
                e.local_get(L_T0);
                if (sign) e.i32_extend8_s(); else { e.i32_const(0xff); e.i32_and(); }
                e.i32_add();
                e.i32_const(0xffff);
                e.i32_and();
                // high16 = ((base >>> 16) + ext8(val >>> 16)) << 16
                e.local_get(L_T1); e.i32_const(16); e.i32_shr_u();
                e.local_get(L_T0); e.i32_const(16); e.i32_shr_u();
                if (sign) e.i32_extend8_s(); else { e.i32_const(0xff); e.i32_and(); }
                e.i32_add();
                e.i32_const(16);
                e.i32_shl();
                e.i32_or();
                c.set_reg(rd);
            } else {
                e.local_get(L_T0);
                if (ekind == 2) {
                    if (sign) e.i32_extend8_s(); else { e.i32_const(0xff); e.i32_and(); }
                } else {
                    if (sign) e.i32_extend16_s(); else { e.i32_const(0xffff); e.i32_and(); }
                }
                if (rn != 15) {
                    c.get_reg(rn, pc + 8u);
                    e.i32_add();
                }
                c.set_reg(rd);
            }
            break;
        }

        case opcode::pack_halves: {
            const unsigned amount = (bits >> 7) & 31u;
            if (bits & 64u) {
                // PKHTB
                c.get_reg(rn, pc + 8u); e.i32_const_u(0xffff0000u); e.i32_and();
                c.get_reg(rm, pc + 8u); e.i32_const(amount ? static_cast<std::int32_t>(amount) : 31); e.i32_shr_s();
                e.i32_const(0xffff); e.i32_and();
                e.i32_or();
            } else {
                // PKHBT
                c.get_reg(rn, pc + 8u); e.i32_const(0xffff); e.i32_and();
                c.get_reg(rm, pc + 8u);
                if (amount) { e.i32_const(static_cast<std::int32_t>(amount)); e.i32_shl(); }
                e.i32_const_u(0xffff0000u); e.i32_and();
                e.i32_or();
            }
            c.set_reg(rd);
            break;
        }

        case opcode::select_bytes: {
            // Build byte mask from CPSR GE[3:0] (bits 19..16)
            e.i32_const(0);
            for (unsigned i = 0; i < 4; ++i) {
                e.i32_const_u(0xffu << (8u * i));
                e.i32_const(0);
                e.local_get(L_CPSR);
                e.i32_const_u(1u << (16u + i));
                e.i32_and();
                e.select();
                e.i32_or();
            }
            e.local_set(L_T0);
            c.get_reg(rn, pc + 8u); e.local_get(L_T0); e.i32_and();
            c.get_reg(rm, pc + 8u); e.local_get(L_T0); e.i32_const(-1); e.i32_xor(); e.i32_and();
            e.i32_or();
            c.set_reg(rd);
            break;
        }

        case opcode::read_status:
            e.local_get(L_CPSR);
            c.set_reg(rd);
            break;

        case opcode::write_flags: {
            const std::uint32_t mask = user_status_mask(bits);
            if (mask) {
                e.local_get(L_CPSR);
                e.i32_const_u(~mask);
                e.i32_and();
                if (bits & (1u << 25)) {
                    const std::uint32_t val = std::rotr(bits & 255u, static_cast<int>((bits >> 7) & 30u));
                    e.i32_const_u(val & mask);
                } else {
                    c.get_reg(rm, pc + 8u);
                    e.i32_const_u(mask);
                    e.i32_and();
                }
                e.i32_or();
                e.local_set(L_CPSR);
            }
            break;
        }

        case opcode::thread_id:
            if (bits & (1u << 20)) {
                e.local_get(L_CTX);
                e.i32_load(JIT_OFF_UPRW, 2);
                c.set_reg(rd);
            } else {
                e.local_get(L_CTX);
                c.get_reg(rd, pc + 8u);
                e.i32_store(JIT_OFF_UPRW, 2);
            }
            break;

        case opcode::vfp_move: {
            const std::uint32_t widx = vfp_move_word(bits);
            if (bits & (1u << 20)) {
                e.local_get(L_CTX);
                e.i32_load(JIT_OFF_FPU + 4u * widx, 2);
                c.set_reg(rd);
            } else {
                e.local_get(L_CTX);
                c.get_reg(rd, pc + 8u);
                e.i32_store(JIT_OFF_FPU + 4u * widx, 2);
            }
            break;
        }

        case opcode::vfp_move_double: {
            const std::uint32_t first = vfp_move_pair(bits);
            if (bits & (1u << 20)) {
                e.local_get(L_CTX); e.i32_load(JIT_OFF_FPU + 4u * first, 2); c.set_reg(rd);
                e.local_get(L_CTX); e.i32_load(JIT_OFF_FPU + 4u * (first + 1u), 2); c.set_reg(rn);
            } else {
                e.local_get(L_CTX); c.get_reg(rd, pc + 8u); e.i32_store(JIT_OFF_FPU + 4u * first, 2);
                e.local_get(L_CTX); c.get_reg(rn, pc + 8u); e.i32_store(JIT_OFF_FPU + 4u * (first + 1u), 2);
            }
            break;
        }

        case opcode::vfp_status:
            if (!(bits & (1u << 20))) {
                e.local_get(L_CTX);
                c.get_reg(rd, pc + 8u);
                e.i32_store(JIT_OFF_FPSCR, 2);
            } else if (rd == 15) {
                e.local_get(L_CPSR);
                e.i32_const_u(0x0fffffffu);
                e.i32_and();
                e.local_get(L_CTX);
                e.i32_load(JIT_OFF_FPSCR, 2);
                e.i32_const_u(0xf0000000u);
                e.i32_and();
                e.i32_or();
                e.local_set(L_CPSR);
            } else {
                e.local_get(L_CTX);
                e.i32_load(JIT_OFF_FPSCR, 2);
                c.set_reg(rd);
            }
            break;

        case opcode::vfp_int_to_double: {
            const std::uint32_t dst = 2u * rd + ((bits & (1u << 22)) ? 32u : 0u);
            const std::uint32_t src = 2u * rm + ((bits >> 5) & 1u);
            const bool is_signed = (bits & 128u) != 0;
            e.local_get(L_CTX);
            e.local_get(L_CTX);
            e.i32_load(JIT_OFF_FPU + 4u * src, 2);
            is_signed ? e.f64_convert_i32_s() : e.f64_convert_i32_u();
            e.f64_store(JIT_OFF_FPU + 4u * dst, 2);
            break;
        }

        case opcode::vfp_arithmetic:
            e.local_get(L_CTX);
            e.i32_const_u(bits);
            e.call(WASM_FN_VFP);
            break;

        case opcode::vfp_transfer:
        case opcode::vfp_multiple: {
            const bool multiple = (op == opcode::vfp_multiple);
            const bool load = (bits & (1u << 20)) != 0;
            const bool wide = (bits & (1u << 8)) != 0;
            const bool up = (bits & (1u << 23)) != 0;
            const bool wb = multiple && ((bits & (1u << 21)) != 0);
            const unsigned high = (bits >> 22) & 1u;
            const std::uint32_t first = 2u * rd + (wide ? 32u * high : high);
            const std::uint32_t offset = (bits & 255u) * 4u;
            const std::uint32_t count = multiple ? vfp_payload_words(bits) : (wide ? 2u : 1u);
            const std::uint32_t bytes = 4u * count;

            if (rn == 15) {
                e.i32_const_u((pc + 8u) & ~3u);
            } else {
                c.get_reg(rn, pc + 8u);
            }
            e.local_tee(L_T0);
            if (offset) {
                e.i32_const_u(offset);
                up ? e.i32_add() : e.i32_sub();
            }
            e.local_set(L_T2); // updated
            if (!(multiple && up)) {
                e.local_get(L_T2);
                e.local_set(L_T0); // effective addr
            }
            c.emit_ftlb_check(L_T0, bytes, !load);
            e.if_();
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(L_T0);
                e.i32_add();
                e.local_set(L_T4);
                for (std::uint32_t i = 0; i < count; ++i) {
                    if (load) {
                        e.local_get(L_CTX);
                        e.local_get(L_T4);
                        e.i32_load(4u * i, 0);
                        e.i32_store(JIT_OFF_FPU + 4u * (first + i), 2);
                    } else {
                        e.local_get(L_T4);
                        e.local_get(L_CTX);
                        e.i32_load(JIT_OFF_FPU + 4u * (first + i), 2);
                        e.i32_store(4u * i, 0);
                    }
                }
                if (wb && rn < 15) {
                    e.local_get(L_T2);
                    c.set_reg(rn);
                }
            }
            e.else_();
            {
                c.emit_fault_exit(pc, k);
            }
            e.end();
            break;
        }

        default:
            break;
        }

        if (conditional) {
            e.end();
        }
        (void)bi;
        (void)self_loop_level;
    }

    inline void lower_arm_bb_terminator(jit_lower_ctx &c, std::uint32_t bi, std::int32_t self_loop_level) {
        auto &e = c.e;
        const auto &bb = c.reg.bbs[bi];
        if (bb.insn_count == 0) {
            c.emit_const_exit(bb.exit_fall_pc, 0);
            return;
        }
        const auto &last_ji = c.reg.insns[bb.first_pos + bb.insn_count - 1];
        const std::uint32_t last_pc = c.reg.base_pc + 4u * last_ji.idx;

        switch (bb.term) {
        case bb_term_kind::dynamic_exit:
            // Unconditional dynamic exit instruction already emitted rem sub + br_exit!
            break;

        case bb_term_kind::direct_exit:
            if (last_ji.cond == 15) {
                // BLX imm already emitted lr, cpsr.T, rem sub, br_exit!
                break;
            }
            if (bb.term_is_call) {
                e.i32_const_u(last_pc + 4u);
                c.set_reg(14);
            }
            c.emit_const_exit(bb.exit_taken_pc, bb.insn_count);
            break;

        case bb_term_kind::fallthrough_exit:
            c.emit_const_exit(bb.exit_fall_pc, bb.insn_count);
            break;

        case bb_term_kind::jump_bb:
            if (bb.term_is_call) {
                e.i32_const_u(last_pc + 4u);
                c.set_reg(14);
            }
            c.emit_sub_rem(bb.insn_count);
            c.emit_bb_jump(bi, bb.succ_taken, self_loop_level, 4u);
            break;

        case bb_term_kind::cond_bb:
            c.emit_sub_rem(bb.insn_count);
            c.emit_cond_eval(bb.term_cond);
            e.if_();
            {
                if (bb.term_is_call) {
                    e.i32_const_u(last_pc + 4u);
                    c.set_reg(14);
                }
                if (bb.succ_taken != 0xff) {
                    c.emit_bb_jump(bi, bb.succ_taken, self_loop_level, 4u);
                } else {
                    e.i32_const_u(bb.exit_taken_pc);
                    e.local_set(L_EXIT_PC);
                    e.br_exit();
                }
            }
            e.end();
            // Fallthrough path
            if (bb.succ_fall != 0xff) {
                c.emit_bb_jump(bi, bb.succ_fall, self_loop_level, 4u);
            } else {
                e.i32_const_u(bb.exit_fall_pc);
                e.local_set(L_EXIT_PC);
                e.br_exit();
            }
            break;
        }
    }

    inline void compile_arm_region_to_wasm(wasm_emit &e, const jit_region &reg,
        const std::uint8_t *host_page, const std::function<bool(std::uint32_t)> &is_read_only,
        std::uint32_t &out_i32_locals, std::uint32_t &out_i64_locals) {
        e.reset();
        jit_lower_ctx c { e, reg, host_page, is_read_only };
        c.init_locals();
        out_i32_locals = c.num_i32_locals;
        out_i64_locals = 1;

        c.emit_prologue();

        // Outer exit block wrapping the entire region; all exits branch here to the shared epilogue.
        e.exit_level = e.block();

        if (reg.num_bbs == 1) {
            const auto &bb = reg.bbs[0];
            const bool is_self_loop = (bb.succ_taken == 0 || bb.succ_fall == 0);
            std::int32_t self_level = -1;
            if (is_self_loop)
                self_level = e.loop();
            for (std::uint32_t k = 0; k < bb.insn_count; ++k)
                lower_arm_insn(c, bb, k, 0, self_level);
            lower_arm_bb_terminator(c, 0, self_level);
            if (is_self_loop)
                e.end();
        } else {
            // Multi-BB structured br_table dispatcher.
            e.i32_const(0);
            e.local_set(L_BB);
            e.dispatch_level = e.loop();

            // Open N nested blocks: innermost is $b0, outermost is $b_{N-1}.
            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi)
                e.block();

            e.local_get(L_BB);
            e.br_table(reg.num_bbs);

            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
                e.end(); // Close $b_{bi}: code for BB bi starts right here!
                const auto &bb = reg.bbs[bi];
                const bool is_self_loop = (bb.succ_taken == bi || bb.succ_fall == bi);
                std::int32_t self_level = -1;
                if (is_self_loop)
                    self_level = e.loop();
                for (std::uint32_t k = 0; k < bb.insn_count; ++k)
                    lower_arm_insn(c, bb, k, bi, self_level);
                lower_arm_bb_terminator(c, bi, self_level);
                if (is_self_loop)
                    e.end();
                e.unreachable();
            }

            e.end(); // Close $dispatch loop
        }

        e.end(); // Close $exit block
        c.emit_epilogue();
    }
}
