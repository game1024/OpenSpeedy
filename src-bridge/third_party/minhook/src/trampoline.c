/*
 *  MinHook - The Minimalistic API Hooking Library for x64/x86
 *  Copyright (C) 2009-2017 Tsuda Kageyu.
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *
 *   1. Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 *  TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 *  PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
 *  OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 *  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 *  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 *  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 *  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 *  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 *  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <windows.h>

// buffer.h defines MH_ARCH_ARM64, which the checks below need.
#include "buffer.h"

// ARM64: __movsb does not exist; the ARM64 path uses memcpy throughout.
#if defined(_MSC_VER) && !defined(MINHOOK_DISABLE_INTRINSICS) && !defined(MH_ARCH_ARM64)
    #define ALLOW_INTRINSICS
    #include <intrin.h>
#endif

#ifndef ARRAYSIZE
    #define ARRAYSIZE(A) (sizeof(A)/sizeof((A)[0]))
#endif

#if defined(_M_X64) || defined(__x86_64__)
    #include "./hde/hde64.h"
    typedef hde64s HDE;
    #define HDE_DISASM(code, hs) hde64_disasm(code, hs)
#elif defined(MH_ARCH_ARM64)
    // ARM64: fixed 4-byte instructions, no length disassembler needed.
#else
    #include "./hde/hde32.h"
    typedef hde32s HDE;
    #define HDE_DISASM(code, hs) hde32_disasm(code, hs)
#endif

#include "trampoline.h"

// Maximum size of a trampoline function.
#if defined(_M_X64) || defined(__x86_64__)
    #define TRAMPOLINE_MAX_SIZE (MEMORY_SLOT_SIZE - sizeof(JMP_ABS))
#elif defined(MH_ARCH_ARM64)
    // The relay occupies the last ARM64_RELAY_SIZE bytes of the slot.
    #define TRAMPOLINE_MAX_SIZE (MEMORY_SLOT_SIZE - ARM64_RELAY_SIZE)
#else
    #define TRAMPOLINE_MAX_SIZE MEMORY_SLOT_SIZE
#endif

#if defined(MH_ARCH_ARM64)
//=========================================================================
// ARM64 backend
//
// The target's first instruction is replaced by a single `B relay` (one
// aligned 32-bit store, so it is atomic with respect to other cores fetching
// it and safe even for 4-byte functions). The relay sits in a slot within
// +-128MB of the target (see buffer.c) and jumps to the detour through X17.
//
// The trampoline re-executes the displaced instruction and jumps back to
// target+4. PC-relative instructions are rewritten into absolute sequences
// that use X17 (IP1) as scratch; X16 (IP0) is used instead whenever the
// displaced instruction itself writes X17. Both are intra-procedure-call
// scratch registers and therefore dead at function entry (AAPCS64 / Windows
// ARM64 ABI). Absolute addresses for the rewritten instruction live in a
// literal pool placed after the code.
//=========================================================================

#define A64_NOP             0xD503201FU
#define A64_UDF             0x00000000U     // Padding, never executed.
#define A64_LDR_LIT_X       0x58000000U     // LDR Xt, <label>      (imm19 at [23:5])
#define A64_BR              0xD61F0000U     // BR  Xn               (Rn at [9:5])
#define A64_BLR             0xD63F0000U     // BLR Xn
#define A64_B               0x14000000U     // B   <label>          (imm26)
#define A64_IMM19_MASK      (0x7FFFFU << 5)
#define A64_IMM14_MASK      (0x3FFFU << 5)

#define A64_REG_IP0         16
#define A64_REG_IP1         17

// Bytes the trampoline may occupy, in 32-bit words.
#define A64_MAX_WORDS       (TRAMPOLINE_MAX_SIZE / sizeof(UINT32))
#define A64_MAX_LITS        4

typedef struct _A64_BUILDER
{
    UINT32 code[A64_MAX_WORDS];     // Instructions and inline literals.
    UINT   nCode;
    UINT64 lits[A64_MAX_LITS];      // Literal pool, emitted after the code.
    UINT   nLits;
    UINT8  fixCode[A64_MAX_LITS];   // code[] index of an LDR (literal) ...
    UINT8  fixLit[A64_MAX_LITS];    // ... and the pool entry it loads.
    UINT   nFix;
    BOOL   overflow;
} A64_BUILDER;

//-------------------------------------------------------------------------
static INT64 A64SignExtend(UINT64 value, UINT bits)
{
    UINT64 sign = 1ULL << (bits - 1);
    value &= (sign << 1) - 1;
    return (INT64)((value ^ sign) - sign);
}

//-------------------------------------------------------------------------
static VOID A64Emit(A64_BUILDER *b, UINT32 word)
{
    if (b->nCode >= A64_MAX_WORDS)
    {
        b->overflow = TRUE;
        return;
    }
    b->code[b->nCode++] = word;
}

//-------------------------------------------------------------------------
// LDR Xt, =value — the value goes to the literal pool after the code.
static VOID A64EmitLdrPool(A64_BUILDER *b, UINT rt, UINT64 value)
{
    if (b->nLits >= A64_MAX_LITS || b->nFix >= A64_MAX_LITS)
    {
        b->overflow = TRUE;
        return;
    }
    b->fixCode[b->nFix] = (UINT8)b->nCode;
    b->fixLit[b->nFix]  = (UINT8)b->nLits;
    b->nFix++;
    b->lits[b->nLits++] = value;
    A64Emit(b, A64_LDR_LIT_X | rt);
}

//-------------------------------------------------------------------------
// LDR Xs, #8 ; BR Xs ; .quad dest
// A NOP is inserted first if needed so the inline literal is 8-byte aligned
// (slots are 64-byte aligned, so word parity is address parity).
static VOID A64EmitAbsJump(A64_BUILDER *b, UINT64 dest, UINT scratch)
{
    if (b->nCode & 1)
        A64Emit(b, A64_NOP);
    A64Emit(b, A64_LDR_LIT_X | (2U << 5) | scratch);
    A64Emit(b, A64_BR | (scratch << 5));
    A64Emit(b, (UINT32)dest);
    A64Emit(b, (UINT32)(dest >> 32));
}

//-------------------------------------------------------------------------
// Resolve literal-pool references and copy the code to its final place.
static BOOL A64Finalize(A64_BUILDER *b, LPBYTE pDst)
{
    UINT i, litBase;

    if (b->nCode & 1)
        A64Emit(b, A64_UDF);    // Align the pool to 8 bytes.

    if (b->overflow)
        return FALSE;

    litBase = b->nCode * sizeof(UINT32);
    if (litBase + b->nLits * sizeof(UINT64) > TRAMPOLINE_MAX_SIZE)
        return FALSE;

    for (i = 0; i < b->nFix; ++i)
    {
        UINT   at    = b->fixCode[i];
        UINT32 delta = litBase + b->fixLit[i] * (UINT)sizeof(UINT64) - at * (UINT)sizeof(UINT32);
        b->code[at] |= ((delta >> 2) & 0x7FFFFU) << 5;
    }

    memcpy(pDst, b->code, litBase);
    memcpy(pDst + litBase, b->lits, b->nLits * sizeof(UINT64));
    return TRUE;
}

//-------------------------------------------------------------------------
// Pick a scratch register for the jump back that the copied instruction
// cannot have written. Conservatively treats Rd/Rt [4:0], Rt2 [14:10] and
// Rs [20:16] as possible destinations. Returns 0 when neither IP0 nor IP1 is
// safe.
static UINT A64PickScratch(UINT32 insn)
{
    UINT r0 = insn & 0x1F;
    UINT r1 = (insn >> 10) & 0x1F;
    UINT r2 = (insn >> 16) & 0x1F;

    if (r0 != A64_REG_IP1 && r1 != A64_REG_IP1 && r2 != A64_REG_IP1)
        return A64_REG_IP1;
    if (r0 != A64_REG_IP0 && r1 != A64_REG_IP0 && r2 != A64_REG_IP0)
        return A64_REG_IP0;
    return 0;
}

//-------------------------------------------------------------------------
BOOL CreateTrampolineFunction(PTRAMPOLINE ct)
{
    A64_BUILDER b;
    ULONG_PTR   pc = (ULONG_PTR)ct->pTarget;
    LPBYTE      pRelay;
    UINT32      insn;
    UINT32      relay[ARM64_RELAY_SIZE / sizeof(UINT32)];
    INT64       relayOff;

    memset(&b, 0, sizeof(b));
    ct->patchAbove = FALSE;
    ct->nIP        = 0;

    // A64 instructions are always 4-byte aligned.
    if (pc & 3)
        return FALSE;

    // The relay must be reachable by the `B` written over the target.
    pRelay   = (LPBYTE)ct->pTrampoline + TRAMPOLINE_MAX_SIZE;
    relayOff = (INT64)((ULONG_PTR)pRelay - pc);
    if (relayOff < -(INT64)0x08000000 || relayOff > (INT64)0x07FFFFFC)
        return FALSE;

    memcpy(&insn, (LPCVOID)pc, sizeof(insn));

    if ((insn & 0x7C000000U) == 0x14000000U)
    {
        // B / BL <imm26>
        UINT64 dest = (UINT64)((INT64)pc + (A64SignExtend(insn & 0x03FFFFFFU, 26) << 2));
        if (insn & 0x80000000U)
        {
            // BL: LDR X17, =dest ; BLR X17 ; <jump back to target+4>
            // The callee returns to the jump back, preserving BL semantics.
            A64EmitLdrPool(&b, A64_REG_IP1, dest);
            A64Emit(&b, A64_BLR | (A64_REG_IP1 << 5));
            A64EmitAbsJump(&b, pc + 4, A64_REG_IP1);
        }
        else
        {
            // B: tail jump, no way back to the target.
            A64EmitAbsJump(&b, dest, A64_REG_IP1);
        }
    }
    else if ((insn & 0xFF000000U) == 0x54000000U)
    {
        // B.cond / BC.cond <imm19>
        UINT64 dest = (UINT64)((INT64)pc + (A64SignExtend((insn >> 5) & 0x7FFFFU, 19) << 2));
        UINT   cond = insn & 0xF;
        if (cond >= 0xE)
        {
            // AL / NV both mean "always".
            A64EmitAbsJump(&b, dest, A64_REG_IP1);
        }
        else
        {
            // B.!cond skip ; <abs jump dest> ; skip: <jump back>
            UINT at = b.nCode, skip;
            A64Emit(&b, 0);
            A64EmitAbsJump(&b, dest, A64_REG_IP1);
            skip = b.nCode;
            A64EmitAbsJump(&b, pc + 4, A64_REG_IP1);
            b.code[at] = (insn & ~(A64_IMM19_MASK | 0xFU))
                | (((skip - at) & 0x7FFFFU) << 5) | (cond ^ 1);
        }
    }
    else if ((insn & 0x7E000000U) == 0x34000000U)
    {
        // CBZ / CBNZ Rt, <imm19>: invert (bit 24) to skip over the far jump.
        UINT64 dest = (UINT64)((INT64)pc + (A64SignExtend((insn >> 5) & 0x7FFFFU, 19) << 2));
        UINT   at = b.nCode, skip;
        A64Emit(&b, 0);
        A64EmitAbsJump(&b, dest, A64_REG_IP1);
        skip = b.nCode;
        A64EmitAbsJump(&b, pc + 4, A64_REG_IP1);
        b.code[at] = ((insn ^ 0x01000000U) & ~A64_IMM19_MASK) | (((skip - at) & 0x7FFFFU) << 5);
    }
    else if ((insn & 0x7E000000U) == 0x36000000U)
    {
        // TBZ / TBNZ Rt, #bit, <imm14>: invert (bit 24) to skip over the far jump.
        UINT64 dest = (UINT64)((INT64)pc + (A64SignExtend((insn >> 5) & 0x3FFFU, 14) << 2));
        UINT   at = b.nCode, skip;
        A64Emit(&b, 0);
        A64EmitAbsJump(&b, dest, A64_REG_IP1);
        skip = b.nCode;
        A64EmitAbsJump(&b, pc + 4, A64_REG_IP1);
        b.code[at] = ((insn ^ 0x01000000U) & ~A64_IMM14_MASK) | (((skip - at) & 0x3FFFU) << 5);
    }
    else if ((insn & 0x1F000000U) == 0x10000000U)
    {
        // ADR / ADRP Xd, <label>: materialise the absolute value.
        UINT   rd  = insn & 0x1F;
        INT64  imm = A64SignExtend((((insn >> 5) & 0x7FFFFU) << 2) | ((insn >> 29) & 3), 21);
        UINT64 value;
        if (insn & 0x80000000U)
            value = (UINT64)((INT64)(pc & ~(ULONG_PTR)0xFFF) + (imm << 12));    // ADRP
        else
            value = (UINT64)((INT64)pc + imm);                                  // ADR
        A64EmitLdrPool(&b, rd, value);
        A64EmitAbsJump(&b, pc + 4, rd == A64_REG_IP1 ? A64_REG_IP0 : A64_REG_IP1);
    }
    else if ((insn & 0x3B000000U) == 0x18000000U)
    {
        // LDR (literal) W/X/SW/S/D/Q and PRFM (literal):
        //   LDR Xs, =address ; <LDR/LDRSW/PRFM Rt, [Xs]> ; <jump back>
        UINT   opc  = insn >> 30;
        BOOL   simd = (insn >> 26) & 1;
        UINT   rt   = insn & 0x1F;
        UINT64 addr = (UINT64)((INT64)pc + (A64SignExtend((insn >> 5) & 0x7FFFFU, 19) << 2));
        UINT32 load;
        UINT   scratch;

        if (!simd)
        {
            switch (opc)
            {
            case 0:  load = 0xB9400000U; break;     // LDR   Wt, [Xn]
            case 1:  load = 0xF9400000U; break;     // LDR   Xt, [Xn]
            case 2:  load = 0xB9800000U; break;     // LDRSW Xt, [Xn]
            default: load = 0xF9800000U; break;     // PRFM  op, [Xn]
            }
        }
        else
        {
            switch (opc)
            {
            case 0:  load = 0xBD400000U; break;     // LDR St, [Xn]
            case 1:  load = 0xFD400000U; break;     // LDR Dt, [Xn]
            case 2:  load = 0x3DC00000U; break;     // LDR Qt, [Xn]
            default: return FALSE;                  // Unallocated.
            }
        }

        // Only a general-purpose load can overwrite X17.
        scratch = (!simd && opc != 3 && rt == A64_REG_IP1) ? A64_REG_IP0 : A64_REG_IP1;
        A64EmitLdrPool(&b, scratch, addr);
        A64Emit(&b, load | (scratch << 5) | rt);
        A64EmitAbsJump(&b, pc + 4, scratch);
    }
    else
    {
        // Position-independent: copy verbatim, then jump back.
        UINT scratch = A64PickScratch(insn);
        if (scratch == 0)
            return FALSE;
        A64Emit(&b, insn);
        A64EmitAbsJump(&b, pc + 4, scratch);
    }

    if (!A64Finalize(&b, (LPBYTE)ct->pTrampoline))
        return FALSE;

    // Relay: LDR X17, #8 ; BR X17 ; .quad pDetour
    relay[0] = A64_LDR_LIT_X | (2U << 5) | A64_REG_IP1;
    relay[1] = A64_BR | (A64_REG_IP1 << 5);
    relay[2] = (UINT32)(ULONG_PTR)ct->pDetour;
    relay[3] = (UINT32)((UINT64)(ULONG_PTR)ct->pDetour >> 32);
    memcpy(pRelay, relay, sizeof(relay));
    ct->pRelay = pRelay;

    // A thread stopped on the target's first instruction resumes at the
    // start of the trampoline (and vice versa).
    ct->oldIPs[0] = 0;
    ct->newIPs[0] = 0;
    ct->nIP       = 1;

    // New code was written to the slot: make it visible to instruction fetch.
    FlushInstructionCache(GetCurrentProcess(), ct->pTrampoline, MEMORY_SLOT_SIZE);

    return TRUE;
}

#else // !MH_ARCH_ARM64

//-------------------------------------------------------------------------
static BOOL IsCodePadding(LPBYTE pInst, UINT size)
{
    UINT i;

    if (pInst[0] != 0x00 && pInst[0] != 0x90 && pInst[0] != 0xCC)
        return FALSE;

    for (i = 1; i < size; ++i)
    {
        if (pInst[i] != pInst[0])
            return FALSE;
    }
    return TRUE;
}

//-------------------------------------------------------------------------
BOOL CreateTrampolineFunction(PTRAMPOLINE ct)
{
#if defined(_M_X64) || defined(__x86_64__)
    CALL_ABS call = {
        0xFF, 0x15, 0x00000002, // FF15 00000002: CALL [RIP+8]
        0xEB, 0x08,             // EB 08:         JMP +10
        0x0000000000000000ULL   // Absolute destination address
    };
    JMP_ABS jmp = {
        0xFF, 0x25, 0x00000000, // FF25 00000000: JMP [RIP+6]
        0x0000000000000000ULL   // Absolute destination address
    };
    JCC_ABS jcc = {
        0x70, 0x0E,             // 7* 0E:         J** +16
        0xFF, 0x25, 0x00000000, // FF25 00000000: JMP [RIP+6]
        0x0000000000000000ULL   // Absolute destination address
    };
#else
    CALL_REL call = {
        0xE8,                   // E8 xxxxxxxx: CALL +5+xxxxxxxx
        0x00000000              // Relative destination address
    };
    JMP_REL jmp = {
        0xE9,                   // E9 xxxxxxxx: JMP +5+xxxxxxxx
        0x00000000              // Relative destination address
    };
    JCC_REL jcc = {
        0x0F, 0x80,             // 0F8* xxxxxxxx: J** +6+xxxxxxxx
        0x00000000              // Relative destination address
    };
#endif

    UINT8     oldPos   = 0;
    UINT8     newPos   = 0;
    ULONG_PTR jmpDest  = 0;     // Destination address of an internal jump.
    BOOL      finished = FALSE; // Is the function completed?
#if defined(_M_X64) || defined(__x86_64__)
    UINT8     instBuf[16];
#endif

    ct->patchAbove = FALSE;
    ct->nIP        = 0;

    do
    {
        HDE       hs;
        UINT      copySize;
        LPVOID    pCopySrc;
        ULONG_PTR pOldInst = (ULONG_PTR)ct->pTarget     + oldPos;
        ULONG_PTR pNewInst = (ULONG_PTR)ct->pTrampoline + newPos;

        copySize = HDE_DISASM((LPVOID)pOldInst, &hs);
        if (hs.flags & F_ERROR)
            return FALSE;

        pCopySrc = (LPVOID)pOldInst;
        if (oldPos >= sizeof(JMP_REL))
        {
            // The trampoline function is long enough.
            // Complete the function with the jump to the target function.
#if defined(_M_X64) || defined(__x86_64__)
            jmp.address = pOldInst;
#else
            jmp.operand = (UINT32)(pOldInst - (pNewInst + sizeof(jmp)));
#endif
            pCopySrc = &jmp;
            copySize = sizeof(jmp);

            finished = TRUE;
        }
#if defined(_M_X64) || defined(__x86_64__)
        else if ((hs.modrm & 0xC7) == 0x05)
        {
            // Instructions using RIP relative addressing. (ModR/M = 00???101B)

            // Modify the RIP relative address.
            PUINT32 pRelAddr;

            // Avoid using memcpy to reduce the footprint.
#ifndef ALLOW_INTRINSICS
            memcpy(instBuf, (LPBYTE)pOldInst, copySize);
#else
            __movsb(instBuf, (LPBYTE)pOldInst, copySize);
#endif
            pCopySrc = instBuf;

            // Relative address is stored at (instruction length - immediate value length - 4).
            pRelAddr = (PUINT32)(instBuf + hs.len - ((hs.flags & 0x3C) >> 2) - 4);
            *pRelAddr
                = (UINT32)((pOldInst + hs.len + (INT32)hs.disp.disp32) - (pNewInst + hs.len));

            // Complete the function if JMP (FF /4).
            if (hs.opcode == 0xFF && hs.modrm_reg == 4)
                finished = TRUE;
        }
#endif
        else if (hs.opcode == 0xE8)
        {
            // Direct relative CALL
            ULONG_PTR dest = pOldInst + hs.len + (INT32)hs.imm.imm32;
#if defined(_M_X64) || defined(__x86_64__)
            call.address = dest;
#else
            call.operand = (UINT32)(dest - (pNewInst + sizeof(call)));
#endif
            pCopySrc = &call;
            copySize = sizeof(call);
        }
        else if ((hs.opcode & 0xFD) == 0xE9)
        {
            // Direct relative JMP (EB or E9)
            ULONG_PTR dest = pOldInst + hs.len;

            if (hs.opcode == 0xEB) // isShort jmp
                dest += (INT8)hs.imm.imm8;
            else
                dest += (INT32)hs.imm.imm32;

            // Simply copy an internal jump.
            if ((ULONG_PTR)ct->pTarget <= dest
                && dest < ((ULONG_PTR)ct->pTarget + sizeof(JMP_REL)))
            {
                if (jmpDest < dest)
                    jmpDest = dest;
            }
            else
            {
#if defined(_M_X64) || defined(__x86_64__)
                jmp.address = dest;
#else
                jmp.operand = (UINT32)(dest - (pNewInst + sizeof(jmp)));
#endif
                pCopySrc = &jmp;
                copySize = sizeof(jmp);

                // Exit the function if it is not in the branch.
                finished = (pOldInst >= jmpDest);
            }
        }
        else if ((hs.opcode & 0xF0) == 0x70
            || (hs.opcode & 0xFC) == 0xE0
            || (hs.opcode2 & 0xF0) == 0x80)
        {
            // Direct relative Jcc
            ULONG_PTR dest = pOldInst + hs.len;

            if ((hs.opcode & 0xF0) == 0x70      // Jcc
                || (hs.opcode & 0xFC) == 0xE0)  // LOOPNZ/LOOPZ/LOOP/JECXZ
                dest += (INT8)hs.imm.imm8;
            else
                dest += (INT32)hs.imm.imm32;

            // Simply copy an internal jump.
            if ((ULONG_PTR)ct->pTarget <= dest
                && dest < ((ULONG_PTR)ct->pTarget + sizeof(JMP_REL)))
            {
                if (jmpDest < dest)
                    jmpDest = dest;
            }
            else if ((hs.opcode & 0xFC) == 0xE0)
            {
                // LOOPNZ/LOOPZ/LOOP/JCXZ/JECXZ to the outside are not supported.
                return FALSE;
            }
            else
            {
                UINT8 cond = ((hs.opcode != 0x0F ? hs.opcode : hs.opcode2) & 0x0F);
#if defined(_M_X64) || defined(__x86_64__)
                // Invert the condition in x64 mode to simplify the conditional jump logic.
                jcc.opcode  = 0x71 ^ cond;
                jcc.address = dest;
#else
                jcc.opcode1 = 0x80 | cond;
                jcc.operand = (UINT32)(dest - (pNewInst + sizeof(jcc)));
#endif
                pCopySrc = &jcc;
                copySize = sizeof(jcc);
            }
        }
        else if ((hs.opcode & 0xFE) == 0xC2)
        {
            // RET (C2 or C3)

            // Complete the function if not in a branch.
            finished = (pOldInst >= jmpDest);
        }

        // Can't alter the instruction length in a branch.
        if (pOldInst < jmpDest && copySize != hs.len)
            return FALSE;

        // Trampoline function is too large.
        if ((newPos + copySize) > TRAMPOLINE_MAX_SIZE)
            return FALSE;

        // Trampoline function has too many instructions.
        if (ct->nIP >= ARRAYSIZE(ct->oldIPs))
            return FALSE;

        ct->oldIPs[ct->nIP] = oldPos;
        ct->newIPs[ct->nIP] = newPos;
        ct->nIP++;

        // Avoid using memcpy to reduce the footprint.
#ifndef ALLOW_INTRINSICS
        memcpy((LPBYTE)ct->pTrampoline + newPos, pCopySrc, copySize);
#else
        __movsb((LPBYTE)ct->pTrampoline + newPos, (LPBYTE)pCopySrc, copySize);
#endif
        newPos += copySize;
        oldPos += hs.len;
    } while (!finished);

    // Is there enough place for a long jump?
    if (oldPos < sizeof(JMP_REL)
        && !IsCodePadding((LPBYTE)ct->pTarget + oldPos, sizeof(JMP_REL) - oldPos))
    {
        // Is there enough place for a short jump?
        if (oldPos < sizeof(JMP_REL_SHORT)
            && !IsCodePadding((LPBYTE)ct->pTarget + oldPos, sizeof(JMP_REL_SHORT) - oldPos))
        {
            return FALSE;
        }

        // Can we place the long jump above the function?
        if (!IsExecutableAddress((LPBYTE)ct->pTarget - sizeof(JMP_REL)))
            return FALSE;

        if (!IsCodePadding((LPBYTE)ct->pTarget - sizeof(JMP_REL), sizeof(JMP_REL)))
            return FALSE;

        ct->patchAbove = TRUE;
    }

#if defined(_M_X64) || defined(__x86_64__)
    // Create a relay function.
    jmp.address = (ULONG_PTR)ct->pDetour;

    ct->pRelay = (LPBYTE)ct->pTrampoline + newPos;
    memcpy(ct->pRelay, &jmp, sizeof(jmp));
#endif

    return TRUE;
}

#endif // MH_ARCH_ARM64
