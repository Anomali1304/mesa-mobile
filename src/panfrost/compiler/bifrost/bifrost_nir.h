/*
 * Copyright (C) 2021 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include "nir.h"
#include "nir_builder.h"

bool bifrost_nir_lower_algebraic_late(nir_shader *shader, unsigned gpu_arch,
                                      bool is_kraid);
bool bifrost_nir_opt_boolean_bitwise(nir_shader *shader);
bool bifrost_nir_opt_mediump_compare(nir_shader *shader);
bool bifrost_nir_opt_mediump_fuse(nir_shader *shader);

/* For bifrost_nir_opt_mediump_fuse: all that is done with this 16-bit value is
 * converting it to 32 bits (or negating it) and adding it to something. */
static inline bool
bi_is_only_used_by_wide_fadd(const nir_alu_instr *instr)
{
   nir_foreach_use_including_if(src, &instr->def) {
      if (nir_src_is_if(src) ||
          nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;

      const nir_alu_instr *user = nir_instr_as_alu(nir_src_use_instr(src));
      bool ok;

      if (user->op == nir_op_fadd)
         ok = user->def.bit_size == 32;
      else if (user->op == nir_op_f2f32 || user->op == nir_op_fneg)
         ok = bi_is_only_used_by_wide_fadd(user);
      else
         ok = false;

      if (!ok)
         return false;
   }

   return true;
}

/* Whether everything that reads this 32-bit value can read a 16-bit half in its
 * place, see bi_takes_f16_widen() */
static inline bool
bi_all_uses_widen_for_free(const nir_alu_instr *instr)
{
   nir_foreach_use_including_if(src, &instr->def) {
      if (nir_src_is_if(src) ||
          nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;

      const nir_alu_instr *user = nir_instr_as_alu(nir_src_use_instr(src));

      switch (user->op) {
      case nir_op_fadd:
      case nir_op_fmul:
      case nir_op_ffma:
      case nir_op_ffma_weak:
      case nir_op_fmin:
      case nir_op_fmax:
      case nir_op_flt:
      case nir_op_fge:
      case nir_op_feq:
      case nir_op_fneu:
      case nir_op_ffloor:
      case nir_op_fceil:
      case nir_op_ftrunc:
      case nir_op_fround_even:
      case nir_op_flog2:
      case nir_op_frcp:
      case nir_op_frsq:
         break;
      case nir_op_fneg:
      case nir_op_fabs:
         if (!bi_all_uses_widen_for_free(user))
            return false;
         break;
      default:
         return false;
      }
   }

   return true;
}

/* For bifrost_nir_opt_mediump_fuse: this 16-bit value is only read at 32 bits,
 * and every conversion is an instruction (or a clamp that needs one) */
static inline bool
bi_is_only_widened_at_a_cost(const nir_alu_instr *instr)
{
   nir_foreach_use_including_if(src, &instr->def) {
      if (nir_src_is_if(src) ||
          nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;

      const nir_alu_instr *user = nir_instr_as_alu(nir_src_use_instr(src));
      if (user->op != nir_op_f2f32 || bi_all_uses_widen_for_free(user))
         return false;
   }

   return true;
}

bool bifrost_nir_opt_mediump_late(nir_shader *shader);
bool bifrost_nir_opt_one_lane(nir_shader *shader);
bool bifrost_nir_has_f2f16(nir_shader *shader);
