/*
 * Copyright (C) 2026 mesa-mobile
 * SPDX-License-Identifier: MIT
 */

/*
 * A pair of 16-bit scalars costs an instruction, and until then a register for
 * each of them:
 *
 *    r1.h0 = FMA.f32 ...
 *    r2.h0 = FADD.f32 ...
 *    r3    = MKVEC.v2i16 r1.h0, r2.h0
 *
 * Valhall can write either half of a register and keep the other. As in r54p1:
 *
 *    r3.h0 = FMA.f32 ...
 *    r3.h1 = FADD.f32 ...
 *
 * This runs right before the register allocator, where a node can have more
 * than one definition. The first of the two writes kills the node as any other
 * write does. The second one has keep_half set, so that the node stays live
 * above it and nothing here needs to know about halves of a register. The node
 * is live where one of the three values was, the demand does not grow.
 */

#include "util/ralloc.h"
#include "valhall/va_compiler.h"
#include "valhall/valhall.h"
#include "bi_builder.h"
#include "bi_debug.h"
#include "compiler.h"

/* The half that a lane of a 16-bit source reads, -1 if it is not that simple */
static int
half_of_lane(enum bi_swizzle swz, unsigned lane)
{
   switch (swz) {
   case BI_SWIZZLE_H00:
      return 0;
   case BI_SWIZZLE_H11:
      return 1;
   case BI_SWIZZLE_H01:
      return lane;
   case BI_SWIZZLE_H10:
      return 1 - lane;
   default:
      return -1;
   }
}

static enum bi_swizzle
replicate(unsigned half)
{
   return half ? BI_SWIZZLE_H11 : BI_SWIZZLE_H00;
}

/* Each lane of the result only depends on the same lane of the sources */
static bool
is_lanewise(enum bi_opcode op)
{
   switch (op) {
   case BI_OPCODE_FMA_V2F16:
   case BI_OPCODE_FADD_V2F16:
   case BI_OPCODE_FMIN_V2F16:
   case BI_OPCODE_FMAX_V2F16:
   case BI_OPCODE_FCMP_OR_V2F16:
   case BI_OPCODE_FCMP_AND_V2F16:
   case BI_OPCODE_MUX_V2I16:
   case BI_OPCODE_CSEL_V2F16:
   case BI_OPCODE_CSEL_V2I16:
   case BI_OPCODE_CSEL_V2S16:
   case BI_OPCODE_CSEL_V2U16:
      return true;
   default:
      return false;
   }
}

static bool
has_swizzle16(const bi_instr *I, unsigned s)
{
   const struct va_src_info info = va_src_info(I->op, s);
   return info.swizzle && info.size == VA_SIZE_16;
}

/* Reading the other half instead is only another swizzle */
static bool
reads_any_half(const bi_instr *I, unsigned s)
{
   if (bi_get_opcode_props(I)->message || s >= valhall_opcodes[I->op].nr_srcs)
      return false;

   const struct va_src_info info = va_src_info(I->op, s);

   return (info.size == VA_SIZE_16 && (info.swizzle || info.lane)) ||
          (info.size == VA_SIZE_32 && (info.swizzle || info.widen));
}

static bool
is_zero_fau(bi_index x)
{
   return x.type == BI_INDEX_FAU && x.value == (BIR_FAU_IMMEDIATE | 0) &&
          !x.offset && !x.neg && !x.abs;
}

/* Can the instruction write what is now in one half to a given half and leave
 * the other alone? */
static bool
can_write_half(const bi_instr *I, unsigned from, unsigned to)
{
   if (I->nr_dests != 1)
      return false;

   switch (I->op) {
   /* The result is converted, and goes to either half */
   case BI_OPCODE_FMA_F32:
   case BI_OPCODE_FADD_F32:
      return I->dest[0].swizzle == BI_SWIZZLE_H00 && from == 0;

   case BI_OPCODE_V2F32_TO_V2F16:
      return I->dest[0].swizzle == BI_SWIZZLE_H01;

   case BI_OPCODE_IADD_IMM_I32:
      return I->dest[0].swizzle == BI_SWIZZLE_H01 && is_zero_fau(I->src[0]);

   default:
      break;
   }

   if (!is_lanewise(I->op) || I->dest[0].swizzle != BI_SWIZZLE_H01)
      return false;

   if (from == to)
      return true;

   bi_foreach_src(I, s) {
      if (has_swizzle16(I, s) ? half_of_lane(I->src[s].swizzle, from) < 0
                              : !is_zero_fau(I->src[s]))
         return false;
   }

   return true;
}

static void
write_half(bi_instr *I, unsigned from, unsigned to)
{
   I->dest[0].swizzle = replicate(to);

   if (from == to)
      return;

   if (I->op == BI_OPCODE_V2F32_TO_V2F16) {
      I->src[to] = I->src[from];
   } else if (I->op == BI_OPCODE_IADD_IMM_I32) {
      const uint32_t half = (I->index >> (16 * from)) & 0xffff;
      I->index = half | (half << 16);
   } else if (is_lanewise(I->op)) {
      bi_foreach_src(I, s) {
         if (has_swizzle16(I, s))
            I->src[s].swizzle =
               replicate(half_of_lane(I->src[s].swizzle, from));
      }
   }
}

/*
 * An instruction with two lanes of which only one is read needs only one half
 * of its sources. Say so in the swizzle: what reads one half of a value can as
 * well read the other one, once the value has moved there. In SSA form.
 */
void
bi_narrow_lane_reads(bi_context *ctx)
{
   /* The halves of each value that something needs */
   uint8_t *need = rzalloc_array(NULL, uint8_t, ctx->ssa_alloc);

   /* A phi may come before the definition of what it reads */
   bi_foreach_instr_global(ctx, I) {
      if (I->op == BI_OPCODE_PHI) {
         bi_foreach_ssa_src(I, s)
            need[I->src[s].value] = 0x3;
      }
   }

   bi_foreach_block_rev(ctx, block) {
      bi_foreach_instr_in_block_rev(block, I) {
         if (I->op == BI_OPCODE_PHI)
            continue;

         const bool lanewise = is_lanewise(I->op) && bi_is_ssa(I->dest[0]) &&
                               I->dest[0].swizzle == BI_SWIZZLE_H01;
         const unsigned lanes = lanewise ? need[I->dest[0].value] : 0;
         const int lane = lanes == 0x1 ? 0 : lanes == 0x2 ? 1 : -1;

         bi_foreach_src(I, s) {
            if (lane >= 0 && has_swizzle16(I, s)) {
               const int half = half_of_lane(I->src[s].swizzle, lane);
               if (half >= 0)
                  I->src[s].swizzle = replicate(half);
            }

            if (!bi_is_ssa(I->src[s]))
               continue;

            if (lane >= 0 && I->src[s].swizzle == BI_SWIZZLE_H01)
               need[I->src[s].value] |= 1u << lane;
            else if (I->src[s].swizzle == BI_SWIZZLE_H00)
               need[I->src[s].value] |= 0x1;
            else if (I->src[s].swizzle == BI_SWIZZLE_H11)
               need[I->src[s].value] |= 0x2;
            else
               need[I->src[s].value] |= 0x3;
         }
      }
   }

   ralloc_free(need);
}

struct use {
   bi_instr *I;
   unsigned src;
};

struct value {
   bi_instr *def;
   bi_block *block;
   unsigned ip;

   /* Definitions, and the words they write */
   unsigned nr_defs;
   uint8_t words, again;

   /* Uses, a range in the list of all of them */
   unsigned first_use, nr_uses;

   /* Has a fixed register. That is only safe if it is written late */
   bool fixed;
};

struct half {
   unsigned value;
   unsigned from;
};

/* One source of the pack, and whether it can go to the given half */
static bool
check_half(const bi_context *ctx, const struct value *vals,
           const struct use *uses, const bi_instr *pack, unsigned to,
           bool only_pack, unsigned first_reg, struct half *out)
{
   const bi_index src = pack->src[to];

   if (!bi_is_ssa(src) || src.offset || src.neg || src.abs ||
       src.value >= first_reg ||
       (src.swizzle != BI_SWIZZLE_H00 && src.swizzle != BI_SWIZZLE_H11))
      return false;

   const struct value *v = &vals[src.value];
   const unsigned from = src.swizzle == BI_SWIZZLE_H11;

   if (v->nr_defs != 1 || v->fixed || v->def->dest[0].offset ||
       v->def->keep_half || (only_pack && v->nr_uses != 1) ||
       !can_write_half(v->def, from, to))
      return false;

   for (unsigned i = 0; i < v->nr_uses; ++i) {
      const struct use *use = &uses[v->first_use + i];
      const bi_index x = use->I->src[use->src];

      if (x.swizzle != src.swizzle || x.offset ||
          (from != to && !reads_any_half(use->I, use->src)))
         return false;
   }

   *out = (struct half){src.value, from};
   return true;
}

/* A register of a phi has other definitions and holds something else before the
 * pack. That must not be needed any more where the first half is written. */
static bool
is_free_until(const bi_instr *first, const bi_instr *pack, bi_block *block,
              unsigned node)
{
   bool started = false;

   bi_foreach_instr_in_block(block, I) {
      if (I == pack)
         return started;

      if (started) {
         bi_foreach_ssa_src(I, s) {
            if (I->src[s].value == node)
               return false;
         }
         bi_foreach_dest(I, d) {
            if (I->dest[d].value == node)
               return false;
         }
      }

      started |= I == first;
   }

   return false;
}

static bool
merge(bi_context *ctx, struct value *vals, const struct use *uses,
      bi_instr *pack, bi_block *block, unsigned first_reg)
{
   const bi_index dest = pack->dest[0];
   struct value *d = &vals[dest.value];

   if (!bi_is_ssa(dest) || dest.swizzle != BI_SWIZZLE_H01 || d->fixed)
      return false;

   /* What else reads the halves can read them here as long as this is an
    * ordinary value. Do not tie it to a vector though. */
   const bool phi = dest.value >= first_reg;
   const bool plain = !phi && d->nr_defs == 1 && d->words == 0x1;

   if (!phi && (d->again & BITFIELD_BIT(dest.offset)))
      return false;

   struct half h[2];

   for (unsigned k = 0; k < 2; ++k) {
      if (!check_half(ctx, vals, uses, pack, k, !plain, first_reg, &h[k]))
         return false;
   }

   if (h[0].value == h[1].value)
      return false;

   const struct value *v[2] = {&vals[h[0].value], &vals[h[1].value]};
   const unsigned second = v[1]->ip > v[0]->ip;

   if (phi && (v[0]->block != block || v[1]->block != block ||
               !is_free_until(v[!second]->def, pack, block, dest.value)))
      return false;

   for (unsigned k = 0; k < 2; ++k) {
      bi_instr *def = v[k]->def;

      for (unsigned i = 0; i < v[k]->nr_uses; ++i) {
         const struct use *use = &uses[v[k]->first_use + i];
         bi_index *x = &use->I->src[use->src];

         x->value = dest.value;
         x->offset = dest.offset;
         x->swizzle = replicate(k);
      }

      write_half(def, h[k].from, k);
      def->dest[0].value = dest.value;
      def->dest[0].offset = dest.offset;
   }

   v[second]->def->keep_half = true;
   d->nr_defs++;
   d->again |= BITFIELD_BIT(dest.offset);
   bi_remove_instruction(pack);
   return true;
}

/* Returns whether there was anything to merge */
bool
bi_merge_halves(bi_context *ctx, unsigned first_reg)
{
   void *mem = ralloc_context(NULL);
   struct value *vals = rzalloc_array(mem, struct value, ctx->ssa_alloc);
   unsigned ip = 0, nr_uses = 0;
   bool any = false;

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         bi_foreach_ssa_dest(I, d) {
            struct value *v = &vals[I->dest[d].value];
            const uint8_t words = bi_writemask(I, d);

            v->def = I;
            v->block = block;
            v->ip = ip;
            v->nr_defs++;
            v->again |= v->words & words;
            v->words |= words;
            v->fixed |= I->op == BI_OPCODE_BLEND || I->op == BI_OPCODE_ATEST ||
                        I->op == BI_OPCODE_ZS_EMIT;
         }

         bi_foreach_ssa_src(I, s) {
            struct value *v = &vals[I->src[s].value];

            v->nr_uses++;
            v->fixed |=
               (I->op == BI_OPCODE_BLEND && (s == 0 || s == 4)) ||
               ((I->op == BI_OPCODE_ATEST || I->op == BI_OPCODE_ZS_EMIT) &&
                s == 0);
         }

         any |= I->op == BI_OPCODE_MKVEC_V2I16;
         ip++;
      }
   }

   if (!any) {
      ralloc_free(mem);
      return false;
   }

   any = false;

   for (unsigned i = 0; i < ctx->ssa_alloc; ++i) {
      vals[i].first_use = nr_uses;
      nr_uses += vals[i].nr_uses;
      vals[i].nr_uses = 0;
   }

   struct use *uses = ralloc_array(mem, struct use, nr_uses);

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_src(I, s) {
         struct value *v = &vals[I->src[s].value];
         uses[v->first_use + v->nr_uses++] = (struct use){I, s};
      }
   }

   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (I->op == BI_OPCODE_MKVEC_V2I16)
            any |= merge(ctx, vals, uses, I, block, first_reg);
      }
   }

   ralloc_free(mem);
   return any;
}
