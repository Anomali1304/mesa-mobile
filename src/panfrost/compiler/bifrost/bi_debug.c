/*
 * Copyright (C) 2020 Collabora Ltd.
 * Copyright (C) 2022 Alyssa Rosenzweig
 * Copyright (C) 2025 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "util/u_debug.h"
#include "bi_debug.h"
#include "bifrost_compile.h"


/* clang-format off */
static const struct debug_named_value bifrost_debug_options[] = {
   {"shaders",    BIFROST_DBG_SHADERS,	   "Dump shaders in NIR and MIR"},
   {"shaderdb",   BIFROST_DBG_SHADERDB,	"Print statistics"},
   {"verbose",    BIFROST_DBG_VERBOSE,	   "Disassemble verbosely"},
   {"internal",   BIFROST_DBG_INTERNAL,	"Dump even internal shaders"},
   {"nosched",    BIFROST_DBG_NOSCHED, 	"Force trivial bundling"},
   {"nopsched",   BIFROST_DBG_NOPSCHED,   "Disable scheduling for pressure"},
   {"inorder",    BIFROST_DBG_INORDER, 	"Force in-order bundling"},
   {"novalidate", BIFROST_DBG_NOVALIDATE, "Skip IR validation"},
   {"noopt",      BIFROST_DBG_NOOPT,      "Skip optimization passes"},
   {"noidvs",     BIFROST_DBG_NOIDVS,     "Disable IDVS"},
   {"nosb",       BIFROST_DBG_NOSB,       "Disable scoreboarding"},
   {"nopreload",  BIFROST_DBG_NOPRELOAD,  "Disable message preloading"},
   {"spill",      BIFROST_DBG_SPILL,      "Test register spilling"},
   {"nossara",    BIFROST_DBG_NOSSARA,    "Disable SSA in register allocation"},
   {"statsabs",   BIFROST_DBG_STATSABS,   "Don't normalize statistics"},
   {"statsfull",  BIFROST_DBG_STATSFULL,  "Print verbose statistics"},
   {"debuginfo",  BIFROST_DBG_DEBUGINFO,  "Print debug information"},
   {"demand",     BIFROST_DBG_DEMAND,     "Print per-instruction register demand"},
   DEBUG_NAMED_VALUE_END
};
/* clang-format on */

DEBUG_GET_ONCE_FLAGS_OPTION(bifrost_debug, "BIFROST_MESA_DEBUG",
                            bifrost_debug_options, 0)

unsigned bifrost_debug = 0;

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_late_vectorize, "PAN_LATE_VECTORIZE", false)

bool
bifrost_late_vectorize(void)
{
   return debug_get_option_bifrost_late_vectorize();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_one_lane, "PAN_NO_ONE_LANE", false)

/* Control: keep mediump math that fills one lane in 16 bits (v9) */
bool
bifrost_no_one_lane(void)
{
   return debug_get_option_bifrost_no_one_lane();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_wide_fuse, "PAN_NO_WIDE_FUSE", false)

/* Control: do not fuse 16-bit products into 32-bit sums (v9) */
bool
bifrost_no_wide_fuse(void)
{
   return debug_get_option_bifrost_no_wide_fuse();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_pack_halves, "PAN_NO_PACK_HALVES", false)

/* Control: 16-bit scalars never share a register (v9) */
bool
bifrost_no_pack_halves(void)
{
   return debug_get_option_bifrost_no_pack_halves();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_merge_halves, "PAN_NO_MERGE_HALVES", false)

/* Control: a pair of 16-bit scalars is always made by an instruction (v9) */
bool
bifrost_no_merge_halves(void)
{
   return debug_get_option_bifrost_no_merge_halves();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_position_first, "PAN_NO_POSITION_FIRST", false)

/* Control: a fused fetch may come before the first varying load (v9) */
bool
bifrost_no_position_first(void)
{
   return debug_get_option_bifrost_no_position_first();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_phi_precision, "PAN_NO_PHI_PRECISION", false)

/* Control: phis keep their size (v9) */
bool
bifrost_no_phi_precision(void)
{
   return debug_get_option_bifrost_no_phi_precision();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_copy_hints, "PAN_NO_COPY_HINTS", false)
DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_tight_ra, "PAN_NO_TIGHT_RA", false)

/* Control: the register allocator does not look at copies (v9) */
bool
bifrost_no_copy_hints(void)
{
   return debug_get_option_bifrost_no_copy_hints();
}

bool
bifrost_no_tight_ra(void)
{
   return debug_get_option_bifrost_no_tight_ra();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_var_remat, "PAN_NO_VAR_REMAT", false)

/* Control: varyings are spilled and filled like everything else (v9) */
bool
bifrost_no_var_remat(void)
{
   return debug_get_option_bifrost_no_var_remat();
}

DEBUG_GET_ONCE_BOOL_OPTION(bifrost_no_share_constants, "PAN_NO_SHARE_CONSTANTS", false)

/* Control: constants are loaded wherever they are needed (v9) */
bool
bifrost_no_share_constants(void)
{
   return debug_get_option_bifrost_no_share_constants();
}

void
bifrost_init_debug_options() {
   bifrost_debug = debug_get_option_bifrost_debug();
}

uint32_t
bifrost_get_compiler_flags()
{
   bifrost_init_debug_options();
   return bifrost_debug;
}

bool
bifrost_will_dump_shaders(void)
{
   bifrost_init_debug_options();
   return bifrost_debug & BIFROST_DBG_SHADERS;
}

bool
bifrost_want_debug_info(void)
{
   bifrost_init_debug_options();
   return bifrost_debug & BIFROST_DBG_DEBUGINFO;
}

