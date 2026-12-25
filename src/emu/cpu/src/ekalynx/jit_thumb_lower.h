// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include "jit_lower_common.h"
#include "thumb.h"
#include <bit>
#include <cstdint>
#include <cstring>

namespace eka2l1::arm::ekalynx {
    inline void lower_thumb_insn(jit_lower_ctx &c, const jit_bb &bb, std::uint32_t k,
        std::uint32_t bi, std::int32_t self_loop_level) {
        auto &e = c.e;
        const auto &ji = c.reg.insns[bb.first_pos + k];
        const auto half = static_cast<std::uint16_t>(ji.bits);
        const auto op = thumb::decode(half);
        const std::uint32_t pc = c.reg.base_pc + 2u * ji.idx;
        const std::uint8_t live = ji.live_after;

        using enum thumb::code;
        if ((op.kind == branch || op.kind == branch_cond || op.kind == call_lo)
            && (ji.info & INSN_INFO_TERM_BRANCH)) {
            return;
        }
        if (op.kind == branch_cond) {
            // Mid-BB conditional branch to out-of-region target (inline early exit!).
            const auto target_idx = static_cast<std::int32_t>(ji.idx) + 2 + static_cast<std::int8_t>(op.rhs);
            const std::uint32_t target_pc = c.reg.base_pc + static_cast<std::uint32_t>(target_idx * 2);
            c.emit_cond_eval(op.dst);
            e.if_();
            {
                c.emit_const_exit(target_pc, k + 1);
            }
            e.end();
            return;
        }

        switch (op.kind) {
        case hint:
            break;

        case lsl:
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            if (op.rhs == 0) {
                e.local_get(L_T0);
                c.set_reg(op.dst);
                c.emit_update_nz(L_T0, live);
            } else {
                const bool want_c = (live & FLAG_C) != 0;
                c.emit_imm_shift(0, op.rhs, L_T0, L_T2, want_c, L_T4);
                e.local_get(L_T2);
                c.set_reg(op.dst);
                if (want_c)
                    c.emit_update_nzc(L_T2, L_T4, live);
                else
                    c.emit_update_nz(L_T2, live);
            }
            break;

        case lsr:
        case asr: {
            const unsigned st = (op.kind == lsr) ? 1u : 2u;
            const bool want_c = (live & FLAG_C) != 0;
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            c.emit_imm_shift(st, op.rhs, L_T0, L_T2, want_c, L_T4);
            e.local_get(L_T2);
            c.set_reg(op.dst);
            if (want_c)
                c.emit_update_nzc(L_T2, L_T4, live);
            else
                c.emit_update_nz(L_T2, live);
            break;
        }

        case lsl_r:
        case lsr_r:
        case asr_r:
        case ror: {
            const unsigned st = (op.kind == ror)
                ? 3u
                : (static_cast<unsigned>(op.kind) - static_cast<unsigned>(lsl_r));
            const bool want_c = (live & FLAG_C) != 0;
            if (want_c) {
                e.local_get(L_CPSR);
                e.i32_const(29);
                e.i32_shr_u();
                e.i32_const(1);
                e.i32_and();
                e.local_set(L_T4);
            }
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            e.local_get(c.reg_local[op.rhs]);
            e.local_set(L_T1);
            c.emit_reg_shift(st, L_T0, L_T1, L_T2, want_c, L_T4);
            e.local_get(L_T2);
            c.set_reg(op.dst);
            if (want_c)
                c.emit_update_nzc(L_T2, L_T4, live);
            else
                c.emit_update_nz(L_T2, live);
            break;
        }

        case add:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1);
            e.i32_add();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_arith_flags(L_T0, L_T1, L_T2, false, false, 0, live);
            break;

        case sub:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1);
            e.i32_sub();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, live);
            break;

        case add_i:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.i32_const_u(op.rhs); e.local_tee(L_T1);
            e.i32_add();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_arith_flags(L_T0, L_T1, L_T2, false, false, 0, live);
            break;

        case sub_i:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.i32_const_u(op.rhs); e.local_tee(L_T1);
            e.i32_sub();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, live);
            break;

        case mov_i:
            e.i32_const_u(op.rhs);
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case cmp_i:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.i32_const_u(op.rhs); e.local_tee(L_T1);
            e.i32_sub();
            e.local_set(L_T2);
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, live);
            break;

        case cmp:
        case cmp_high:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1);
            e.i32_sub();
            e.local_set(L_T2);
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, live);
            break;

        case cmn:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0);
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1);
            e.i32_add();
            e.local_set(L_T2);
            c.emit_arith_flags(L_T0, L_T1, L_T2, false, false, 0, live);
            break;

        case adc:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0); e.i64_extend_i32_u();
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1); e.i64_extend_i32_u();
            e.i64_add();
            e.local_get(L_CPSR); e.i32_const(29); e.i32_shr_u(); e.i32_const(1); e.i32_and();
            e.i64_extend_i32_u();
            e.i64_add();
            e.local_tee(c.l_i64);
            e.i32_wrap_i64();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            if (live & FLAG_C) {
                e.local_get(c.l_i64); e.i64_const(32); e.i64_shr_u(); e.i32_wrap_i64(); e.local_set(L_T4);
            }
            c.emit_arith_flags(L_T0, L_T1, L_T2, false, true, L_T4, live);
            break;

        case sbc:
            e.local_get(c.reg_local[op.lhs]); e.local_tee(L_T0); e.i64_extend_i32_u();
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1); e.i32_const(-1); e.i32_xor(); e.i64_extend_i32_u();
            e.i64_add();
            e.local_get(L_CPSR); e.i32_const(29); e.i32_shr_u(); e.i32_const(1); e.i32_and();
            e.i64_extend_i32_u();
            e.i64_add();
            e.local_tee(c.l_i64);
            e.i32_wrap_i64();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            if (live & FLAG_C) {
                e.local_get(c.l_i64); e.i64_const(32); e.i64_shr_u(); e.i32_wrap_i64(); e.local_set(L_T4);
            }
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, true, L_T4, live);
            break;

        case neg:
            e.i32_const(0); e.local_tee(L_T0);
            e.local_get(c.reg_local[op.rhs]); e.local_tee(L_T1);
            e.i32_sub();
            e.local_tee(L_T2);
            c.set_reg(op.dst);
            c.emit_arith_flags(L_T0, L_T1, L_T2, true, false, 0, live);
            break;

        case bit_and:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_and();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case tst:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_and();
            e.local_set(L_T2);
            c.emit_update_nz(L_T2, live);
            break;

        case bit_xor:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_xor();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case bit_or:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_or();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case bic:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_const(-1); e.i32_xor(); e.i32_and();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case mvn:
            e.local_get(c.reg_local[op.rhs]); e.i32_const(-1); e.i32_xor();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case mul:
            e.local_get(c.reg_local[op.lhs]); e.local_get(c.reg_local[op.rhs]); e.i32_mul();
            e.local_tee(L_T2); c.set_reg(op.dst);
            c.emit_update_nz(L_T2, live);
            break;

        case mov:
            e.local_get(c.reg_local[op.rhs]);
            c.set_reg(op.dst);
            break;

        case add_high:
            e.local_get(c.reg_local[op.dst]);
            e.local_get(c.reg_local[op.rhs]);
            e.i32_add();
            c.set_reg(op.dst);
            break;

        case sxth:
            e.local_get(c.reg_local[op.lhs]); e.i32_extend16_s(); c.set_reg(op.dst);
            break;
        case sxtb:
            e.local_get(c.reg_local[op.lhs]); e.i32_extend8_s(); c.set_reg(op.dst);
            break;
        case uxth:
            e.local_get(c.reg_local[op.lhs]); e.i32_const(0xffff); e.i32_and(); c.set_reg(op.dst);
            break;
        case uxtb:
            e.local_get(c.reg_local[op.lhs]); e.i32_const(0xff); e.i32_and(); c.set_reg(op.dst);
            break;

        case adr:
            if (op.lhs == 15) {
                e.i32_const_u(((pc + 4u) & ~3u) + 4u * op.rhs);
            } else {
                e.local_get(c.reg_local[op.lhs]);
                if (op.rhs) {
                    e.i32_const_u(4u * op.rhs);
                    e.i32_add();
                }
            }
            c.set_reg(op.dst);
            break;

        case sp_add:
            e.local_get(c.reg_local[13]);
            e.i32_const_u(4u * op.rhs);
            e.i32_add();
            c.set_reg(13);
            break;

        case sp_sub:
            e.local_get(c.reg_local[13]);
            e.i32_const_u(4u * op.rhs);
            e.i32_sub();
            c.set_reg(13);
            break;

        case ldr_pc: {
            const std::uint32_t lit_addr = ((pc + 4u) & ~3u) + 4u * op.rhs;
            if ((lit_addr >> 12) == (c.reg.base_pc >> 12) && (lit_addr & 3u) == 0
                && c.is_read_only && c.is_read_only(lit_addr)) {
                std::uint32_t lit_val = 0;
                std::memcpy(&lit_val, c.host_page + (lit_addr & 4095u), 4);
                e.i32_const_u(lit_val);
                c.set_reg(op.dst);
                break;
            }
            e.i32_const_u(lit_addr);
            e.local_set(L_T0);
            c.emit_mem_load(4u, false, L_T0, L_T1, pc, k);
            e.local_get(L_T1);
            c.set_reg(op.dst);
            break;
        }

        case ldr:
        case ldrh:
        case ldrb: {
            const std::uint32_t w = (op.kind == ldr) ? 4u : (op.kind == ldrh ? 2u : 1u);
            e.local_get(c.reg_local[op.lhs]);
            if (op.rhs) {
                e.i32_const_u(w * op.rhs);
                e.i32_add();
            }
            e.local_set(L_T0);
            c.emit_mem_load(w, false, L_T0, L_T1, pc, k);
            e.local_get(L_T1);
            c.set_reg(op.dst);
            break;
        }

        case str:
        case strh:
        case strb: {
            const std::uint32_t w = (op.kind == str) ? 4u : (op.kind == strh ? 2u : 1u);
            e.local_get(c.reg_local[op.lhs]);
            if (op.rhs) {
                e.i32_const_u(w * op.rhs);
                e.i32_add();
            }
            e.local_set(L_T0);
            e.local_get(c.reg_local[op.dst]);
            e.local_set(L_T1);
            c.emit_mem_store(w, L_T0, L_T1, pc, k);
            break;
        }

        case ldr_r:
        case ldrh_r:
        case ldrb_r:
        case ldrsb_r:
        case ldrsh_r: {
            const std::uint32_t w = (op.kind == ldr_r) ? 4u
                : ((op.kind == ldrh_r || op.kind == ldrsh_r) ? 2u : 1u);
            const bool sgn = (op.kind == ldrsb_r || op.kind == ldrsh_r);
            e.local_get(c.reg_local[op.lhs]);
            e.local_get(c.reg_local[op.rhs]);
            e.i32_add();
            e.local_set(L_T0);
            c.emit_mem_load(w, sgn, L_T0, L_T1, pc, k);
            e.local_get(L_T1);
            c.set_reg(op.dst);
            break;
        }

        case str_r:
        case strh_r:
        case strb_r: {
            const std::uint32_t w = (op.kind == str_r) ? 4u : (op.kind == strh_r ? 2u : 1u);
            e.local_get(c.reg_local[op.lhs]);
            e.local_get(c.reg_local[op.rhs]);
            e.i32_add();
            e.local_set(L_T0);
            e.local_get(c.reg_local[op.dst]);
            e.local_set(L_T1);
            c.emit_mem_store(w, L_T0, L_T1, pc, k);
            break;
        }

        case ldr_post:
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            c.emit_mem_load(4u, false, L_T0, L_T1, pc, k);
            e.local_get(L_T0);
            e.i32_const(4);
            e.i32_add();
            c.set_reg(op.lhs);
            e.local_get(L_T1);
            c.set_reg(op.dst);
            break;

        case str_post:
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            e.local_get(c.reg_local[op.dst]);
            e.local_set(L_T1);
            c.emit_mem_store(4u, L_T0, L_T1, pc, k);
            e.local_get(L_T0);
            e.i32_const(4);
            e.i32_add();
            c.set_reg(op.lhs);
            break;

        case push_range:
        case pop_range: {
            const bool load = (op.kind == pop_range);
            const std::uint32_t count = op.rhs >> 4;
            const std::uint32_t start = op.rhs & 7u;
            const std::uint32_t bytes = 4u * (count + op.dst);

            e.local_get(c.reg_local[13]);
            e.local_tee(L_T2);
            if (!load) {
                e.i32_const_u(bytes);
                e.i32_sub();
            }
            e.local_set(L_T0);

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
                        e.local_get(L_T4); e.i32_load(4u * i, 0); c.set_reg(start + i);
                    } else {
                        e.local_get(L_T4); e.local_get(c.reg_local[start + i]); e.i32_store(4u * i, 0);
                    }
                }
                if (op.dst) {
                    if (load) {
                        e.local_get(L_T4); e.i32_load(4u * count, 0); e.local_set(L_T1);
                    } else {
                        e.local_get(L_T4); e.local_get(c.reg_local[14]); e.i32_store(4u * count, 0);
                    }
                }
                if (load) {
                    e.local_get(L_T2); e.i32_const_u(bytes); e.i32_add(); c.set_reg(13);
                    if (op.dst)
                        c.emit_interwork_exit(L_T1, k + 1);
                } else {
                    e.local_get(L_T0); c.set_reg(13);
                }
            }
            e.else_();
            {
                c.emit_fault_exit(pc, k);
            }
            e.end();
            break;
        }

        case multi_load:
        case multi_store: {
            const bool stack = (op.lhs == 13);
            const bool load = (op.kind == multi_load);
            const unsigned mask = op.rhs | (static_cast<unsigned>(op.dst) << (load ? 15u : 14u));
            const std::uint32_t bytes = 4u * static_cast<std::uint32_t>(std::popcount(mask));

            e.local_get(c.reg_local[op.lhs]);
            e.local_tee(L_T2);
            if (stack && !load) {
                e.i32_const_u(bytes);
                e.i32_sub();
            }
            e.local_set(L_T0);

            c.emit_ftlb_check(L_T0, bytes, !load);
            e.if_();
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(L_T0);
                e.i32_add();
                e.local_set(L_T4);

                std::uint32_t word_off = 0;
                for (unsigned m = mask; m; m &= m - 1, word_off += 4u) {
                    const unsigned r = static_cast<unsigned>(std::countr_zero(m));
                    if (load) {
                        e.local_get(L_T4); e.i32_load(word_off, 0);
                        if (r == 15) e.local_set(L_T1);
                        else c.set_reg(r);
                    } else {
                        e.local_get(L_T4); e.local_get(c.reg_local[r]); e.i32_store(word_off, 0);
                    }
                }
                if (stack && !load) {
                    e.local_get(L_T0); c.set_reg(op.lhs);
                } else {
                    e.local_get(L_T2); e.i32_const_u(bytes); e.i32_add(); c.set_reg(op.lhs);
                }
                if (load && (mask & 0x8000u))
                    c.emit_interwork_exit(L_T1, k + 1);
            }
            e.else_();
            {
                c.emit_fault_exit(pc, k);
            }
            e.end();
            break;
        }

        case call_hi: {
            const std::uint32_t imm11 = (static_cast<std::uint32_t>(op.lhs) << 8) | op.rhs;
            const std::int32_t hi = static_cast<std::int32_t>(imm11 << 21) >> 21;
            const std::uint32_t val = pc + 4u + (static_cast<std::uint32_t>(hi) << 12);
            e.i32_const_u(val);
            c.set_reg(14);
            break;
        }

        case call_lo: {
            const std::uint32_t off = ((static_cast<std::uint32_t>(op.lhs) << 8) | op.rhs) << 1;
            e.local_get(c.reg_local[14]);
            e.i32_const_u(off);
            e.i32_add();
            e.i32_const(-2);
            e.i32_and();
            e.local_set(L_EXIT_PC);
            e.i32_const_u((pc + 2u) | 1u);
            c.set_reg(14);
            c.emit_sub_rem(k + 1);
            e.br_exit();
            break;
        }

        case call_arm: {
            const std::uint32_t off = ((static_cast<std::uint32_t>(op.lhs) << 8) | op.rhs) << 1;
            e.local_get(c.reg_local[14]);
            e.i32_const_u(off);
            e.i32_add();
            e.i32_const(-4);
            e.i32_and();
            e.local_set(L_EXIT_PC);
            e.i32_const_u((pc + 2u) | 1u);
            c.set_reg(14);
            e.local_get(L_CPSR);
            e.i32_const(-33); // clear T bit (0x20)
            e.i32_and();
            e.local_set(L_CPSR);
            c.emit_sub_rem(k + 1);
            e.br_exit();
            break;
        }

        case exchange:
        case call_exchange:
            // Read target BEFORE writing lr (handles `blx lr` safely!).
            e.local_get(c.reg_local[op.lhs]);
            e.local_set(L_T0);
            if (op.kind == call_exchange) {
                e.i32_const_u((pc + 2u) | 1u);
                c.set_reg(14);
            }
            c.emit_interwork_exit(L_T0, k + 1);
            break;

        case other:
            if ((half & 0xff00u) == 0x4600u) {
                const unsigned rd = (half & 7u) | ((half >> 4) & 8u);
                const unsigned rs = (half >> 3) & 15u;
                if (rd == 15) {
                    e.local_get(c.reg_local[rs]);
                    e.i32_const(-2);
                    e.i32_and();
                    e.local_set(L_EXIT_PC);
                    c.emit_sub_rem(k + 1);
                    e.br_exit();
                } else {
                    e.i32_const_u(pc + 4u);
                    c.set_reg(rd);
                }
            } else if ((half & 0xff00u) == 0x4400u) {
                const unsigned rd = (half & 7u) | ((half >> 4) & 8u);
                const unsigned rs = (half >> 3) & 15u;
                if (rd == 15) {
                    e.i32_const_u(pc + 4u);
                    e.local_get(c.reg_local[rs]);
                    e.i32_add();
                    e.i32_const(-2);
                    e.i32_and();
                    e.local_set(L_EXIT_PC);
                    c.emit_sub_rem(k + 1);
                    e.br_exit();
                } else {
                    e.local_get(c.reg_local[rd]);
                    e.i32_const_u(pc + 4u);
                    e.i32_add();
                    c.set_reg(rd);
                }
            }
            break;

        default:
            break;
        }
        (void)bi;
        (void)self_loop_level;
    }

    inline void lower_thumb_bb_terminator(jit_lower_ctx &c, std::uint32_t bi, std::int32_t self_loop_level) {
        auto &e = c.e;
        const auto &bb = c.reg.bbs[bi];
        if (bb.insn_count == 0) {
            c.emit_const_exit(bb.exit_fall_pc, 0);
            return;
        }

        switch (bb.term) {
        case bb_term_kind::dynamic_exit:
            break;
        case bb_term_kind::direct_exit:
            if (bb.term_is_call) {
                const auto &last_ji = c.reg.insns[bb.first_pos + bb.insn_count - 1];
                const std::uint32_t last_pc = c.reg.base_pc + 2u * last_ji.idx;
                e.i32_const_u((last_pc + 2u) | 1u);
                c.set_reg(14);
            }
            c.emit_const_exit(bb.exit_taken_pc, bb.insn_count);
            break;
        case bb_term_kind::fallthrough_exit:
            c.emit_const_exit(bb.exit_fall_pc, bb.insn_count);
            break;
        case bb_term_kind::jump_bb:
            if (bb.term_is_call) {
                const auto &last_ji = c.reg.insns[bb.first_pos + bb.insn_count - 1];
                const std::uint32_t last_pc = c.reg.base_pc + 2u * last_ji.idx;
                e.i32_const_u((last_pc + 2u) | 1u);
                c.set_reg(14);
            }
            c.emit_sub_rem(bb.insn_count);
            c.emit_bb_jump(bi, bb.succ_taken, self_loop_level, 2u);
            break;
        case bb_term_kind::cond_bb:
            c.emit_sub_rem(bb.insn_count);
            c.emit_cond_eval(bb.term_cond);
            e.if_();
            {
                if (bb.succ_taken != 0xff) {
                    c.emit_bb_jump(bi, bb.succ_taken, self_loop_level, 2u);
                } else {
                    e.i32_const_u(bb.exit_taken_pc);
                    e.local_set(L_EXIT_PC);
                    e.br_exit();
                }
            }
            e.end();
            if (bb.succ_fall != 0xff) {
                c.emit_bb_jump(bi, bb.succ_fall, self_loop_level, 2u);
            } else {
                e.i32_const_u(bb.exit_fall_pc);
                e.local_set(L_EXIT_PC);
                e.br_exit();
            }
            break;
        }
    }

    inline void compile_thumb_region_to_wasm(wasm_emit &e, const jit_region &reg,
        const std::uint8_t *host_page, const std::function<bool(std::uint32_t)> &is_read_only,
        std::uint32_t &out_i32_locals, std::uint32_t &out_i64_locals) {
        e.reset();
        jit_lower_ctx c { e, reg, host_page, is_read_only };
        c.init_locals();
        out_i32_locals = c.num_i32_locals;
        out_i64_locals = 1;

        c.emit_prologue();
        e.exit_level = e.block();

        if (reg.num_bbs == 1) {
            const auto &bb = reg.bbs[0];
            const bool is_self_loop = (bb.succ_taken == 0 || bb.succ_fall == 0);
            std::int32_t self_level = -1;
            if (is_self_loop)
                self_level = e.loop();
            for (std::uint32_t k = 0; k < bb.insn_count; ++k)
                lower_thumb_insn(c, bb, k, 0, self_level);
            lower_thumb_bb_terminator(c, 0, self_level);
            if (is_self_loop)
                e.end();
        } else {
            e.i32_const(0);
            e.local_set(L_BB);
            e.dispatch_level = e.loop();

            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi)
                e.block();

            e.local_get(L_BB);
            e.br_table(reg.num_bbs);

            for (std::uint32_t bi = 0; bi < reg.num_bbs; ++bi) {
                e.end();
                const auto &bb = reg.bbs[bi];
                const bool is_self_loop = (bb.succ_taken == bi || bb.succ_fall == bi);
                std::int32_t self_level = -1;
                if (is_self_loop)
                    self_level = e.loop();
                for (std::uint32_t k = 0; k < bb.insn_count; ++k)
                    lower_thumb_insn(c, bb, k, bi, self_level);
                lower_thumb_bb_terminator(c, bi, self_level);
                if (is_self_loop)
                    e.end();
                e.unreachable();
            }

            e.end();
        }

        e.end();
        c.emit_epilogue();
    }
}
