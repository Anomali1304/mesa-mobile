/*
 * Copyright (C) 2022 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

/* Bottom-up local scheduler to reduce register pressure */

#include "util/dag.h"
#include "bi_debug.h"
#include "compiler.h"

/* How to choose between ready instructions with the same pressure effect */
enum sched_tie {
   SCHED_TIE_FIRST,  /* whatever the ready list holds first */
   SCHED_TIE_LATEST, /* closest to the original order */
   SCHED_TIE_RECENT, /* depth first: the most recently readied */
};

/*
 * Orders to try for a block. Greedy choices are often poor for long blocks:
 * they start many chains at once. A window only considers instructions that
 * were within that many places of the bottom-most ready one, which keeps the
 * chains of the original order together.
 */
static const struct sched_policy {
   enum sched_tie tie;
   unsigned window;
} sched_policies[] = {
   {SCHED_TIE_FIRST, UINT32_MAX},
   {SCHED_TIE_LATEST, UINT32_MAX},
   {SCHED_TIE_RECENT, UINT32_MAX},
   {SCHED_TIE_LATEST, 256},
   {SCHED_TIE_LATEST, 96},
   {SCHED_TIE_LATEST, 32},
   {SCHED_TIE_LATEST, 12},
   {SCHED_TIE_RECENT, 256},
   {SCHED_TIE_RECENT, 96},
   {SCHED_TIE_RECENT, 32},
};


/* Pressure that still gets all the threads. Of the 32 registers, coverage and
 * sample ID keep theirs (v9), and vectors have to be placed around them. */
#define FULL_THREADS_REGS(ctx)                                                 \
   ((ctx)->arch == 9 && !bifrost_no_pack_halves()                      \
       ? BI_MAX_REGS / 2 - 3                                                   \
       : BI_MAX_REGS / 2)

/* How many registers too many bi_pack_halves() is expected to make up for */
#define PACK_REACH 6

/* How many registers another policy is expected to save over the first */
#define SEARCH_REACH 8

struct sched_ctx {
   /* Dependency graph */
   struct dag *dag;

   /* Live set */
   BITSET_WORD *live;

   /* Whether a latency tie-break changed the otherwise pressure-only order. */
   bool latency_tiebreak_used;

   /* Register count of each SSA value */
   uint8_t *widths;

   /* Tie-break between equal-pressure instructions, and the ready clock */
   struct sched_policy policy;
   unsigned clock;
};

struct sched_node {
   struct dag_node dag;

   /* Instruction this node represents */
   bi_instr *instr;

   /* Position in the original order, and when the node became ready */
   unsigned ip, ready;
};

static void
add_dep(struct sched_node *a, struct sched_node *b)
{
   if (a && b)
      dag_add_edge(&a->dag, &b->dag, 0);
}

static struct dag *
create_dag(bi_context *ctx, bi_block *block, void *memctx)
{
   struct dag *dag = dag_create(memctx);

   struct sched_node **last_write =
      calloc(ctx->ssa_alloc, sizeof(struct sched_node *));
   struct sched_node *coverage = NULL;
   struct sched_node *preload = NULL;

   /* Last memory load, to serialize stores against */
   struct sched_node *memory_load = NULL;

   /* Last memory store, to serialize loads and stores against */
   struct sched_node *memory_store = NULL;

   unsigned ip = 0;

   bi_foreach_instr_in_block(block, I) {
      /* Leave branches at the end */
      if (I->op == BI_OPCODE_JUMP || bi_get_opcode_props(I)->branch)
         break;

      assert(I->branch_target == NULL);

      struct sched_node *node = rzalloc(memctx, struct sched_node);
      node->instr = I;
      node->ip = ip++;
      dag_init_node(dag, &node->dag);

      /* Reads depend on writes, no other hazards in SSA */
      bi_foreach_ssa_src(I, s)
         add_dep(node, last_write[I->src[s].value]);

      bi_foreach_dest(I, d)
         last_write[I->dest[d].value] = node;

      add_dep(node, preload);

      switch (bi_get_opcode_props(I)->message) {
      case BIFROST_MESSAGE_LOAD:
         /* Regular memory loads needs to be serialized against
          * other memory access. However, UBO memory is read-only
          * so it can be moved around freely.
          */
         if (I->seg != BI_SEG_UBO) {
            add_dep(node, memory_store);
            /* Chain loads together so a store cannot be scheduled
             * between two loads to the same address. Without alias
             * analysis we conservatively serialize all loads.
             */
            add_dep(node, memory_load);
            memory_load = node;
         }

         break;

      case BIFROST_MESSAGE_ATTRIBUTE:
         /* Regular attribute loads can be reordered, but
          * writeable attributes can't be. Our one use of
          * writeable attributes are images.
          */
         if ((I->op == BI_OPCODE_LD_TEX) || (I->op == BI_OPCODE_LD_TEX_IMM) ||
             (I->op == BI_OPCODE_LD_ATTR_TEX)) {
            add_dep(node, memory_store);
            add_dep(node, memory_load);
            memory_load = node;
         }

         break;

      case BIFROST_MESSAGE_STORE:
         assert(I->seg != BI_SEG_UBO);
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_store = node;
         break;

      case BIFROST_MESSAGE_ATOMIC:
      case BIFROST_MESSAGE_BARRIER:
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_load = node;
         memory_store = node;
         break;

      case BIFROST_MESSAGE_BLEND:
      case BIFROST_MESSAGE_Z_STENCIL:
      case BIFROST_MESSAGE_TILE:
         add_dep(node, coverage);
         coverage = node;
         break;

      case BIFROST_MESSAGE_ATEST:
         /* ATEST signals the end of shader side effects */
         add_dep(node, memory_store);
         memory_store = node;

         /* ATEST also updates coverage */
         add_dep(node, coverage);
         coverage = node;
         break;
      default:
         break;
      }

      if (I->op == BI_OPCODE_DISCARD_F32) {
         /* Serialize against ATEST */
         add_dep(node, coverage);
         coverage = node;
      }
      if (I->op == BI_OPCODE_DISCARD_F32 ||
          bi_is_scheduling_barrier(I)) {
         /* Serialize against memory operations and barriers.
          *
          * TODO: This is *not* quite sufficient in the case of a scheduling
          * barrier. We need to serialize against *all* operations with
          * side-effects in that case.
          */
         add_dep(node, memory_load);
         add_dep(node, memory_store);
         memory_load = node;
         memory_store = node;
      }
      if ((I->op == BI_OPCODE_PHI) ||
          (I->op == BI_OPCODE_MOV_I32 &&
           I->src[0].type == BI_INDEX_REGISTER)) {
         preload = node;
      }
   }

   free(last_write);

   return dag;
}

/*
 * Calculate the change in register pressure from scheduling a given
 * instruction. Equivalently, calculate the difference in the number of live
 * registers before and after the instruction, given the live set after the
 * instruction. This calculation follows immediately from the dataflow
 * definition of liveness:
 *
 *      live_in = (live_out - KILL) + GEN
 */
static signed
calculate_pressure_delta(bi_instr *I, BITSET_WORD *live,
                         const uint8_t *widths)
{
   signed delta = 0;

   /* Destinations must be unique */
   bi_foreach_dest(I, d) {
      if (BITSET_TEST(live, I->dest[d].value))
         delta -= widths[I->dest[d].value];
   }

   bi_foreach_ssa_src(I, src) {
      /* Filter duplicates */
      bool dupe = false;

      for (unsigned i = 0; i < src; ++i) {
         if (bi_is_equiv(I->src[i], I->src[src])) {
            dupe = true;
            break;
         }
      }

      if (!dupe && !BITSET_TEST(live, I->src[src].value))
         delta += widths[I->src[src].value];
   }

   return delta;
}

/*
 * Registers needed while I executes on top of what is live after it: dead
 * destinations, and the rounding of destinations to powers of two that
 * bi_calc_register_demand accounts for.
 */
static signed
calculate_dest_overhead(bi_instr *I, BITSET_WORD *live, const uint8_t *widths)
{
   signed extra = 0;

   bi_foreach_ssa_dest(I, d) {
      unsigned width = widths[I->dest[d].value];

      extra += util_next_power_of_two(width);
      if (BITSET_TEST(live, I->dest[d].value))
         extra -= width;
   }

   return extra;
}

/* Input messages have enough latency that placing independent ALU between the
 * message and its consumer is generally preferable.  This scheduler works
 * bottom-up, so de-prioritizing an input message among equal-pressure ready
 * instructions moves it earlier in the final forward instruction stream.
 *
 * Keep stores, atomics, barriers and framebuffer messages out of this class:
 * they don't produce a value whose latency can be hidden, and moving them
 * earlier only lengthens side-effect lifetimes.
 */
static bool
is_latency_hiding_message(const bi_instr *I)
{
   switch (bi_get_opcode_props(I)->message) {
   case BIFROST_MESSAGE_VARYING:
   case BIFROST_MESSAGE_ATTRIBUTE:
   case BIFROST_MESSAGE_TEX:
   case BIFROST_MESSAGE_VARTEX:
   case BIFROST_MESSAGE_LOAD:
   case BIFROST_MESSAGE_64BIT:
      return true;
   default:
      return false;
   }
}

/*
 * Choose the next instruction, bottom-up. For now we use a simple greedy
 * heuristic: choose the instruction that has the best effect on liveness.
 */
static bool
tie_break(struct sched_ctx *s, const struct sched_node *a,
          const struct sched_node *b)
{
   switch (s->policy.tie) {
   case SCHED_TIE_LATEST:
      return a->ip > b->ip;
   case SCHED_TIE_RECENT:
      return a->ready != b->ready ? a->ready > b->ready : a->ip > b->ip;
   default:
      return false;
   }
}

static struct sched_node *
choose_instr(struct sched_ctx *s, signed pressure, signed pressure_limit,
             bool valhall)
{
   int32_t min_delta = INT32_MAX;
   int32_t min_non_message_delta = INT32_MAX;
   struct sched_node *best = NULL;
   struct sched_node *best_non_message = NULL;

   s->clock++;

   unsigned last = 0;
   if (s->policy.window != UINT32_MAX) {
      list_for_each_entry(struct sched_node, n, &s->dag->heads, dag.link)
         last = MAX2(last, n->ip);
   }

   list_for_each_entry(struct sched_node, n, &s->dag->heads, dag.link) {
      if (!n->ready)
         n->ready = s->clock;

      if (last > s->policy.window && n->ip < last - s->policy.window)
         continue;

      int32_t delta = calculate_pressure_delta(n->instr, s->live, s->widths);
      bool message = is_latency_hiding_message(n->instr);

      if (!message &&
          (delta < min_non_message_delta ||
           (delta == min_non_message_delta && best_non_message &&
            tie_break(s, n, best_non_message)))) {
         best_non_message = n;
         min_non_message_delta = delta;
      }

      if (delta < min_delta ||
          (delta == min_delta && best &&
           is_latency_hiding_message(best->instr) &&
           !message)) {
         if (delta == min_delta && best)
            s->latency_tiebreak_used = true;

         best = n;
         min_delta = delta;
      } else if (delta == min_delta && best &&
                 message == is_latency_hiding_message(best->instr) &&
                 tie_break(s, n, best)) {
         best = n;
      }
   }

   /* Register pressure only affects occupancy when it crosses the block's
    * existing high-water mark.  If the pressure-greedy choice would issue an
    * input message late, use otherwise idle pressure headroom to schedule
    * independent work first.  In the resulting forward schedule the message
    * is hoisted and its consumer chain is pushed away, hiding latency without
    * reducing occupancy.
    *
    * Keep this Valhall-only. Bifrost has a separate clause scheduler with its
    * own message placement constraints after register allocation.
    */
   if (valhall && best && is_latency_hiding_message(best->instr) &&
       best_non_message &&
       pressure + min_non_message_delta <= pressure_limit) {
      best = best_non_message;
      s->latency_tiebreak_used = true;
   }

   return best;
}

/*
 * Schedule a block into `schedule`, hoisting messages while the pressure stays
 * within `limit`. Returns the maximum pressure of the new order.
 */
static signed
schedule_order(bi_context *ctx, bi_block *block, struct sched_ctx *s,
               void *memctx, const struct sched_policy *policy,
               signed limit, bool hoist,
               signed live_out, struct sched_node **schedule)
{
   s->dag = create_dag(ctx, block, memctx);
   s->policy = *policy;
   s->clock = 0;
   s->latency_tiebreak_used = false;

   memcpy(s->live, block->ssa_live_out, BITSET_BYTES(ctx->ssa_alloc));

   signed pressure = live_out, max_pressure = live_out;
   unsigned nr_ins = 0;

   while (!list_is_empty(&s->dag->heads)) {
      struct sched_node *node = choose_instr(s, pressure, limit, hoist);
      max_pressure = MAX2(
         max_pressure,
         pressure + calculate_dest_overhead(node->instr, s->live, s->widths));
      pressure += calculate_pressure_delta(node->instr, s->live, s->widths);
      max_pressure = MAX2(pressure, max_pressure);
      dag_prune_head(s->dag, &node->dag);

      schedule[nr_ins++] = node;
      bi_liveness_ins_update_ssa(s->live, node->instr);
   }

   return max_pressure;
}

static void
pressure_schedule_block(bi_context *ctx, bi_block *block, struct sched_ctx *s,
                        void *memctx)
{
   /* Registers live out of the block are live at the bottom, where the
    * bottom-up walk starts, so count them in to get absolute pressure.
    */
   signed live_out = 0;
   unsigned v;
   BITSET_FOREACH_SET(v, block->ssa_live_out, ctx->ssa_alloc)
      live_out += s->widths[v];

   signed pressure = live_out;
   signed orig_max_pressure = live_out;
   unsigned nr_ins = 0;

   memcpy(s->live, block->ssa_live_out, BITSET_BYTES(ctx->ssa_alloc));

   bi_foreach_instr_in_block_rev(block, I) {
      orig_max_pressure =
         MAX2(orig_max_pressure,
              pressure + calculate_dest_overhead(I, s->live, s->widths));
      pressure += calculate_pressure_delta(I, s->live, s->widths);
      orig_max_pressure = MAX2(pressure, orig_max_pressure);
      bi_liveness_ins_update_ssa(s->live, I);
      nr_ins++;
   }

   if (!nr_ins)
      return;

   struct sched_node **schedule = calloc(nr_ins, sizeof(struct sched_node *));
   bool valhall = ctx->arch >= 9;
   bool use;

   if (!valhall) {
      /* Bifrost still has a later clause scheduler, so only take an order that
       * strictly reduces pressure.
       */
      use = schedule_order(ctx, block, s, memctx, &sched_policies[0], 0, false,
                           live_out, schedule) < orig_max_pressure;
   } else {
      /* Hoisting messages uses up whatever headroom it is given, so the
       * original order's pressure is a bad limit when that order is over
       * budget: the pressure-greedy choice could have fit the block in the
       * register file, and the hoisting fills it back up until it spills (or
       * past 32 registers, which halves the thread count). Find out what the
       * block needs first, then only hand out the headroom up to the next
       * threshold the hardware cares about. A block that starts out under the
       * lowest threshold can use all of its own pressure.
       */
      const struct sched_policy *policy = &sched_policies[0];
      signed min_pressure = INT32_MAX, first_pressure = INT32_MAX;
      const signed full = FULL_THREADS_REGS(ctx);
      bool search = orig_max_pressure > full;

      for (unsigned p = 0; search && p < ARRAY_SIZE(sched_policies); ++p) {
         signed pressure =
            schedule_order(ctx, block, s, memctx, &sched_policies[p], 0, false,
                           live_out, schedule);

         if (pressure < min_pressure) {
            min_pressure = pressure;
            policy = &sched_policies[p];
         }

         if (p == 0)
            first_pressure = pressure;

         /* Below this nothing more is to be had: twice the threads */
         if (min_pressure <= full)
            break;

         /* And from up here the other policies do not get that far */
         if (first_pressure > full + PACK_REACH + SEARCH_REACH &&
             first_pressure <= BI_MAX_REGS)
            break;
      }

      /* Neither the thread count nor spilling changes: take the first order */
      if (search && min_pressure > full + PACK_REACH &&
          first_pressure <= BI_MAX_REGS) {
         min_pressure = first_pressure;
         policy = &sched_policies[0];
      }

      /* If nothing beats the original order, only hide latency */
      if (min_pressure >= orig_max_pressure)
         policy = &sched_policies[0];

      signed limit = orig_max_pressure;
      if (min_pressure < orig_max_pressure) {
         signed budget =
            min_pressure <= full ? full : BI_MAX_REGS;

         limit = MIN2(limit, MAX2(budget, min_pressure));
      }

      /* bi_pack_halves() can win the last registers for all the threads, if
       * they do not go to messages issued early. */
      const bool in_reach =
         ctx->arch == 9 && search && min_pressure > full &&
         min_pressure <= full + PACK_REACH &&
         min_pressure <= orig_max_pressure && !bifrost_no_pack_halves();

      signed max_pressure = schedule_order(ctx, block, s, memctx, policy, limit,
                                           true, live_out, schedule);

      use = max_pressure < orig_max_pressure ||
            (max_pressure == orig_max_pressure && s->latency_tiebreak_used);

      if (bifrost_debug & BIFROST_DBG_VERBOSE)
         fprintf(stderr, "\nblock%u: lowest %d, limit %d, with messages early %d\n",
                 block->index, min_pressure, limit, max_pressure);

      if (in_reach) {
         schedule_order(ctx, block, s, memctx, policy, 0, false, live_out,
                        schedule);
         use = true;
      } else if (max_pressure > limit) {
         /* The greedy choices after a hoist can still end up above the limit */
         use = schedule_order(ctx, block, s, memctx, policy, 0, false, live_out,
                              schedule) < orig_max_pressure;
      }
   }

   if ((bifrost_debug & BIFROST_DBG_VERBOSE) && nr_ins > 20)
      fprintf(stderr, "\nscheduled block%u: %u instructions, pressure was %d%s\n",
              block->index, nr_ins, orig_max_pressure, use ? "" : ", kept");

   /* Apply the schedule */
   for (unsigned i = 0; use && i < nr_ins && schedule[i]; ++i) {
      bi_remove_instruction(schedule[i]->instr);
      list_add(&schedule[i]->instr->link, &block->instructions);
   }

   free(schedule);
}

/* Interpolates at the center and leaves the position for others */
static bool
stores_center(const bi_instr *I)
{
   return bi_get_opcode_props(I)->message == BIFROST_MESSAGE_VARYING &&
          I->source_format != BI_SOURCE_FORMAT_FLAT16 &&
          I->source_format != BI_SOURCE_FORMAT_FLAT32 &&
          I->update == BI_UPDATE_STORE && I->sample == BI_SAMPLE_CENTER;
}

/*
 * A fused fetch takes the position that a varying load has left, see
 * bi_opt_var_position_chain(). The other way around does not work: a varying
 * load behind the fetch computes the position again, and waits until the
 * texture is there because both write the same hidden register. So put the first
 * load in front of the first fetch, unless that takes more registers.
 */
static void
position_before_fetch(bi_context *ctx, bi_block *block, struct sched_ctx *s)
{
   bi_instr *fetch = NULL, *load = NULL;

   bi_foreach_instr_in_block(block, I) {
      if (I->op == BI_OPCODE_VAR_TEX_BUF_SINGLE) {
         if (!fetch)
            fetch = I;
      } else if (bi_get_opcode_props(I)->message == BIFROST_MESSAGE_VARYING) {
         load = I;
         break;
      }
   }

   if (!fetch || !load || !stores_center(load))
      return;

   bi_foreach_src(load, i) {
      if (load->src[i].type != BI_INDEX_FAU)
         return;
   }

   signed pressure = 0, highest = 0, between = 0;
   bool inside = false;
   unsigned v;

   BITSET_FOREACH_SET(v, block->ssa_live_out, ctx->ssa_alloc)
      pressure += s->widths[v];

   memcpy(s->live, block->ssa_live_out, BITSET_BYTES(ctx->ssa_alloc));

   bi_foreach_instr_in_block_rev(block, I) {
      if (I->op == BI_OPCODE_PHI)
         break;

      signed here = pressure + calculate_dest_overhead(I, s->live, s->widths);
      pressure += calculate_pressure_delta(I, s->live, s->widths);
      here = MAX2(here, pressure);
      highest = MAX2(highest, here);

      if (inside)
         between = MAX2(between, here);

      if (I == load)
         inside = true;
      else if (I == fetch)
         inside = false;

      bi_liveness_ins_update_ssa(s->live, I);
   }

   const signed width = util_next_power_of_two(s->widths[load->dest[0].value]);

   if (between + width > MAX2(highest, FULL_THREADS_REGS(ctx)))
      return;

   bi_remove_instruction(load);
   list_addtail(&load->link, &fetch->link);
}

void
bi_pressure_schedule(bi_context *ctx)
{
   bi_compute_liveness_ssa(ctx);
   void *memctx = ralloc_context(ctx);
   BITSET_WORD *live =
      ralloc_array(memctx, BITSET_WORD, BITSET_WORDS(ctx->ssa_alloc));

   uint8_t *widths = rzalloc_array(memctx, uint8_t, ctx->ssa_alloc);
   bi_foreach_instr_global(ctx, I) {
      bi_foreach_ssa_dest(I, d) {
         widths[I->dest[d].value] =
            I->op == BI_OPCODE_PHI ? 1 : bi_count_write_registers(I, d);
      }
   }

   bi_foreach_block(ctx, block) {
      struct sched_ctx sctx = {.live = live, .widths = widths};

      pressure_schedule_block(ctx, block, &sctx, memctx);

      if (ctx->arch == 9 && !bifrost_no_position_first())
         position_before_fetch(ctx, block, &sctx);
   }

   ralloc_free(memctx);
}
