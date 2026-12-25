/*
 * Copyright 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "bi_builder.h"
#include "compiler.h"

struct lower_spill_ctx {
   bi_context *shader;
   uint32_t *sizes;
   /* If bi_index::memory, tls_loc[idx.value] is valid. */
   uint32_t *tls_loc;
   /* Bytes of spill memory used so far. */
   uint32_t spill_count;
};

static void
lower_memmov(struct lower_spill_ctx* ctx, bi_instr *I, uint32_t tls_base)
{
   assert(I->op == BI_OPCODE_MEMMOV);
   assert(I->nr_srcs == 1 && I->nr_dests == 1);
   assert(I->src[0].memory || I->dest[0].memory);

   bi_builder b = bi_init_builder(ctx->shader, bi_before_instr(I));

   bi_index src = I->src[0];
   bi_index dst = I->dest[0];

   const bool load = I->src[0].memory;
   const uint32_t mem = load ? src.value : dst.value;
   const unsigned offset = tls_base + ctx->tls_loc[mem];
   const unsigned words = ctx->sizes[mem];

   if (words <= 4) {
      if (load)
         bi_load_tl(&b, words * 32, dst, offset);
      else
         bi_store_tl(&b, words * 32, src, offset);
   } else {
      /* A TEX_DUAL returns up to 8 registers, a load or store takes 4. This
       * is still SSA, so go through vec4 temporaries. */
      bi_index comps[8];
      assert(words <= ARRAY_SIZE(comps));

      for (unsigned c = 0; c < words; ++c)
         comps[c] = bi_temp(ctx->shader);

      if (!load) {
         bi_instr *split = bi_split_i32_to(&b, words, src);
         bi_foreach_dest(split, d)
            split->dest[d] = comps[d];
      }

      for (unsigned c = 0; c < words; c += 4) {
         const unsigned n = MIN2(words - c, 4);
         bi_index vec = bi_temp(ctx->shader);

         if (load) {
            bi_load_tl(&b, n * 32, vec, offset + (c * 4));
            bi_instr *split = bi_split_i32_to(&b, n, vec);
            bi_foreach_dest(split, d)
               split->dest[d] = comps[c + d];
         } else {
            bi_instr *collect = bi_collect_i32_to(&b, vec, n);
            bi_foreach_src(collect, s)
               collect->src[s] = comps[c + s];
            bi_store_tl(&b, n * 32, vec, offset + (c * 4));
         }
      }

      if (load) {
         bi_instr *collect = bi_collect_i32_to(&b, dst, words);
         bi_foreach_src(collect, s)
            collect->src[s] = comps[s];
      }
   }

   bi_remove_instruction(I);
}

/* For vector phis, bi_out_of_ssa expects the width in bi_instr::table. */
static void
lower_phi_size(struct lower_spill_ctx *ctx, bi_instr *I)
{
   assert(I->op == BI_OPCODE_PHI);
   assert(I->nr_dests == 1);

#ifndef NDEBUG
   /* Sanity check. */

   unsigned words = 1;
   words = MAX2(words, ctx->sizes[I->dest[0].value]);

   bi_foreach_ssa_src(I, s)
      words = MAX2(words, ctx->sizes[I->src[s].value]);

   assert(words == ctx->sizes[I->dest[0].value]);
#endif

   I->table = ctx->sizes[I->dest[0].value];
   assert(I->table <= 4);
}

static void
lower_mem_phi(struct lower_spill_ctx *ctx, bi_instr *I, uint32_t tls_base)
{
   assert(I->op == BI_OPCODE_PHI);
   assert(I->nr_dests == 1);

   /* PHIs get lowered in bi_out_of_ssa, which expects memory operands to
    * provide the actual TLS offset as bi_index::value.
    */

   if (I->dest[0].memory) {
      const bi_index dst = I->dest[0];
      I->dest[0].value = tls_base + ctx->tls_loc[dst.value];
   }

   bi_foreach_src(I, s) {
      const bi_index src = I->src[s];
      if (!src.memory)
         continue;

      assert(ctx->tls_loc[src.value] != UINT32_MAX && "Undefined source");
      I->src[s].value = tls_base + ctx->tls_loc[src.value];
   }
}

static void
assign_tls_locations(struct lower_spill_ctx *ctx) {
   bi_foreach_instr_global(ctx->shader, I) {
      bi_foreach_ssa_dest(I, d) {
         bi_index dst = I->dest[d];
         if (!dst.memory)
            continue;

         assert(I->op == BI_OPCODE_MEMMOV || I->op == BI_OPCODE_PHI);
         assert(ctx->tls_loc[dst.value] == UINT32_MAX && "Broken SSA");

         unsigned size = ctx->sizes[dst.value];
         unsigned alignment = (size <= 1) ? 4 : (size == 2) ? 8 : 16;

         ctx->spill_count = ALIGN_POT(ctx->spill_count, alignment);
         ctx->tls_loc[dst.value] = ctx->spill_count;
         ctx->spill_count += 4 * size;
      }
   }
}

unsigned
bi_lower_spill(bi_context* ctx, uint32_t tls_base) {
   void* memctx = ralloc_context(NULL);

   uint32_t *sizes = rzalloc_array(memctx, uint32_t, ctx->ssa_alloc);
   uint32_t *tls_loc = ralloc_array(memctx, uint32_t, ctx->ssa_alloc);
   memset(tls_loc, 0xff, sizeof(uint32_t) * ctx->ssa_alloc);

   bi_record_sizes(ctx, sizes);

   struct lower_spill_ctx lctx = {
      .shader = ctx,
      .sizes = sizes,
      .tls_loc = tls_loc,
      .spill_count = 0,
   };

   assign_tls_locations(&lctx);

   /* Before adding SSA values, lower phi sizes. */
   bi_foreach_instr_global_safe(ctx, I) {
      if (I->op == BI_OPCODE_PHI)
         lower_phi_size(&lctx, I);
   }

   bi_foreach_instr_global_safe(ctx, I) {
      switch (I->op) {
      case BI_OPCODE_MEMMOV:
         lower_memmov(&lctx, I, tls_base);
         break;
      case BI_OPCODE_PHI:
         lower_mem_phi(&lctx, I, tls_base);
         break;
      default:
         break;
      }
   }

   ralloc_free(memctx);

   return lctx.spill_count;
}
