/*
 * Copyright 2026 The FourFectVK authors
 * SPDX-License-Identifier: MIT
 */

#include "compiler/nir/nir_builder.h"
#include "pan_nir.h"

/* A loop whose only exit tests a value that cannot change inside the loop
 * leaves in its first iteration or never:
 *
 *    do {
 *       res = f(res);
 *    } while (i >= bound);     // neither i nor bound is written in here
 *
 * When nothing in the loop has a side effect, the endless case has no result
 * a shader could rely on, so make the exit unconditional.
 *
 * This matters because IDVS shades vertices in aligned groups of 4. The ones
 * past the last vertex read zero for their attributes (the robust result),
 * and a zero bound turned the loop above into a GPU hang although none of the
 * application's vertices loops. No result of those invocations is used.
 */

static bool
is_invariant(nir_def *def, const nir_block *header, const nir_block *after,
             unsigned depth)
{
   nir_instr *instr = nir_def_instr(def);

   /* Blocks are indexed in program order: outside the loop */
   if (instr->block->index < header->index ||
       instr->block->index >= after->index)
      return true;

   if (depth == 0)
      return false;

   switch (instr->type) {
   case nir_instr_type_load_const:
      return true;

   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
         if (!is_invariant(alu->src[i].src.ssa, header, after, depth - 1))
            return false;
      }
      return true;
   }

   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      const nir_intrinsic_info *info = &nir_intrinsic_infos[intr->intrinsic];

      if (!nir_intrinsic_can_reorder(intr) ||
          (info->flags & NIR_INTRINSIC_SUBGROUP))
         return false;

      for (unsigned i = 0; i < info->num_srcs; i++) {
         if (!is_invariant(intr->src[i].ssa, header, after, depth - 1))
            return false;
      }
      return true;
   }

   default:
      return false;
   }
}

/* Counts the breaks that leave this loop (not those of loops nested in it).
 * Returns false if something in the loop is visible outside the invocation or
 * can end it.
 */
static bool
scan_cf_list(struct exec_list *list, bool nested, unsigned *breaks)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         nir_foreach_instr(instr, nir_cf_node_as_block(node)) {
            switch (instr->type) {
            case nir_instr_type_call:
               return false;
            case nir_instr_type_intrinsic: {
               nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
               if (!(nir_intrinsic_infos[op].flags &
                     NIR_INTRINSIC_CAN_ELIMINATE))
                  return false;
               break;
            }
            case nir_instr_type_jump:
               switch (nir_instr_as_jump(instr)->type) {
               case nir_jump_break:
                  *breaks += !nested;
                  break;
               case nir_jump_continue:
                  break;
               default:
                  return false;
               }
               break;
            default:
               break;
            }
         }
         break;

      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         if (!scan_cf_list(&nif->then_list, nested, breaks) ||
             !scan_cf_list(&nif->else_list, nested, breaks))
            return false;
         break;
      }

      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         if (nir_loop_has_continue_construct(loop) ||
             !scan_cf_list(&loop->body, true, breaks))
            return false;
         break;
      }

      default:
         return false;
      }
   }

   return true;
}

static bool
ends_in_break(nir_block *block)
{
   nir_instr *last = nir_block_last_instr(block);
   return last && last->type == nir_instr_type_jump &&
          nir_instr_as_jump(last)->type == nir_jump_break;
}

static bool
opt_loop(nir_builder *b, nir_loop *loop)
{
   unsigned breaks = 0;

   if (nir_loop_has_continue_construct(loop) ||
       !scan_cf_list(&loop->body, false, &breaks) || breaks != 1)
      return false;

   const nir_block *header = nir_loop_first_block(loop);
   const nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));

   foreach_list_typed(nir_cf_node, node, node, &loop->body) {
      if (node->type != nir_cf_node_if)
         continue;

      nir_if *nif = nir_cf_node_as_if(node);
      bool on_true = ends_in_break(nir_if_last_then_block(nif));

      if (!on_true && !ends_in_break(nir_if_last_else_block(nif)))
         continue;

      /* The break must be reached whenever its side of the if is taken */
      if (nir_if_first_then_block(nif) != nir_if_last_then_block(nif) ||
          nir_if_first_else_block(nif) != nir_if_last_else_block(nif))
         return false;

      if (nir_src_is_const(nif->condition) ||
          !is_invariant(nif->condition.ssa, header, after, 8))
         return false;

      b->cursor = nir_before_cf_node(&nif->cf_node);
      nir_src_rewrite(&nif->condition,
                      nir_imm_boolN_t(b, on_true, nir_src_bit_size(nif->condition)));
      return true;
   }

   return false;
}

static bool
opt_cf_list(nir_builder *b, struct exec_list *list)
{
   bool progress = false;

   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= opt_cf_list(b, &nif->then_list);
         progress |= opt_cf_list(b, &nif->else_list);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         progress |= opt_cf_list(b, &loop->body);
         progress |= opt_loop(b, loop);
      }
   }

   return progress;
}

bool
pan_nir_opt_invariant_loop_exit(nir_shader *shader)
{
   bool progress = false;

   nir_foreach_function_impl(impl, shader) {
      nir_metadata_require(impl, nir_metadata_block_index);

      nir_builder b = nir_builder_create(impl);
      bool impl_progress = opt_cf_list(&b, &impl->body);
      progress |= nir_progress(impl_progress, impl,
                               nir_metadata_control_flow);
   }

   return progress;
}
