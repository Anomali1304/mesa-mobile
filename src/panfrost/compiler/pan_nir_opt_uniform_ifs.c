/*
 * Copyright 2026 The FourFectVK authors
 * SPDX-License-Identifier: MIT
 */

#include "compiler/nir/nir_builder.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "pan_nir.h"

/* nir_opt_peephole_select() with a second limit for conditions that are the
 * same for the whole draw.
 *
 * Computing both sides of an if and selecting is good when neighbouring
 * invocations take different sides, both are run then anyway. With a condition
 * made of uniforms that never happens: a branch costs one instruction and skips
 * the other side for all of them. Shaders that switch their features with
 * uniforms (Unity) computed all features for every fragment.
 */

struct uniform_state {
   /* Values left to look at, so that a large expression ends the search */
   unsigned budget;
};

static bool
is_uniform(struct uniform_state *state, nir_def *def)
{
   if (!state->budget)
      return false;
   state->budget--;

   nir_instr *instr = nir_def_instr(def);

   switch (instr->type) {
   case nir_instr_type_load_const:
      return true;

   case nir_instr_type_alu: {
      nir_alu_instr *alu = nir_instr_as_alu(instr);

      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
         if (!is_uniform(state, alu->src[i].src.ssa))
            return false;
      }
      return true;
   }

   case nir_instr_type_deref: {
      nir_deref_instr *deref = nir_instr_as_deref(instr);

      if (!nir_deref_mode_must_be(deref, nir_var_mem_ubo |
                                            nir_var_mem_push_const |
                                            nir_var_uniform))
         return false;

      switch (deref->deref_type) {
      case nir_deref_type_var:
         return true;
      case nir_deref_type_struct:
         return is_uniform(state, deref->parent.ssa);
      case nir_deref_type_array:
         return is_uniform(state, deref->parent.ssa) &&
                is_uniform(state, deref->arr.index.ssa);
      case nir_deref_type_cast:
         return is_uniform(state, deref->parent.ssa);
      default:
         return false;
      }
   }

   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

      switch (intr->intrinsic) {
      case nir_intrinsic_load_deref:
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_load_ubo_vec4:
      case nir_intrinsic_load_uniform:
      case nir_intrinsic_load_push_constant:
      case nir_intrinsic_load_preamble:
      case nir_intrinsic_vulkan_resource_index:
      case nir_intrinsic_vulkan_resource_reindex:
      case nir_intrinsic_load_vulkan_descriptor:
         break;
      default:
         return false;
      }

      for (unsigned i = 0; i < nir_intrinsic_infos[intr->intrinsic].num_srcs;
           i++) {
         if (!is_uniform(state, intr->src[i].ssa))
            return false;
      }
      return true;
   }

   default:
      return false;
   }
}

/* What the other side costs, in scalar instructions */
static unsigned
cf_list_cost(struct exec_list *list)
{
   unsigned cost = 0;

   nir_foreach_block_in_cf_node(block, exec_node_data(nir_cf_node,
                                                      exec_list_get_head(list),
                                                      node)) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_alu) {
            nir_alu_instr *alu = nir_instr_as_alu(instr);

            if (!nir_op_is_vec_or_mov(alu->op))
               cost += alu->def.num_components;
         } else if (instr->type == nir_instr_type_intrinsic) {
            cost++;
         }
      }
   }

   return cost;
}

bool
pan_nir_opt_flatten_ifs(nir_shader *shader,
                        const nir_opt_peephole_select_options *options,
                        unsigned uniform_limit)
{
   struct util_dynarray kept;
   util_dynarray_init(&kept, NULL);

   nir_foreach_function_impl(impl, shader) {
      nir_foreach_block(block, impl) {
         nir_if *nif = nir_block_get_following_if(block);

         /* What the application asks for stays */
         if (!nif || nif->control != nir_selection_control_none ||
             !exec_list_is_singular(&nif->then_list) ||
             !exec_list_is_singular(&nif->else_list))
            continue;

         struct uniform_state state = {.budget = 32};
         if (cf_list_cost(&nif->then_list) + cf_list_cost(&nif->else_list) >
                uniform_limit &&
             is_uniform(&state, nif->condition.ssa)) {
            nif->control = nir_selection_control_dont_flatten;
            util_dynarray_append(&kept, nif);
         }
      }
   }

   const bool progress = nir_opt_peephole_select(shader, options);

   /* The next round of optimizations may leave less in them */
   util_dynarray_foreach(&kept, nir_if *, nif)
      (*nif)->control = nir_selection_control_none;
   util_dynarray_fini(&kept);

   return progress;
}

/* Move work into the side of a uniform if that needs it.
 *
 * Shaders compute the value of a feature first and then ask whether the feature
 * is on, with an if around the last step or with a select. When the condition
 * is the same for the whole draw, everything that only one side needs can go
 * behind the branch, texture fetches with implicit derivatives too as long as
 * there is no other control flow around it: either all invocations of a quad
 * get there or none.
 */

enum side {
   SIDE_BOTH = 0,
   SIDE_THEN = 1,
   SIDE_ELSE = 2,
};

static unsigned
instr_cost(const nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu: {
      const nir_alu_instr *alu = nir_instr_as_alu((nir_instr *)instr);
      return nir_op_is_vec_or_mov(alu->op) ? 0 : alu->def.num_components;
   }
   case nir_instr_type_tex:
      return 8;
   case nir_instr_type_intrinsic:
      return 1;
   default:
      return 0;
   }
}

static bool
can_move(nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu:
   case nir_instr_type_deref:
      return true;

   case nir_instr_type_tex:
      return !nir_instr_as_tex(instr)->is_sparse;

   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

      switch (intr->intrinsic) {
      case nir_intrinsic_load_deref:
         return nir_deref_mode_must_be(
            nir_src_as_deref(intr->src[0]),
            nir_var_mem_ubo | nir_var_mem_push_const | nir_var_uniform |
               nir_var_shader_in);
      case nir_intrinsic_ddx:
      case nir_intrinsic_ddx_fine:
      case nir_intrinsic_ddx_coarse:
      case nir_intrinsic_ddy:
      case nir_intrinsic_ddy_fine:
      case nir_intrinsic_ddy_coarse:
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_load_push_constant:
      case nir_intrinsic_load_input:
      case nir_intrinsic_load_interpolated_input:
      case nir_intrinsic_vulkan_resource_index:
      case nir_intrinsic_vulkan_resource_reindex:
      case nir_intrinsic_load_vulkan_descriptor:
         return true;
      default:
         return false;
      }
   }

   default:
      return false;
   }
}

/* Needs the other invocations of the quad */
static bool
is_quad_op(nir_instr *instr)
{
   if (instr->type == nir_instr_type_tex) {
      const nir_tex_instr *tex = nir_instr_as_tex(instr);
      return tex->op == nir_texop_lod || nir_tex_instr_has_implicit_derivative(tex);
   }

   if (instr->type != nir_instr_type_intrinsic)
      return false;

   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      return true;
   default:
      return false;
   }
}

/* Whole quads get from the start of the shader to the block: there is nothing
 * but uniform ifs around it. Discarded invocations go on as helpers. */
static bool
has_whole_quads(const nir_block *block)
{
   for (const nir_cf_node *node = block->cf_node.parent;
        node->type != nir_cf_node_function; node = node->parent) {
      struct uniform_state state = {.budget = 32};

      if (node->type != nir_cf_node_if ||
          !is_uniform(&state,
                      nir_cf_node_as_if((nir_cf_node *)node)->condition.ssa))
         return false;
   }
   return true;
}

/* A set of selects on the same condition in one block */
struct selects {
   nir_def *cond;
   struct util_dynarray alus; /* nir_alu_instr * */
};

static bool
in_selects(const struct selects *sel, const nir_instr *instr)
{
   util_dynarray_foreach(&sel->alus, nir_alu_instr *, alu) {
      if (&(*alu)->instr == instr)
         return true;
   }
   return false;
}

/* The side a use belongs to: of the if, or of the selects. Instructions that
 * will be moved have their side in pass_flags, all others 0. */
static enum side
use_side(nir_src *use, nir_if *nif, const struct selects *sel)
{
   if (nir_src_is_if(use))
      return SIDE_BOTH;

   nir_instr *user = nir_src_use_instr(use);

   if (user->pass_flags)
      return user->pass_flags;

   if (sel) {
      if (!in_selects(sel, user))
         return SIDE_BOTH;

      nir_alu_instr *alu = nir_instr_as_alu(user);
      return use == &alu->src[1].src   ? SIDE_THEN
             : use == &alu->src[2].src ? SIDE_ELSE
                                       : SIDE_BOTH;
   }

   const nir_block *at = user->type == nir_instr_type_phi
                            ? list_entry(use, nir_phi_src, src)->pred
                            : user->block;

   if (at->index >= nir_if_first_then_block(nif)->index &&
       at->index <= nir_if_last_then_block(nif)->index)
      return SIDE_THEN;
   if (at->index >= nir_if_first_else_block(nif)->index &&
       at->index <= nir_if_last_else_block(nif)->index)
      return SIDE_ELSE;

   return SIDE_BOTH;
}

static const nir_loop *
innermost_loop(const nir_block *block)
{
   for (const nir_cf_node *node = block->cf_node.parent; node;
        node = node->parent) {
      if (node->type == nir_cf_node_loop)
         return nir_cf_node_as_loop((nir_cf_node *)node);
   }
   return NULL;
}

struct sides {
   nir_if *nif;               /* of this if, or ... */
   const struct selects *sel; /* ... of these selects */
   const nir_loop *loop;
   bool whole_quads;
   unsigned cost;
   struct util_dynarray todo;  /* nir_instr *, to look at */
   struct util_dynarray moved; /* nir_instr *, with their side in pass_flags */
};

static bool
queue_src(nir_src *src, void *data)
{
   struct sides *sides = data;
   util_dynarray_append(&sides->todo, nir_def_instr(src->ssa));
   return true;
}

static void
check_side(struct sides *s, nir_instr *instr)
{
   if (instr->pass_flags || !can_move(instr) ||
       (s->sel && in_selects(s->sel, instr)) ||
       (!s->whole_quads && is_quad_op(instr)) ||
       innermost_loop(instr->block) != s->loop)
      return;

   /* Inside the if already */
   if (s->nif && instr->block->index >= nir_if_first_then_block(s->nif)->index)
      return;

   /* When another user goes to a side, this one is looked at again. */
   enum side side = SIDE_BOTH;
   nir_foreach_use_including_if(use, nir_instr_def(instr)) {
      enum side u = use_side(use, s->nif, s->sel);
      if (u == SIDE_BOTH || (side != SIDE_BOTH && u != side))
         return;
      side = u;
   }

   if (side != SIDE_BOTH) {
      instr->pass_flags = side;
      s->cost += instr_cost(instr);
      util_dynarray_append(&s->moved, instr);
      nir_foreach_src(instr, queue_src, s);
   }
}

/* Find what only one side needs, starting at the users. Everything found
 * dominates them. The caller clears pass_flags of s->moved. */
static void
find_sides(struct sides *s, nir_if *nif, const struct selects *sel)
{
   s->nif = nif;
   s->sel = sel;
   s->cost = 0;
   util_dynarray_clear(&s->todo);
   util_dynarray_clear(&s->moved);

   const nir_block *target;
   if (nif) {
      target = nir_if_first_then_block(nif);

      nir_foreach_block_in_cf_node(block, &nif->cf_node) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_phi)
               nir_foreach_src(instr, queue_src, s);
         }
      }
      nir_foreach_phi(phi, nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node)))
         nir_foreach_src(&phi->instr, queue_src, s);
   } else {
      target = (*util_dynarray_element(&sel->alus, nir_alu_instr *, 0))->instr.block;
      util_dynarray_foreach(&sel->alus, nir_alu_instr *, alu) {
         queue_src(&(*alu)->src[1].src, s);
         queue_src(&(*alu)->src[2].src, s);
      }
   }
   s->loop = innermost_loop(target);
   s->whole_quads = has_whole_quads(target);

   while (util_dynarray_num_elements(&s->todo, nir_instr *))
      check_side(s, util_dynarray_pop(&s->todo, nir_instr *));
}

static void
clear_sides(struct sides *s)
{
   util_dynarray_foreach(&s->moved, nir_instr *, instr)
      (*instr)->pass_flags = 0;
}

static int
later_first(const void *a, const void *b)
{
   const nir_instr *x = *(nir_instr *const *)a, *y = *(nir_instr *const *)b;
   return x->index < y->index ? 1 : -1;
}

static bool
sink_into_if(nir_function_impl *impl, nir_if *nif, struct sides *s)
{
   find_sides(s, nif, NULL);

   const unsigned n = util_dynarray_num_elements(&s->moved, nir_instr *);
   if (s->cost) {
      nir_block *dst[] = {
         [SIDE_THEN] = nir_if_first_then_block(nif),
         [SIDE_ELSE] = nir_if_first_else_block(nif),
      };

      nir_index_instrs(impl);
      qsort(s->moved.data, n, sizeof(nir_instr *), later_first);
      util_dynarray_foreach(&s->moved, nir_instr *, instr)
         nir_instr_move(nir_before_block(dst[(*instr)->pass_flags]), *instr);
   }
   clear_sides(s);

   return s->cost != 0;
}

static bool
is_uniform_select(nir_instr *instr)
{
   if (instr->type != nir_instr_type_alu)
      return false;

   nir_alu_instr *alu = nir_instr_as_alu(instr);
   if (alu->op != nir_op_bcsel)
      return false;

   /* One condition for all components */
   for (unsigned i = 1; i < alu->def.num_components; i++) {
      if (alu->src[0].swizzle[i] != alu->src[0].swizzle[0])
         return false;
   }

   struct uniform_state state = {.budget = 32};
   return is_uniform(&state, alu->src[0].src.ssa);
}

static bool
uses_selects(nir_instr *instr, const struct selects *sel)
{
   util_dynarray_foreach(&sel->alus, nir_alu_instr *, alu) {
      nir_foreach_use(use, &(*alu)->def) {
         if (nir_src_use_instr(use) == instr)
            return true;
      }
   }
   return false;
}

/* Returns the if, or NULL when nothing in the block is worth one. */
static nir_if *
select_to_if(nir_builder *b, nir_block *block, unsigned min_cost,
             struct sides *s)
{
   nir_foreach_instr(first, block) {
      if (!is_uniform_select(first))
         continue;

      nir_alu_instr *lead = nir_instr_as_alu(first);
      struct selects sel = {.cond = lead->src[0].src.ssa};
      util_dynarray_init(&sel.alus, NULL);
      util_dynarray_append(&sel.alus, lead);

      /* All with the same condition until a result is used */
      nir_instr *last = first;
      for (nir_instr *i = nir_instr_next(first); i && !uses_selects(i, &sel);
           i = nir_instr_next(i)) {
         if (i->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(i);
         if (alu->op == nir_op_bcsel && alu->src[0].src.ssa == sel.cond &&
             alu->src[0].swizzle[0] == lead->src[0].swizzle[0] &&
             is_uniform_select(i)) {
            util_dynarray_append(&sel.alus, alu);
            last = i;
         }
      }

      find_sides(s, NULL, &sel);
      clear_sides(s);
      if (s->cost < min_cost) {
         util_dynarray_fini(&sel.alus);
         continue;
      }

      b->cursor = nir_after_instr(last);
      nir_def *cond = nir_channel(b, sel.cond, lead->src[0].swizzle[0]);
      const unsigned n = util_dynarray_num_elements(&sel.alus, nir_alu_instr *);
      nir_def **sides = malloc(2 * n * sizeof(*sides));
      unsigned k = 0;

      util_dynarray_foreach(&sel.alus, nir_alu_instr *, alu) {
         sides[k++] = nir_ssa_for_alu_src(b, *alu, 1);
         sides[k++] = nir_ssa_for_alu_src(b, *alu, 2);
      }

      nir_if *nif = nir_push_if(b, cond);
      nir_pop_if(b, NULL);

      k = 0;
      util_dynarray_foreach(&sel.alus, nir_alu_instr *, alu) {
         nir_def *phi = nir_if_phi(b, sides[k], sides[k + 1]);
         nir_def_replace(&(*alu)->def, phi);
         k += 2;
      }

      free(sides);
      util_dynarray_fini(&sel.alus);
      return nif;
   }

   return NULL;
}

bool
pan_nir_opt_uniform_branches(nir_shader *shader, unsigned min_cost)
{
   bool any = false;
   struct sides s = {0};
   util_dynarray_init(&s.todo, NULL);
   util_dynarray_init(&s.moved, NULL);

   nir_foreach_function_impl(impl, shader) {
      nir_builder b = nir_builder_create(impl);
      bool progress = false;

      nir_metadata_require(impl, nir_metadata_block_index);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block)
            instr->pass_flags = 0;
      }

      nir_foreach_block_safe(block, impl) {
         nir_if *nif;

         /* Go on behind the new if with the rest of the block. */
         while ((nif = select_to_if(&b, block, min_cost, &s))) {
            progress = true;
            nir_progress(true, impl, nir_metadata_none);
            nir_metadata_require(impl, nir_metadata_block_index);
            sink_into_if(impl, nif, &s);
            block = nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));
         }

         nif = nir_block_get_following_if(block);
         struct uniform_state state = {.budget = 32};

         if (nif && is_uniform(&state, nif->condition.ssa))
            progress |= sink_into_if(impl, nif, &s);
      }

      any |= nir_progress(progress, impl, nir_metadata_none);
   }

   util_dynarray_fini(&s.todo);
   util_dynarray_fini(&s.moved);
   return any;
}
