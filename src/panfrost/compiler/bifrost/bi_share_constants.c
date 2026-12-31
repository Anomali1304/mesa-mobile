/*
 * Copyright (C) 2026 mesa-mobile
 * SPDX-License-Identifier: MIT
 */

/*
 * A shader with many uniforms has no room left in the FAU for its constants and
 * texture descriptors. They are loaded into registers then, again and again,
 * because the passes before the register allocator keep live ranges short.
 *
 * Afterwards it is known which registers the shader never touches. Those can
 * hold what is loaded more than once, for as long as it is needed. r54p1 keeps
 * constants in registers as well.
 *
 * 1. Texture descriptors are pairs of registers, and the upper half is always
 *    the same zero. All fetches share one pair: the upper half is loaded once,
 *    the lower one when the texture or the sampler changes.
 * 2. Constants and uniforms that are loaded most often get the other registers.
 */

#include "util/ralloc.h"
#include "util/u_dynarray.h"
#include "util/u_qsort.h"
#include "valhall/va_compiler.h"
#include "valhall/valhall.h"
#include "bi_builder.h"
#include "bi_debug.h"
#include "compiler.h"

/* What a register was loaded with. Constants are their value, uniforms have
 * this bit, their slot and the word in it. */
#define KEY_UNIFORM (1ull << 32)
#define KEY_UNKNOWN UINT64_MAX

struct load {
   bi_instr *I;
   bi_block *block;
   uint64_t key;
   /* Something reads the register that cannot read another one */
   bool pinned;
};

struct use {
   unsigned load;
   bi_instr *I;
   unsigned src;
};

struct group {
   uint64_t key;
   unsigned count;
};

static uint64_t
read_mask(const bi_instr *I, unsigned s)
{
   return I->src[s].type == BI_INDEX_REGISTER
             ? BITFIELD64_MASK(bi_count_read_registers(I, s)) << I->src[s].value
             : 0;
}

static uint64_t
write_mask(const bi_instr *I, unsigned d)
{
   return I->dest[d].type == BI_INDEX_REGISTER
             ? BITFIELD64_MASK(bi_count_write_registers(I, d))
                  << I->dest[d].value
             : 0;
}

/* The constant or uniform that this instruction puts into a register */
static uint64_t
loaded_key(const bi_instr *I)
{
   if (I->nr_dests != 1 || I->dest[0].type != BI_INDEX_REGISTER ||
       I->dest[0].swizzle != BI_SWIZZLE_H01 || I->nr_srcs != 1)
      return KEY_UNKNOWN;

   const bi_index x = I->src[0];
   if (x.type != BI_INDEX_FAU || x.swizzle != BI_SWIZZLE_H01 || x.abs || x.neg)
      return KEY_UNKNOWN;

   const bool zero = x.value == (BIR_FAU_IMMEDIATE | 0) && !x.offset;

   if (I->op == BI_OPCODE_IADD_IMM_I32 && zero)
      return I->index;
   if (I->op == BI_OPCODE_MOV_I32 && zero)
      return 0;
   if (I->op == BI_OPCODE_MOV_I32 && (x.value & BIR_FAU_UNIFORM))
      return KEY_UNIFORM | ((x.value & ~BIR_FAU_UNIFORM) << 1) | x.offset;

   return KEY_UNKNOWN;
}

static void
emit_load(bi_context *ctx, bi_cursor cursor, unsigned reg, uint64_t key)
{
   bi_builder b = bi_init_builder(ctx, cursor);

   if (key & KEY_UNIFORM) {
      const unsigned word = key & ~KEY_UNIFORM;
      bi_mov_i32_to(
         &b, bi_register(reg),
         bi_fau((enum bir_fau)(BIR_FAU_UNIFORM | (word >> 1)), word & 1));
   } else {
      bi_iadd_imm_i32_to(&b, bi_register(reg),
                         bi_fau((enum bir_fau)(BIR_FAU_IMMEDIATE | 0), false),
                         key);
   }
}

/* The source of a fetch that is a descriptor of two single registers, -1 if
 * there is none */
static int
descriptor_src(const bi_instr *I)
{
   if (!va_op_is_tex_desc(I->op))
      return -1;

   for (unsigned s = 0; s + 1 < MIN2(3, I->nr_srcs); ++s) {
      const bi_index lo = I->src[s], hi = I->src[s + 1];

      if (va_src_info(I->op, s).size == VA_SIZE_64 &&
          lo.type == BI_INDEX_REGISTER && hi.type == BI_INDEX_REGISTER &&
          bi_count_read_registers(I, s) == 1 && hi.value == lo.value + 1)
         return s;
   }

   return -1;
}

/* Any register does for this source */
static bool
is_plain_src(const bi_instr *I, unsigned s)
{
   return bi_get_opcode_props(I)->message == BIFROST_MESSAGE_NONE &&
          bi_count_read_registers(I, s) == 1 && !bi_is_staging_src(I, s) &&
          s < valhall_opcodes[I->op].nr_srcs &&
          va_src_info(I->op, s).size != VA_SIZE_64;
}

/* Registers no instruction touches */
static uint64_t
unused_registers(bi_context *ctx)
{
   /* Without the middle of the register file there are all the threads */
   uint64_t unused = ctx->info.work_reg_count <= 32
                        ? BITFIELD64_MASK(16) | (BITFIELD64_MASK(16) << 48)
                        : ~0ull;

   /* A blend shader may read the sample ID, no instruction says so */
   unused &= ~BITFIELD64_BIT(bi_preload_reg(BI_PRELOAD_SAMPLE_ID, ctx->arch));

   bi_foreach_instr_global(ctx, I) {
      bi_foreach_src(I, s)
         unused &= ~read_mask(I, s);
      bi_foreach_dest(I, d)
         unused &= ~write_mask(I, d);
   }

   return unused;
}

static void
track_constants(const bi_instr *I, uint64_t known[64])
{
   bi_foreach_dest(I, d) {
      u_foreach_bit64(r, write_mask(I, d))
         known[r] = KEY_UNKNOWN;
   }

   const uint64_t key = loaded_key(I);
   if (key != KEY_UNKNOWN)
      known[I->dest[0].value] = key;
}

/* Whether the source is a descriptor of constants, and which */
static int
known_descriptor(const bi_instr *I, const uint64_t known[64], uint64_t *lo,
                 uint64_t *hi)
{
   const int s = descriptor_src(I);
   if (s < 0)
      return -1;

   *lo = known[I->src[s].value];
   *hi = known[I->src[s].value + 1];

   return ((*lo | *hi) & ~(uint64_t)UINT32_MAX) ? -1 : s;
}

/* Loads that nothing reads any more */
static void
remove_dead_loads(bi_context *ctx)
{
   bi_postra_liveness(ctx);

   bi_foreach_block(ctx, block) {
      uint64_t live = block->reg_live_out;

      bi_foreach_instr_in_block_safe_rev(block, I) {
         if (loaded_key(I) != KEY_UNKNOWN && !(live & write_mask(I, 0)))
            bi_remove_instruction(I);
         else
            live = bi_postra_liveness_ins(live, I);
      }
   }
}

static void
share_descriptors(bi_context *ctx, void *mem, uint64_t *unused)
{
   const uint64_t pairs = *unused & (*unused >> 1) & 0x5555555555555555ull;
   if (!pairs)
      return;

   /* What the upper half usually is, and whether the load of its own pays */
   uint64_t upper = KEY_UNKNOWN;
   unsigned count = 0;
   uint64_t known[64], lo, hi;

   bi_foreach_block(ctx, block) {
      memset(known, 0xff, sizeof(known));

      bi_foreach_instr_in_block(block, I) {
         if (known_descriptor(I, known, &lo, &hi) >= 0) {
            if (upper == KEY_UNKNOWN)
               upper = hi;
            count += hi == upper;
         }

         track_constants(I, known);
      }
   }

   if (count < 2)
      return;

   const unsigned reg = ffsll(pairs) - 1;
   *unused &= ~BITFIELD64_RANGE(reg, 2);

   /* What the lower half holds at the end of each block */
   uint64_t *end = ralloc_array(mem, uint64_t, ctx->num_blocks);
   for (unsigned i = 0; i < ctx->num_blocks; ++i)
      end[i] = KEY_UNKNOWN;

   bi_foreach_block(ctx, block) {
      uint64_t held = KEY_UNKNOWN;
      bool first = true;

      bi_foreach_predecessor(block, pred) {
         const uint64_t v = end[(*pred)->index];
         held = first || held == v ? v : KEY_UNKNOWN;
         first = false;
         if (held == KEY_UNKNOWN)
            break;
      }

      memset(known, 0xff, sizeof(known));

      bi_foreach_instr_in_block_safe(block, I) {
         const int s = known_descriptor(I, known, &lo, &hi);

         if (s >= 0 && hi == upper) {
            if (held != lo)
               emit_load(ctx, bi_before_instr(I), reg, lo);

            held = lo;
            I->src[s] = bi_register(reg);
            I->src[s + 1] = bi_register(reg + 1);
         }

         track_constants(I, known);
      }

      end[block->index] = held;
   }

   emit_load(ctx, bi_before_block(bi_start_block(&ctx->blocks)), reg + 1,
             upper);
   remove_dead_loads(ctx);
}

static int
compare_keys(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

/* Most loads first, then in a fixed order */
static int
compare_groups(const void *a, const void *b)
{
   const struct group *x = a, *y = b;
   return x->count != y->count ? (int)y->count - (int)x->count
                               : compare_keys(&x->key, &y->key);
}

static void
share_values(bi_context *ctx, void *mem, uint64_t unused)
{
   struct util_dynarray loads, uses;
   util_dynarray_init(&loads, mem);
   util_dynarray_init(&uses, mem);

   bi_postra_liveness(ctx);

   bi_foreach_block(ctx, block) {
      int known[64];
      memset(known, 0xff, sizeof(known));

#define LOAD(r) util_dynarray_element(&loads, struct load, known[r])
      bi_foreach_instr_in_block(block, I) {
         bi_foreach_src(I, s) {
            const bool plain = is_plain_src(I, s);

            u_foreach_bit64(r, read_mask(I, s)) {
               if (known[r] < 0)
                  continue;

               if (plain) {
                  struct use use = {known[r], I, s};
                  util_dynarray_append(&uses, use);
               } else {
                  LOAD(r)->pinned = true;
               }
            }
         }

         bi_foreach_dest(I, d) {
            u_foreach_bit64(r, write_mask(I, d)) {
               /* The other half stays */
               if (known[r] >= 0 && I->dest[d].swizzle != BI_SWIZZLE_H01)
                  LOAD(r)->pinned = true;
               known[r] = -1;
            }
         }

         const uint64_t key = loaded_key(I);
         if (key != KEY_UNKNOWN) {
            struct load load = {.I = I, .block = block, .key = key};
            known[I->dest[0].value] =
               util_dynarray_num_elements(&loads, struct load);
            util_dynarray_append(&loads, load);
         }
      }

      u_foreach_bit64(r, block->reg_live_out) {
         if (known[r] >= 0)
            LOAD(r)->pinned = true;
      }
#undef LOAD
   }

   /* How often is each value loaded? */
   const unsigned nr_loads = util_dynarray_num_elements(&loads, struct load);
   uint64_t *keys = ralloc_array(mem, uint64_t, nr_loads);
   struct group *groups = ralloc_array(mem, struct group, nr_loads);
   unsigned nr_keys = 0, nr_groups = 0;

   util_dynarray_foreach(&loads, struct load, load) {
      if (!load->pinned)
         keys[nr_keys++] = load->key;
   }

   qsort(keys, nr_keys, sizeof(*keys), compare_keys);

   for (unsigned i = 0, n; i < nr_keys; i += n) {
      for (n = 1; i + n < nr_keys && keys[i + n] == keys[i];)
         n++;
      if (n > 1)
         groups[nr_groups++] = (struct group){keys[i], n};
   }

   if (!nr_groups)
      return;

   qsort(groups, nr_groups, sizeof(*groups), compare_groups);
   bi_calc_dominance(ctx);

   for (unsigned g = 0; g < nr_groups && unused; ++g) {
      /* The last block that comes before all of them */
      bi_block *block = NULL;
      bool here = false;

      util_dynarray_foreach(&loads, struct load, load) {
         if (load->pinned || load->key != groups[g].key)
            continue;

         if (!block)
            block = load->block;
         while (block && !bi_block_dominates(block, load->block))
            block = block->imm_dom;
      }

      if (!block)
         continue;

      util_dynarray_foreach(&loads, struct load, load)
         here |= !load->pinned && load->key == groups[g].key &&
                 load->block == block;

      /* Two branches, and maybe neither of them is taken */
      if (!here && groups[g].count < 3)
         continue;

      const unsigned reg = ffsll(unused) - 1;
      unused &= ~BITFIELD64_BIT(reg);

      util_dynarray_foreach(&uses, struct use, use) {
         const struct load *load =
            util_dynarray_element(&loads, struct load, use->load);

         if (!load->pinned && load->key == groups[g].key)
            use->I->src[use->src].value = reg;
      }

      util_dynarray_foreach(&loads, struct load, load) {
         if (!load->pinned && load->key == groups[g].key)
            bi_remove_instruction(load->I);
      }

      emit_load(ctx, bi_before_block(block), reg, groups[g].key);
   }
}

void
bi_share_constants(bi_context *ctx)
{
   if (ctx->arch != 9 || ctx->stage != MESA_SHADER_FRAGMENT ||
       ctx->inputs->is_blend || bifrost_no_share_constants())
      return;

   /* A blend shader changes registers. Nothing normally follows one. */
   bool blended = false;
   bi_foreach_instr_global(ctx, I) {
      if (blended && I->op != BI_OPCODE_BLEND &&
          (loaded_key(I) != KEY_UNKNOWN || descriptor_src(I) >= 0))
         return;
      blended |= I->op == BI_OPCODE_BLEND;
   }

   uint64_t unused = unused_registers(ctx);
   void *mem = ralloc_context(NULL);

   share_descriptors(ctx, mem, &unused);
   share_values(ctx, mem, unused);

   ralloc_free(mem);
}
