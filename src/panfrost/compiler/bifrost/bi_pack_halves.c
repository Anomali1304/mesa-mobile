/*
 * Copyright (C) 2026 mesa-mobile
 * SPDX-License-Identifier: MIT
 */

/*
 * The register allocator gives every SSA value whole registers, 16-bit scalars
 * too. A shader that needs a few more than 32 registers runs with half the
 * threads, and then waits for textures it could have hidden behind the others.
 *
 * Put pairs of 16-bit scalars that are live across the place with the highest
 * demand into one register. That costs a MKVEC for each register won; reading
 * the halves back is free, all the instructions considered here swizzle.
 */

#include "util/ralloc.h"
#include "bi_builder.h"
#include "compiler.h"

/* Valhall instructions whose source s can be either half of a register */
static bool
reads_any_half(const bi_instr *I, unsigned s)
{
   switch (I->op) {
   case BI_OPCODE_FMA_F32:
   case BI_OPCODE_FMA_V2F16:
      return s < 3;
   case BI_OPCODE_FADD_F32:
   case BI_OPCODE_FADD_V2F16:
   case BI_OPCODE_FADD_LSCALE_F32:
   case BI_OPCODE_MKVEC_V2I16:
      return s < 2;
   case BI_OPCODE_F16_TO_F32:
   case BI_OPCODE_FADD_IMM_V2F16:
   case BI_OPCODE_FREXPE_F32:
   case BI_OPCODE_FLOGD_F32:
   case BI_OPCODE_FRCP_F32:
   case BI_OPCODE_FRSQ_F32:
      return s == 0;
   default:
      return false;
   }
}

struct half_value {
   /* Where it is defined */
   bi_block *block;
   unsigned ip;

   /* The one half that is read, or none / both */
   bool read, bad;
   enum bi_swizzle half;

   /* Last read in the block with the highest demand */
   unsigned last;
};

struct peak {
   unsigned demand;
   bi_block *block;
   unsigned ip;
};

/* As bi_calc_register_demand(), and where the highest demand is */
static struct peak
find_peak(bi_context *ctx, const uint8_t *widths)
{
   struct peak peak = {0};

   bi_foreach_block(ctx, block) {
      unsigned demand = 0, late = 0, ip = 0, v;

      BITSET_FOREACH_SET(v, block->ssa_live_in, ctx->ssa_alloc)
         demand += widths[v];

      if (demand > peak.demand)
         peak = (struct peak){demand, block, 0};

      bi_foreach_instr_in_block(block, I) {
         if (I->op == BI_OPCODE_PHI) {
            ip++;
            continue;
         }

         demand -= late;
         late = 0;

         bi_foreach_ssa_src(I, s) {
            bool dupe = !I->src[s].kill_ssa;

            for (unsigned i = 0; i < s; ++i)
               dupe |= bi_is_equiv(I->src[i], I->src[s]);

            if (!dupe)
               demand -= widths[I->src[s].value];
         }

         bi_foreach_ssa_dest(I, d) {
            unsigned w = widths[I->dest[d].value];
            unsigned pot = util_next_power_of_two(w);

            demand += pot;
            late += pot - w;
         }

         if (demand > peak.demand)
            peak = (struct peak){demand, block, ip};

         ip++;
      }
   }

   return peak;
}

static void
gather(bi_context *ctx, const struct peak *p, const uint8_t *widths,
       struct half_value *vals)
{
   bi_foreach_block(ctx, block) {
      unsigned ip = 0;

      bi_foreach_instr_in_block(block, I) {
         bi_foreach_ssa_dest(I, d) {
            struct half_value *v = &vals[I->dest[d].value];

            v->block = block;
            v->ip = ip;
            v->bad |= widths[I->dest[d].value] != 1 || I->op == BI_OPCODE_PHI;
         }

         bi_foreach_ssa_src(I, s) {
            struct half_value *v = &vals[I->src[s].value];
            enum bi_swizzle swz = I->src[s].swizzle;

            v->bad |= !reads_any_half(I, s) || I->src[s].offset ||
                      (swz != BI_SWIZZLE_H00 && swz != BI_SWIZZLE_H11) ||
                      (v->read && v->half != swz);
            v->read = true;
            v->half = swz;

            if (block == p->block)
               v->last = ip;
         }

         ip++;
      }
   }
}

/* A half that is live across the peak. What reads a value from another block
 * after this one may be reached around it as well, so those have to end here.
 */
static bool
is_candidate(const struct half_value *v, unsigned value, const struct peak *p)
{
   const bool live_out = BITSET_TEST(p->block->ssa_live_out, value);

   if (v->bad || !v->read)
      return false;

   if (v->block == p->block ? v->ip >= p->ip
                            : live_out || !BITSET_TEST(p->block->ssa_live_in,
                                                       value))
      return false;

   return live_out || v->last > p->ip;
}

static bool
pack_two(bi_context *ctx, const struct peak *p, const uint8_t *widths,
         void *memctx)
{
   const unsigned count = ctx->ssa_alloc;
   struct half_value *vals = rzalloc_array(memctx, struct half_value, count);
   unsigned *cand = ralloc_array(memctx, unsigned, count);
   unsigned nr_cand = 0, pick[2], best = 0, start = 0;

   gather(ctx, p, widths, vals);

   for (unsigned i = 0; i < count; ++i) {
      if (is_candidate(&vals[i], i, p))
         cand[nr_cand++] = i;
   }

   /* The two that are live together for the longest time */
   for (unsigned i = 0; i < nr_cand; ++i) {
      for (unsigned j = i + 1; j < nr_cand; ++j) {
         const struct half_value *a = &vals[cand[i]], *b = &vals[cand[j]];
         unsigned from = MAX2(a->block == p->block ? a->ip + 1 : 0,
                              b->block == p->block ? b->ip + 1 : 0);
         unsigned to = MIN2(
            BITSET_TEST(p->block->ssa_live_out, cand[i]) ? 1u << 30 : a->last,
            BITSET_TEST(p->block->ssa_live_out, cand[j]) ? 1u << 30 : b->last);

         if (to - from > best) {
            best = to - from;
            start = from;
            pick[0] = cand[i];
            pick[1] = cand[j];
         }
      }
   }

   if (!best)
      return false;

   bi_index packed = bi_temp(ctx);
   unsigned ip = 0;
   bool done = false;

   bi_foreach_block_from(ctx, p->block, block) {
      bi_foreach_instr_in_block_safe(block, I) {
         if (block == p->block && ip++ < start)
            continue;

         if (!done) {
            /* These stay at the start of the block */
            if (I->op == BI_OPCODE_PHI ||
                (I->op == BI_OPCODE_MOV_I32 &&
                 I->src[0].type == BI_INDEX_REGISTER))
               continue;

            bi_builder b = bi_init_builder(ctx, bi_before_instr(I));
            bi_index src[2];

            for (unsigned k = 0; k < 2; ++k) {
               src[k] = bi_get_index(pick[k]);
               src[k].swizzle = vals[pick[k]].half;
            }

            bi_mkvec_v2i16_to(&b, packed, src[0], src[1]);
            done = true;
         }

         bi_foreach_ssa_src(I, s) {
            for (unsigned k = 0; k < 2; ++k) {
               /* A value from another block is packed for this block only */
               if (I->src[s].value != pick[k] ||
                   (block != p->block && vals[pick[k]].block != p->block))
                  continue;

               I->src[s].value = packed.value;
               I->src[s].swizzle = k ? BI_SWIZZLE_H11 : BI_SWIZZLE_H00;
               break;
            }
         }
      }
   }

   return done;
}

/*
 * Pack one pair where the demand is highest. Returns false if nothing there can
 * be packed, the demand of the shader stays as it is then.
 */
bool
bi_pack_halves(bi_context *ctx)
{
   void *memctx = ralloc_context(NULL);
   uint8_t *widths = rzalloc_array(memctx, uint8_t, ctx->ssa_alloc);

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_dest(I, d)
         widths[I->dest[d].value] =
            I->op == BI_OPCODE_PHI ? 1 : bi_count_write_registers(I, d);
   }

   bi_compute_liveness_ssa(ctx);

   struct peak p = find_peak(ctx, widths);
   bool progress = pack_two(ctx, &p, widths, memctx);

   ralloc_free(memctx);
   return progress;
}
