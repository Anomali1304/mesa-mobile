/*
 * Copyright (C) 2026 mesa-mobile
 * SPDX-License-Identifier: MIT
 */

#include "bi_builder.h"
#include "bi_test.h"
#include "va_compiler.h"
#include "valhall_enums.h"

#include <gtest/gtest.h>

/* A fused fetch, and a varying load that could go in front of it */
class PositionFirst : public testing::Test {
 protected:
   void *mem;
   bi_builder *b;
   bi_index zero = bi_fau((enum bir_fau)(BIR_FAU_IMMEDIATE | 0), false);
   bi_instr *fetch, *load;

   void SetUp() override
   {
      mem = ralloc_context(NULL);
      b = bit_builder(mem, 9);
   }

   void TearDown() override
   {
      ralloc_free(mem);
   }

   void build(enum bi_sample sample, enum bi_source_format format)
   {
      bi_index texel = bi_temp(b->shader), color = bi_temp(b->shader);

      fetch = bi_var_tex_buf_single_to(b, texel, zero, zero, zero, false,
                                       BI_DIMENSION_2D, false,
                                       BI_VA_LOD_MODE_COMPUTED_LOD);
      fetch->register_format = BI_REGISTER_FORMAT_F16;
      fetch->write_mask = (enum bi_write_mask)0x3;
      fetch->update = BI_UPDATE_STORE;

      load = bi_ld_var_buf_imm_f32_to(b, color, zero, BI_REGISTER_FORMAT_F16,
                                      sample, format, BI_UPDATE_STORE,
                                      BI_VECSIZE_V2, 0);

      bi_index sum = bi_fma_v2f16(b, texel, color, bi_neg(zero));
      bi_fadd_f32_to(b, bi_register(0), sum, sum);
   }

   /* Schedules, and says whether the load comes first */
   bool load_first()
   {
      bi_pressure_schedule(b->shader);

      bi_foreach_instr_global(b->shader, I) {
         if (I == load || I == fetch)
            return I == load;
      }

      return false;
   }
};

TEST_F(PositionFirst, CenterLoad)
{
   build(BI_SAMPLE_CENTER, BI_SOURCE_FORMAT_F16);
   ASSERT_TRUE(load_first());

   bi_opt_var_position_chain(b->shader);
   EXPECT_EQ(load->update, BI_UPDATE_STORE);
   EXPECT_EQ(fetch->update, BI_UPDATE_RETRIEVE);
}

/* Has no position to give. The chain must not use one in any order */
TEST_F(PositionFirst, FlatLoad)
{
   build(BI_SAMPLE_CENTER, BI_SOURCE_FORMAT_FLAT16);
   load_first();
   bi_opt_var_position_chain(b->shader);
   EXPECT_EQ(fetch->update, BI_UPDATE_STORE);
}

TEST_F(PositionFirst, CentroidLoad)
{
   build(BI_SAMPLE_CENTROID, BI_SOURCE_FORMAT_F16);
   load_first();
   bi_opt_var_position_chain(b->shader);
   EXPECT_EQ(fetch->update, BI_UPDATE_STORE);
}
