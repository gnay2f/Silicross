/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CPU interpreter for the exact, bounded instruction family exercised by the
 * synthetic shader. Decode with LLVM MC, independently of ACO. */
#include "phoenix2_model.h"
#include "llvm-c/Disassembler.h"

#include <stdio.h>
#include <string.h>

void LLVMInitializeAMDGPUTargetInfo(void);
void LLVMInitializeAMDGPUTargetMC(void);
void LLVMInitializeAMDGPUDisassembler(void);

enum op {
   MOV,
   DUAL_MOV,
   SHIFT_PAIR,
   ADD_CARRY,
   ADD_WITH_CARRY,
   LOAD,
   WAIT_LOAD,
   XOR,
   STORE,
   DELAY,
   END,
};

struct instruction {
   enum op op;
   unsigned dst, src, src2, shift;
   uint32_t literal;
   bool immediate;
};

static bool decode(const char *s, unsigned wave, struct instruction *inst)
{
   const char *cc = wave == 32 ? "vcc_lo" : "vcc";
   char carry[8], input_carry[8];
   unsigned a = 0, b = 0, c = 0, d = 0, e = 0;
   int end = -1;
   while (*s == ' ' || *s == '\t')
      s++;

   if (sscanf(s, "v_mov_b32_e32 v%u, v%u%n", &a, &b, &end) == 2 && end >= 0 && !s[end])
      *inst = (struct instruction){.op = MOV, .dst = a, .src = b};
   else if (sscanf(s, "v_mov_b32_e32 v%u, %u%n", &a, &b, &end) == 2 && end >= 0 && !s[end])
      *inst = (struct instruction){.op = MOV, .dst = a, .literal = b, .immediate = true};
   else if (wave == 32 &&
            sscanf(s, "v_dual_mov_b32 v%u, %u :: v_dual_mov_b32 v%u, v%u%n", &a, &b, &c, &d, &end) == 4 &&
            end >= 0 && !s[end] && a != c)
      *inst = (struct instruction){.op = DUAL_MOV, .dst = a, .src = d, .src2 = c, .literal = b};
   else if (sscanf(s, "v_lshlrev_b64 v[%u:%u], %u, v[%u:%u]%n", &a, &b, &c, &d, &e, &end) == 5 && end >= 0 &&
            !s[end] && a < 31 && d < 31 && b == a + 1 && e == d + 1 && c < 64)
      *inst = (struct instruction){.op = SHIFT_PAIR, .dst = a, .src = d, .shift = c};
   else if (sscanf(s, "v_add_co_u32 v%u, %7[^,], s%u, v%u%n", &a, carry, &b, &c, &end) == 4 && end >= 0 &&
            !s[end] && !strcmp(carry, cc) && b < 4)
      *inst = (struct instruction){.op = ADD_CARRY, .dst = a, .src = c, .src2 = b};
   else if (sscanf(s, "v_add_co_ci_u32_e32 v%u, %7[^,], s%u, v%u, %7s%n", &a, carry, &b, &c, input_carry,
                   &end) == 5 &&
            end >= 0 && !s[end] && !strcmp(carry, cc) && !strcmp(input_carry, cc) && b < 4)
      *inst = (struct instruction){.op = ADD_WITH_CARRY, .dst = a, .src = c, .src2 = b};
   else if (sscanf(s, "global_load_b32 v%u, v[%u:%u], off%n", &a, &b, &c, &end) == 3 && end >= 0 && !s[end] &&
            b < 31 && c == b + 1)
      *inst = (struct instruction){.op = LOAD, .dst = a, .src = b};
   else if (sscanf(s, "global_store_b32 v[%u:%u], v%u, off%n", &a, &b, &c, &end) == 3 && end >= 0 &&
            !s[end] && a < 31 && b == a + 1)
      *inst = (struct instruction){.op = STORE, .dst = a, .src = c};
   else if (sscanf(s, "v_xor_b32_e32 v%u, v%u, v%u%n", &a, &b, &c, &end) == 3 && end >= 0 && !s[end])
      *inst = (struct instruction){.op = XOR, .dst = a, .src = b, .src2 = c};
   else if (sscanf(s, "v_xor_b32_e32 v%u, 0x%x, v%u%n", &a, &b, &c, &end) == 3 &&
            end >= 0 && !s[end])
      *inst = (struct instruction){.op = XOR, .dst = a, .src = c, .literal = b, .immediate = true};
   else if (!strcmp(s, "s_waitcnt vmcnt(0)"))
      *inst = (struct instruction){.op = WAIT_LOAD};
   else if (!strcmp(s, "s_delay_alu instid0(VALU_DEP_1)") ||
            !strcmp(s, "s_delay_alu instid0(VALU_DEP_1) | instskip(SKIP_2) | instid1(VALU_DEP_1)") ||
            !strcmp(s, "s_delay_alu instid0(VALU_DEP_1) | instskip(NEXT) | instid1(VALU_DEP_1)"))
      *inst = (struct instruction){.op = DELAY};
   else if (!strcmp(s, "s_endpgm"))
      *inst = (struct instruction){.op = END};
   else
      return false;
   return inst->dst < 32 && inst->src < 32 && inst->src2 < 32;
}

static uint64_t pair(const uint32_t *v, unsigned index)
{
   return (uint64_t)v[index] | (uint64_t)v[index + 1] << 32;
}

static bool lane(const struct instruction *program, unsigned count, unsigned local_id, uint64_t input_va,
                 uint64_t output_va, const uint32_t *input, uint32_t *output, uint64_t *written)
{
   uint32_t v[32] = {local_id};
   const uint32_t s[] = {(uint32_t)input_va, input_va >> 32, (uint32_t)output_va, output_va >> 32};
   bool carry = false, have_carry = false, loading = false;
   uint32_t defined = 1; /* v0 holds the packed local invocation ID. */
   unsigned loads = 0, stores = 0;
   for (unsigned i = 0; i < count; i++) {
      const struct instruction *insn = &program[i];
      uint32_t *dest = &v[insn->dst];
      uint32_t src = v[insn->src];
      uint32_t src2 = v[insn->src2];
      uint32_t src_bit = UINT32_C(1) << insn->src;
      uint32_t dst_bit = UINT32_C(1) << insn->dst;
      uint32_t src2_bit = UINT32_C(1) << insn->src2;
      uint64_t result;
      unsigned word;
      uint64_t base;
      switch (insn->op) {
      case MOV:
         if (!insn->immediate && !(defined & src_bit))
            return false;
         *dest = insn->immediate ? insn->literal : src;
         defined |= dst_bit;
         break;
      case DUAL_MOV:
         if (!(defined & src_bit))
            return false;
         *dest = insn->literal;
         v[insn->src2] = src;
         defined |= dst_bit | src2_bit;
         break;
      case SHIFT_PAIR:
         if ((defined & (src_bit | (src_bit << 1))) != (src_bit | (src_bit << 1)))
            return false;
         defined |= dst_bit | (dst_bit << 1);
         result = pair(v, insn->src) << insn->shift;
         dest[0] = result;
         dest[1] = result >> 32;
         break;
      case ADD_CARRY:
      case ADD_WITH_CARRY:
         if (!(defined & src_bit) || (insn->op == ADD_WITH_CARRY && !have_carry))
            return false;
         result = (uint64_t)src + s[insn->src2] + (insn->op == ADD_WITH_CARRY && carry);
         *dest = result;
         defined |= dst_bit;
         carry = result >> 32;
         have_carry = true;
         break;
      case LOAD:
      case STORE:
         if (insn->op == LOAD) {
            if ((defined & (src_bit | (src_bit << 1))) != (src_bit | (src_bit << 1)))
               return false;
         } else if ((defined & (dst_bit | (dst_bit << 1) | src_bit)) !=
                    (dst_bit | (dst_bit << 1) | src_bit)) {
            return false;
         }
         result = pair(v, insn->op == LOAD ? insn->src : insn->dst);
         base = insn->op == LOAD ? input_va : output_va;
         if (result < base || result - base >= PHOENIX2_BYTES || (result - base) % 4)
            return false;
         word = (result - base) / 4;
         if (word != local_id)
            return false; /* No cross-lane alias or ordering assumption. */
         if (insn->op == LOAD) {
            if (loading || loads++)
               return false;
            *dest = input[word];
            defined |= dst_bit;
            loading = true;
         } else {
            uint64_t bit = UINT64_C(1) << word;
            if (loading || (*written & bit) || stores++)
               return false;
            output[word] = src;
            *written |= bit;
         }
         break;
      case XOR:
         if (loading || !(defined & src_bit) || (!insn->immediate && !(defined & src2_bit)))
            return false;
         *dest = src ^ (insn->immediate ? insn->literal : src2);
         defined |= dst_bit;
         break;
      case WAIT_LOAD:
         if (!loading)
            return false;
         loading = false;
         break;
      case DELAY:
         break; /* CPU execution is already ordered. */
      case END:
         return !loading && loads == 1 && stores == 1 && i + 1 == count;
      }
   }
   return false;
}

bool phoenix2_run_isa(uint8_t *code, unsigned size, unsigned wave, uint64_t input_va, uint64_t output_va,
                      const uint32_t input[PHOENIX2_LANES], uint32_t output[PHOENIX2_LANES])
{
   if ((wave != 32 && wave != 64) || !size || size > PHOENIX2_MAX_CODE)
      return false;
   LLVMInitializeAMDGPUTargetInfo();
   LLVMInitializeAMDGPUTargetMC();
   LLVMInitializeAMDGPUDisassembler();
   LLVMDisasmContextRef mc = LLVMCreateDisasmCPUFeatures("amdgcn-amd-amdhsa", "gfx1103",
                                                         wave == 32 ? "-wavefrontsize64,+wavefrontsize32"
                                                                    : "+wavefrontsize64,-wavefrontsize32",
                                                         NULL, 0, NULL, NULL);
   if (!mc)
      return false;
   struct instruction program[32];
   unsigned count = 0, offset = 0;
   while (offset < size && count < sizeof(program) / sizeof(program[0])) {
      char line[160] = {0};
      size_t length = LLVMDisasmInstruction(mc, code + offset, size - offset, offset, line, sizeof(line));
      if (!length || !decode(line, wave, &program[count])) {
         fprintf(stderr, "Phoenix2 refused GFX1103 instruction at +%02x %s\n", offset, line);
         break;
      }
      offset += length;
      count++;
   }
   LLVMDisasmDispose(mc);
   if (offset != size)
      return false;
   uint64_t written = 0;
   for (unsigned group = 0; group < PHOENIX2_LANES; group += wave)
      for (unsigned thread = 0; thread < wave; thread++)
         if (!lane(program, count, group + thread, input_va, output_va, input, output, &written))
            return false;
   return written == UINT64_MAX;
}
