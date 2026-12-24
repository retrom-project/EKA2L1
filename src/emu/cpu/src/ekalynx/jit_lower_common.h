// Copyright (c) 2026 EKA2L1 Team. Licensed under GPLv2 or later.
#pragma once

#include "jit_region.h"
#include "jit_runtime.h"
#include "jit_wasm_emit.h"
#include <array>
#include <cstdint>

namespace eka2l1::arm::ekalynx {
    // Fixed WASM local layout shared by ARM32 and Thumb16 lowerers.
    inline constexpr std::uint32_t L_CTX = 0;      // param 0 (i32)
    inline constexpr std::uint32_t L_REM = 1;      // param 1 (i32)
    inline constexpr std::uint32_t L_INIT_REM = 2; // i32
    inline constexpr std::uint32_t L_EXIT_PC = 3;  // i32
    inline constexpr std::uint32_t L_BB = 4;       // i32
    inline constexpr std::uint32_t L_CPSR = 5;     // i32
    inline constexpr std::uint32_t L_T0 = 6;       // i32 scratch
    inline constexpr std::uint32_t L_T1 = 7;       // i32 scratch
    inline constexpr std::uint32_t L_T2 = 8;       // i32 scratch
    inline constexpr std::uint32_t L_T3 = 9;       // i32 scratch (reserved for FTLB entry ptr!)
    inline constexpr std::uint32_t L_T4 = 10;      // i32 scratch
    inline constexpr std::uint32_t L_FIRST_REG = 11;

    struct jit_lower_ctx {
        wasm_emit &e;
        const jit_region &reg;
        const std::uint8_t *host_page {};
        const std::function<bool(std::uint32_t)> &is_read_only;
        std::array<std::uint32_t, 16> reg_local {};
        std::uint32_t num_i32_locals {};
        std::uint32_t l_i64 {};
        bool use_cpsr {};

        void init_locals() {
            reg_local.fill(0xffffffffu);
            std::uint32_t next = L_FIRST_REG;
            for (unsigned r = 0; r < 15; ++r) {
                if (reg.used_regs & (1u << r))
                    reg_local[r] = next++;
            }
            num_i32_locals = next - 2; // params 0,1 are not declared in locals section
            l_i64 = next;              // 1 i64 local right after i32 locals
            use_cpsr = reg.reads_cpsr || reg.writes_cpsr || reg.may_interwork;
        }

        void get_reg(unsigned r, std::uint32_t pc_val) {
            if (r == 15)
                e.i32_const_u(pc_val);
            else
                e.local_get(reg_local[r]);
        }

        void set_reg(unsigned r) {
            e.local_set(reg_local[r]);
        }

        void tee_reg(unsigned r) {
            e.local_tee(reg_local[r]);
        }

        void emit_prologue() {
            // init_rem = rem
            e.local_get(L_REM);
            e.local_set(L_INIT_REM);
            // Load used GPRs
            for (unsigned r = 0; r < 15; ++r) {
                if (reg.used_regs & (1u << r)) {
                    e.local_get(L_CTX);
                    e.i32_load(JIT_OFF_REGS + 4u * r, 2);
                    e.local_set(reg_local[r]);
                }
            }
            if (use_cpsr) {
                e.local_get(L_CTX);
                e.i32_load(JIT_OFF_CPSR, 2);
                e.local_set(L_CPSR);
            }
        }

        void emit_epilogue() {
            // Flush modified GPRs
            for (unsigned r = 0; r < 15; ++r) {
                if (reg.written_regs & (1u << r)) {
                    e.local_get(L_CTX);
                    e.local_get(reg_local[r]);
                    e.i32_store(JIT_OFF_REGS + 4u * r, 2);
                }
            }
            // Always write PC (r15)
            e.local_get(L_CTX);
            e.local_get(L_EXIT_PC);
            e.i32_store(JIT_OFF_REGS + 60u, 2);

            if (reg.writes_cpsr || reg.may_interwork) {
                e.local_get(L_CTX);
                e.local_get(L_CPSR);
                e.i32_store(JIT_OFF_CPSR, 2);
            }
            // Return executed = init_rem - rem
            e.local_get(L_INIT_REM);
            e.local_get(L_REM);
            e.i32_sub();
        }

        void emit_sub_rem(std::uint32_t n) {
            if (n == 0)
                return;
            e.local_get(L_REM);
            e.i32_const_u(n);
            e.i32_sub();
            e.local_set(L_REM);
        }

        // Exit at exact faulting/bailout instruction PC without retiring current instruction.
        void emit_fault_exit(std::uint32_t insn_pc, std::uint32_t retired_so_far) {
            e.local_get(L_CTX);
            e.i32_const(1);
            e.i32_store(JIT_OFF_EXIT_FLAG, 2);
            emit_sub_rem(retired_so_far);
            e.i32_const_u(insn_pc);
            e.local_set(L_EXIT_PC);
            e.br_exit();
        }

        // Exit to a constant PC after retiring retired_count instructions.
        void emit_const_exit(std::uint32_t target_pc, std::uint32_t retired_count) {
            emit_sub_rem(retired_count);
            e.i32_const_u(target_pc);
            e.local_set(L_EXIT_PC);
            e.br_exit();
        }

        // Interworking exit using target in target_local (sets/clears CPSR.T and masks PC).
        void emit_interwork_exit(std::uint32_t target_local, std::uint32_t retired_count) {
            e.local_get(target_local);
            e.i32_const(1);
            e.i32_and();
            e.if_();
            {
                // Thumb
                e.local_get(L_CPSR);
                e.i32_const(0x20);
                e.i32_or();
                e.local_set(L_CPSR);
                e.local_get(target_local);
                e.i32_const(-2);
                e.i32_and();
                e.local_set(L_EXIT_PC);
            }
            e.else_();
            {
                // ARM
                e.local_get(L_CPSR);
                e.i32_const(-33); // ~0x20
                e.i32_and();
                e.local_set(L_CPSR);
                e.local_get(target_local);
                e.i32_const(-4);
                e.i32_and();
                e.local_set(L_EXIT_PC);
            }
            e.end();
            emit_sub_rem(retired_count);
            e.br_exit();
        }

        // Push non-zero i32 onto stack iff ARM/Thumb condition passes on L_CPSR.
        void emit_cond_eval(unsigned cond) {
            switch (cond) {
            case 0: // EQ: Z == 1
                e.local_get(L_CPSR); e.i32_const(0x40000000); e.i32_and();
                break;
            case 1: // NE: Z == 0
                e.local_get(L_CPSR); e.i32_const(0x40000000); e.i32_and(); e.i32_eqz();
                break;
            case 2: // CS/HS: C == 1
                e.local_get(L_CPSR); e.i32_const(0x20000000); e.i32_and();
                break;
            case 3: // CC/LO: C == 0
                e.local_get(L_CPSR); e.i32_const(0x20000000); e.i32_and(); e.i32_eqz();
                break;
            case 4: // MI: N == 1
                e.local_get(L_CPSR); e.i32_const(0); e.i32_lt_s();
                break;
            case 5: // PL: N == 0
                e.local_get(L_CPSR); e.i32_const(0); e.i32_ge_s();
                break;
            case 6: // VS: V == 1
                e.local_get(L_CPSR); e.i32_const(0x10000000); e.i32_and();
                break;
            case 7: // VC: V == 0
                e.local_get(L_CPSR); e.i32_const(0x10000000); e.i32_and(); e.i32_eqz();
                break;
            case 8: // HI: C == 1 && Z == 0
                e.local_get(L_CPSR); e.i32_const(0x60000000); e.i32_and();
                e.i32_const(0x20000000); e.i32_eq();
                break;
            case 9: // LS: C == 0 || Z == 1
                e.local_get(L_CPSR); e.i32_const(0x60000000); e.i32_and();
                e.i32_const(0x20000000); e.i32_ne();
                break;
            case 10: // GE: N == V
                e.local_get(L_CPSR);
                e.local_get(L_CPSR); e.i32_const(3); e.i32_shl();
                e.i32_xor(); e.i32_const(0); e.i32_ge_s();
                break;
            case 11: // LT: N != V
                e.local_get(L_CPSR);
                e.local_get(L_CPSR); e.i32_const(3); e.i32_shl();
                e.i32_xor(); e.i32_const(0); e.i32_lt_s();
                break;
            case 12: // GT: Z == 0 && N == V
                e.local_get(L_CPSR); e.i32_const(0x40000000); e.i32_and(); e.i32_eqz();
                e.local_get(L_CPSR);
                e.local_get(L_CPSR); e.i32_const(3); e.i32_shl();
                e.i32_xor(); e.i32_const(0); e.i32_ge_s();
                e.i32_and();
                break;
            case 13: // LE: Z == 1 || N != V
                e.local_get(L_CPSR); e.i32_const(0x40000000); e.i32_and(); e.i32_const(0); e.i32_ne();
                e.local_get(L_CPSR);
                e.local_get(L_CPSR); e.i32_const(3); e.i32_shl();
                e.i32_xor(); e.i32_const(0); e.i32_lt_s();
                e.i32_or();
                break;
            default:
                e.i32_const(1);
                break;
            }
        }

        // Update N and Z flags in L_CPSR from val_local, honoring dead-flag liveness.
        void emit_update_nz(std::uint32_t val_local, std::uint8_t live) {
            const std::uint8_t mask = live & (FLAG_N | FLAG_Z);
            if (!mask)
                return;
            std::uint32_t clear = 0;
            if (mask & FLAG_N) clear |= 0x80000000u;
            if (mask & FLAG_Z) clear |= 0x40000000u;
            e.local_get(L_CPSR);
            e.i32_const_u(~clear);
            e.i32_and();
            if (mask & FLAG_N) {
                e.local_get(val_local);
                e.i32_const_u(0x80000000u);
                e.i32_and();
                e.i32_or();
            }
            if (mask & FLAG_Z) {
                e.local_get(val_local);
                e.i32_eqz();
                e.i32_const(30);
                e.i32_shl();
                e.i32_or();
            }
            e.local_set(L_CPSR);
        }

        // Update N, Z, C (c_local is 0 or 1) in L_CPSR.
        void emit_update_nzc(std::uint32_t val_local, std::uint32_t c_local, std::uint8_t live) {
            const std::uint8_t mask = live & (FLAG_N | FLAG_Z | FLAG_C);
            if (!mask)
                return;
            std::uint32_t clear = 0;
            if (mask & FLAG_N) clear |= 0x80000000u;
            if (mask & FLAG_Z) clear |= 0x40000000u;
            if (mask & FLAG_C) clear |= 0x20000000u;
            e.local_get(L_CPSR);
            e.i32_const_u(~clear);
            e.i32_and();
            if (mask & FLAG_N) {
                e.local_get(val_local);
                e.i32_const_u(0x80000000u);
                e.i32_and();
                e.i32_or();
            }
            if (mask & FLAG_Z) {
                e.local_get(val_local);
                e.i32_eqz();
                e.i32_const(30);
                e.i32_shl();
                e.i32_or();
            }
            if (mask & FLAG_C) {
                e.local_get(c_local);
                e.i32_const(29);
                e.i32_shl();
                e.i32_or();
            }
            e.local_set(L_CPSR);
        }

        // Compute FTLB entry pointer into L_T3 for address in addr_local, and push
        // i32 (1 if FTLB hit for span [addr, addr + width - 1], 0 on miss).
        void emit_ftlb_check(std::uint32_t addr_local, std::uint32_t width, bool write) {
            e.local_get(addr_local);
            e.i32_const(12);
            e.i32_shr_u();
            e.local_get(addr_local);
            e.i32_const(24);
            e.i32_shr_u();
            e.i32_xor();
            e.i32_const(0xfff);
            e.i32_and();
            e.i32_const(4);
            e.i32_shl();
            e.local_get(L_CTX);
            e.i32_add();
            e.local_tee(L_T3);
            e.i32_load(JIT_OFF_FTLB + (write ? 4u : 0u), 2);

            e.local_get(addr_local);
            if (width > 1) {
                e.i32_const_u(width - 1u);
                e.i32_add();
            }
            e.i32_const(-4096); // ~4095u
            e.i32_and();
            e.i32_eq();
        }

        // Inline FTLB + C++ slow helper load (1/2/4 bytes, signed or unsigned).
        // addr_local must not be L_T3. Stores result into out_local.
        void emit_mem_load(std::uint32_t width, bool sign_ext, std::uint32_t addr_local,
            std::uint32_t out_local, std::uint32_t insn_pc, std::uint32_t retired_so_far) {
            emit_ftlb_check(addr_local, width, false);
            e.if_(wasm_val::i32);
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(addr_local);
                e.i32_add();
                if (width == 4)
                    e.i32_load(0, 0);
                else if (width == 2)
                    sign_ext ? e.i32_load16_s(0) : e.i32_load16_u(0);
                else
                    sign_ext ? e.i32_load8_s(0) : e.i32_load8_u(0);
            }
            e.else_();
            {
                e.local_get(L_CTX);
                e.local_get(addr_local);
                e.call(width == 4 ? WASM_FN_RD32 : (width == 2 ? WASM_FN_RD16 : WASM_FN_RD8));
                e.local_tee(l_i64);
                e.i64_const(32);
                e.i64_shr_u();
                e.i64_eqz();
                e.if_();
                {
                    emit_fault_exit(insn_pc, retired_so_far);
                }
                e.end();
                e.local_get(l_i64);
                e.i32_wrap_i64();
                if (sign_ext) {
                    if (width == 1)
                        e.i32_extend8_s();
                    else if (width == 2)
                        e.i32_extend16_s();
                }
            }
            e.end();
            e.local_set(out_local);
        }

        // Inline FTLB + C++ slow helper store (1/2/4 bytes).
        // addr_local and val_local must not be L_T3.
        void emit_mem_store(std::uint32_t width, std::uint32_t addr_local, std::uint32_t val_local,
            std::uint32_t insn_pc, std::uint32_t retired_so_far) {
            emit_ftlb_check(addr_local, width, true);
            e.if_();
            {
                e.local_get(L_T3);
                e.i32_load(JIT_OFF_FTLB + 8u, 2);
                e.local_get(addr_local);
                e.i32_add();
                e.local_get(val_local);
                if (width == 4)
                    e.i32_store(0, 0);
                else if (width == 2)
                    e.i32_store16(0);
                else
                    e.i32_store8(0);
            }
            e.else_();
            {
                e.local_get(L_CTX);
                e.local_get(addr_local);
                e.local_get(val_local);
                e.call(width == 4 ? WASM_FN_WR32 : (width == 2 ? WASM_FN_WR16 : WASM_FN_WR8));
                e.i32_eqz();
                e.if_();
                {
                    emit_fault_exit(insn_pc, retired_so_far);
                }
                e.end();
            }
            e.end();
        }

        // Emit ARM/Thumb register-controlled shift (type 0=LSL, 1=LSR, 2=ASR, 3=ROR).
        // Input: value in val_local, raw shift count (will be masked & 255) in sh_local.
        // Output: shifted value in out_local; if want_carry, updated carry (0/1) in carry_local
        // (carry_local MUST hold incoming carry 0/1 if want_carry is true!).
        // Clobbers sh_local (replaces with sh & 255). Does NOT clobber L_T3.
        void emit_reg_shift(unsigned shift_type, std::uint32_t val_local, std::uint32_t sh_local,
            std::uint32_t out_local, bool want_carry, std::uint32_t carry_local) {
            // sh = sh & 255
            e.local_get(sh_local);
            e.i32_const(255);
            e.i32_and();
            e.local_set(sh_local);

            switch (shift_type) {
            case 0: // LSL
                if (want_carry) {
                    // if (sh != 0) carry = (sh <= 32) ? ((val >>> (32 - sh)) & 1) : 0
                    e.local_get(sh_local);
                    e.if_();
                    {
                        e.local_get(val_local);
                        e.i32_const(32);
                        e.local_get(sh_local);
                        e.i32_sub();
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.i32_const(0);
                        e.local_get(sh_local);
                        e.i32_const(32);
                        e.i32_le_u();
                        e.select();
                        e.local_set(carry_local);
                    }
                    e.end();
                }
                // Value: (sh < 32) ? (val << sh) : 0
                e.local_get(val_local);
                e.local_get(sh_local);
                e.i32_shl();
                e.i32_const(0);
                e.local_get(sh_local);
                e.i32_const(32);
                e.i32_lt_u();
                e.select();
                e.local_set(out_local);
                break;
            case 1: // LSR
                if (want_carry) {
                    // if (sh != 0) carry = (sh <= 32) ? ((val >>> (sh - 1)) & 1) : 0
                    e.local_get(sh_local);
                    e.if_();
                    {
                        e.local_get(val_local);
                        e.local_get(sh_local);
                        e.i32_const(1);
                        e.i32_sub();
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.i32_const(0);
                        e.local_get(sh_local);
                        e.i32_const(32);
                        e.i32_le_u();
                        e.select();
                        e.local_set(carry_local);
                    }
                    e.end();
                }
                // Value: (sh < 32) ? (val >>> sh) : 0
                e.local_get(val_local);
                e.local_get(sh_local);
                e.i32_shr_u();
                e.i32_const(0);
                e.local_get(sh_local);
                e.i32_const(32);
                e.i32_lt_u();
                e.select();
                e.local_set(out_local);
                break;
            case 2: // ASR
                if (want_carry) {
                    // if (sh != 0) carry = (sh < 32) ? ((val >>> (sh - 1)) & 1) : (val >>> 31)
                    e.local_get(sh_local);
                    e.if_();
                    {
                        e.local_get(val_local);
                        e.local_get(sh_local);
                        e.i32_const(1);
                        e.i32_sub();
                        e.i32_const(31);
                        e.local_get(sh_local);
                        e.i32_const(32);
                        e.i32_lt_u();
                        e.select();
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.local_set(carry_local);
                    }
                    e.end();
                }
                // Value: val >>s ((sh < 32) ? sh : 31)
                e.local_get(val_local);
                e.local_get(sh_local);
                e.i32_const(31);
                e.local_get(sh_local);
                e.i32_const(32);
                e.i32_lt_u();
                e.select();
                e.i32_shr_s();
                e.local_set(out_local);
                break;
            default: // ROR
                // Value: i32.rotr(val, sh) (WASM masks & 31, rotr(v, 0) == v!)
                e.local_get(val_local);
                e.local_get(sh_local);
                e.i32_rotr();
                e.local_set(out_local);
                if (want_carry) {
                    // if (sh != 0) carry = out >>> 31
                    e.local_get(sh_local);
                    e.if_();
                    {
                        e.local_get(out_local);
                        e.i32_const(31);
                        e.i32_shr_u();
                        e.local_set(carry_local);
                    }
                    e.end();
                }
                break;
            }
        }

        // Emit immediate shift (type 0=LSL, 1=LSR, 2=ASR, 3=ROR, amount 0..31).
        // Input: value in val_local. Output: shifted value in out_local; if want_carry,
        // carry_local is updated (carry_local MUST hold incoming carry if shift_type==0 && amount==0,
        // or RRX reads incoming carry from L_CPSR directly!).
        void emit_imm_shift(unsigned shift_type, unsigned amount, std::uint32_t val_local,
            std::uint32_t out_local, bool want_carry, std::uint32_t carry_local) {
            switch (shift_type) {
            case 0: // LSL
                if (amount == 0) {
                    if (out_local != val_local) {
                        e.local_get(val_local);
                        e.local_set(out_local);
                    }
                } else {
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(32 - static_cast<std::int32_t>(amount));
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.local_set(carry_local);
                    }
                    e.local_get(val_local);
                    e.i32_const(static_cast<std::int32_t>(amount));
                    e.i32_shl();
                    e.local_set(out_local);
                }
                break;
            case 1: // LSR (amount == 0 means LSR #32)
                if (amount == 0) {
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(31);
                        e.i32_shr_u();
                        e.local_set(carry_local);
                    }
                    e.i32_const(0);
                    e.local_set(out_local);
                } else {
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(static_cast<std::int32_t>(amount - 1));
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.local_set(carry_local);
                    }
                    e.local_get(val_local);
                    e.i32_const(static_cast<std::int32_t>(amount));
                    e.i32_shr_u();
                    e.local_set(out_local);
                }
                break;
            case 2: // ASR (amount == 0 means ASR #32)
                if (amount == 0) {
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(31);
                        e.i32_shr_u();
                        e.local_set(carry_local);
                    }
                    e.local_get(val_local);
                    e.i32_const(31);
                    e.i32_shr_s();
                    e.local_set(out_local);
                } else {
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(static_cast<std::int32_t>(amount - 1));
                        e.i32_shr_u();
                        e.i32_const(1);
                        e.i32_and();
                        e.local_set(carry_local);
                    }
                    e.local_get(val_local);
                    e.i32_const(static_cast<std::int32_t>(amount));
                    e.i32_shr_s();
                    e.local_set(out_local);
                }
                break;
            default: // ROR (amount == 0 means RRX!)
                if (amount == 0) {
                    // RRX: out = ((cpsr & C) << 2) | (val >>> 1); carry = val & 1
                    if (want_carry) {
                        e.local_get(val_local);
                        e.i32_const(1);
                        e.i32_and();
                        e.local_set(carry_local);
                    }
                    e.local_get(L_CPSR);
                    e.i32_const(0x20000000);
                    e.i32_and();
                    e.i32_const(2);
                    e.i32_shl();
                    e.local_get(val_local);
                    e.i32_const(1);
                    e.i32_shr_u();
                    e.i32_or();
                    e.local_set(out_local);
                } else {
                    e.local_get(val_local);
                    e.i32_const(static_cast<std::int32_t>(amount));
                    e.i32_rotr();
                    e.local_tee(out_local);
                    if (want_carry) {
                        e.i32_const(31);
                        e.i32_shr_u();
                        e.local_set(carry_local);
                    } else {
                        e.drop();
                    }
                }
                break;
            }
        }

        // Emit ADD/SUB/ADC/SBC flags on (lhs_local, rhs_local, res_local) where
        // is_sub: true for SUB/RSB/CMP/SBC/RSC, false for ADD/CMN/ADC
        // has_carry_in: true for ADC/SBC/RSC (carry_out_local holds precomputed 0/1 carry!)
        void emit_arith_flags(std::uint32_t lhs_local, std::uint32_t rhs_local, std::uint32_t res_local,
            bool is_sub, bool has_carry_out, std::uint32_t carry_out_local, std::uint8_t live) {
            if (!live)
                return;
            std::uint32_t clear = 0;
            if (live & FLAG_N) clear |= 0x80000000u;
            if (live & FLAG_Z) clear |= 0x40000000u;
            if (live & FLAG_C) clear |= 0x20000000u;
            if (live & FLAG_V) clear |= 0x10000000u;

            e.local_get(L_CPSR);
            e.i32_const_u(~clear);
            e.i32_and();
            if (live & FLAG_N) {
                e.local_get(res_local);
                e.i32_const_u(0x80000000u);
                e.i32_and();
                e.i32_or();
            }
            if (live & FLAG_Z) {
                e.local_get(res_local);
                e.i32_eqz();
                e.i32_const(30);
                e.i32_shl();
                e.i32_or();
            }
            if (live & FLAG_C) {
                if (has_carry_out) {
                    e.local_get(carry_out_local);
                } else if (is_sub) {
                    // C = (lhs >=u rhs)
                    e.local_get(lhs_local);
                    e.local_get(rhs_local);
                    e.i32_ge_u();
                } else {
                    // C = (res <u lhs)
                    e.local_get(res_local);
                    e.local_get(lhs_local);
                    e.i32_lt_u();
                }
                e.i32_const(29);
                e.i32_shl();
                e.i32_or();
            }
            if (live & FLAG_V) {
                if (is_sub) {
                    // V = (((lhs ^ rhs) & (lhs ^ res)) & 0x80000000) >>> 3
                    e.local_get(lhs_local);
                    e.local_get(rhs_local);
                    e.i32_xor();
                    e.local_get(lhs_local);
                    e.local_get(res_local);
                    e.i32_xor();
                    e.i32_and();
                } else {
                    // V = (((lhs ^ res) & (rhs ^ res)) & 0x80000000) >>> 3
                    e.local_get(lhs_local);
                    e.local_get(res_local);
                    e.i32_xor();
                    e.local_get(rhs_local);
                    e.local_get(res_local);
                    e.i32_xor();
                    e.i32_and();
                }
                e.i32_const_u(0x80000000u);
                e.i32_and();
                e.i32_const(3);
                e.i32_shr_u();
                e.i32_or();
            }
            e.local_set(L_CPSR);
        }

        // Emit transition to target_bb from current BB bi (handling self-loop, back-edge budget check,
        // and br_table dispatch).
        void emit_bb_jump(std::uint32_t bi, std::uint8_t target_bb, std::int32_t self_loop_level,
            std::uint32_t insn_size) {
            const std::uint32_t target_pc = reg.base_pc + insn_size * reg.bbs[target_bb].start_idx;
            if (target_bb <= bi) {
                // Back-edge: check rem <= 0 before continuing loop!
                e.local_get(L_REM);
                e.i32_const(0);
                e.i32_le_s();
                e.if_();
                {
                    e.i32_const_u(target_pc);
                    e.local_set(L_EXIT_PC);
                    e.br_exit();
                }
                e.end();
            }
            if (target_bb == bi && self_loop_level >= 0) {
                e.br_to_level(self_loop_level);
            } else {
                e.i32_const(static_cast<std::int32_t>(target_bb));
                e.local_set(L_BB);
                e.br_dispatch();
            }
        }
    };
}
