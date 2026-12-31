/*
 * Copyright (C) 2026 mesa-mobile
 * SPDX-License-Identifier: MIT
 */

#include "bi_builder.h"
#include "bi_test.h"
#include "va_compiler.h"
#include "valhall_enums.h"

#include <gtest/gtest.h>

#define V(x)  bi_get_index(x)
#define H0(x) bi_half(x, false)
#define H1(x) bi_half(x, true)
#define R(x)  bi_register(x)

/* From here on values belong to phis */
#define FIRST_REG 32

static bi_index
word(unsigned value, unsigned offset)
{
   bi_index x = V(value);
   x.offset = offset;
   return x;
}

class MergeHalves : public testing::Test {
 protected:
   void *mem;
   bi_builder *A, *B;
   bi_index zero = bi_fau((enum bir_fau)(BIR_FAU_IMMEDIATE | 0), false);
   bi_index mzero = bi_neg(zero);

   void SetUp() override
   {
      mem = ralloc_context(NULL);
      A = bit_builder(mem, 9);
      B = bit_builder(mem, 9);
      A->shader->ssa_alloc = B->shader->ssa_alloc = 64;
   }

   void TearDown() override
   {
      ralloc_free(mem);
   }

   void run()
   {
      bi_merge_halves(A->shader, FIRST_REG);
   }

   /* The half of a sum or a product, as bi_f32_to_f16_to() makes it */
   bi_instr *sum(bi_builder *b, bi_index dest, unsigned x)
   {
      return bi_fadd_f32_to(b, dest, V(x), mzero);
   }

   bi_instr *mul(bi_builder *b, bi_index dest, unsigned x, unsigned y)
   {
      return bi_fma_f32_to(b, dest, V(x), V(y), mzero);
   }
};

#define SAME() ASSERT_SHADER_EQUAL(A->shader, B->shader)

TEST_F(MergeHalves, ConvertedResults)
{
   mul(A, H0(V(1)), 10, 11);
   sum(A, H0(V(2)), 12);
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));
   bi_fadd_v2f16_to(A, V(4), V(3), V(13));

   mul(B, H0(V(3)), 10, 11);
   sum(B, H1(V(3)), 12)->keep_half = true;
   bi_fadd_v2f16_to(B, V(4), V(3), V(13));

   run();
   SAME();
}

/* The one that is written later has to keep the other */
TEST_F(MergeHalves, UpperHalfFirst)
{
   sum(A, H0(V(2)), 12);
   mul(A, H0(V(1)), 10, 11);
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));

   sum(B, H1(V(3)), 12);
   mul(B, H0(V(3)), 10, 11)->keep_half = true;

   run();
   SAME();
}

/* The upper lane reads the upper half of the sources, so swizzle them */
TEST_F(MergeHalves, LaneOfTheSources)
{
   bi_fma_v2f16_to(A, V(1), V(10), H1(V(11)), bi_swz_16(V(12), true, false));
   bi_fma_v2f16_to(A, V(2), V(10), H1(V(11)), bi_swz_16(V(12), true, false));
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));

   bi_fma_v2f16_to(B, H0(V(3)), V(10), H1(V(11)),
                   bi_swz_16(V(12), true, false));
   bi_fma_v2f16_to(B, H1(V(3)), H0(V(10)), H1(V(11)), H1(V(12)))->keep_half =
      true;

   run();
   SAME();
}

TEST_F(MergeHalves, OtherReaders)
{
   sum(A, H0(V(1)), 10);
   sum(A, H0(V(2)), 11);
   bi_fma_f32_to(A, V(4), H0(V(1)), bi_neg(H0(V(2))), V(12));
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));
   bi_fma_v2f16_to(A, V(5), V(3), H0(V(2)), H0(V(1)));

   sum(B, H0(V(3)), 10);
   sum(B, H1(V(3)), 11)->keep_half = true;
   bi_fma_f32_to(B, V(4), H0(V(3)), bi_neg(H1(V(3))), V(12));
   bi_fma_v2f16_to(B, V(5), V(3), H1(V(3)), H0(V(3)));

   run();
   SAME();
}

/* The second value can be made of the first */
TEST_F(MergeHalves, ReadsTheOtherHalf)
{
   sum(A, H0(V(1)), 10);
   bi_fma_v2f16_to(A, V(2), H0(V(1)), H0(V(1)), mzero);
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));

   sum(B, H0(V(3)), 10);
   bi_fma_v2f16_to(B, H1(V(3)), H0(V(3)), H0(V(3)), H0(mzero))->keep_half =
      true;

   run();
   SAME();
}

TEST_F(MergeHalves, Constant)
{
   sum(A, H0(V(1)), 10);
   bi_iadd_imm_i32_to(A, V(2), zero, 0xabcd1234);
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));

   sum(B, H0(V(3)), 10);
   bi_iadd_imm_i32_to(B, H1(V(3)), zero, 0x12341234)->keep_half = true;

   run();
   SAME();
}

/* A pack of packs, the outer one stays */
TEST_F(MergeHalves, Nested)
{
   for (bi_builder *b : {A, B}) {
      if (b == A) {
         sum(b, H0(V(1)), 10);
         sum(b, H0(V(2)), 11);
         bi_mkvec_v2i16_to(b, V(3), H0(V(1)), H0(V(2)));
      } else {
         sum(b, H0(V(3)), 10);
         sum(b, H1(V(3)), 11)->keep_half = true;
      }
      sum(b, H0(V(4)), 12);
      bi_mkvec_v2i16_to(b, V(5), H1(V(3)), H0(V(4)));
   }

   run();
   SAME();
}

/* One word of a vector for a message */
TEST_F(MergeHalves, WordOfVector)
{
   sum(A, H0(V(1)), 10);
   sum(A, H0(V(2)), 11);
   bi_mov_i32_to(A, word(3, 0), V(12));
   bi_mkvec_v2i16_to(A, word(3, 1), H0(V(1)), H0(V(2)));

   sum(B, H0(word(3, 1)), 10);
   sum(B, H1(word(3, 1)), 11)->keep_half = true;
   bi_mov_i32_to(B, word(3, 0), V(12));

   run();
   SAME();
}

/* The register of a phi has other definitions, and is free here */
TEST_F(MergeHalves, PhiRegister)
{
   mul(A, V(4), 40, 40);
   sum(A, H0(V(1)), 10);
   sum(A, H0(V(2)), 11);
   bi_mkvec_v2i16_to(A, V(40), H0(V(1)), H0(V(2)));

   mul(B, V(4), 40, 40);
   sum(B, H0(V(40)), 10);
   sum(B, H1(V(40)), 11)->keep_half = true;

   run();
   SAME();
}

/* All of these stay as they are */
#define KEEP(name, body)                                                       \
   TEST_F(MergeHalves, name)                                                   \
   {                                                                           \
      for (bi_builder * b : {A, B})                                            \
         body;                                                                 \
      run();                                                                   \
      SAME();                                                                  \
   }

KEEP(KeepPhiRegisterInUse, {
   sum(b, H0(V(1)), 10);
   mul(b, V(4), 40, 40);
   sum(b, H0(V(2)), 11);
   bi_mkvec_v2i16_to(b, V(40), H0(V(1)), H0(V(2)));
})

KEEP(KeepWholeReader, {
   sum(b, H0(V(1)), 10);
   sum(b, H0(V(2)), 11);
   bi_mov_i32_to(b, V(4), V(2));
   bi_mkvec_v2i16_to(b, V(3), H0(V(1)), H0(V(2)));
})

/* CSEL has no swizzles, it can only stay in its lane */
KEEP(KeepNoSwizzle, {
   sum(b, H0(V(1)), 10);
   bi_csel_v2u16_to(b, V(2), V(11), zero, V(12), V(13), BI_CMPF_EQ);
   bi_mkvec_v2i16_to(b, V(3), H0(V(1)), H0(V(2)));
})

/* The low half of a 32-bit result is not a 16-bit result */
KEEP(KeepRawHalf, {
   sum(b, H0(V(1)), 10);
   sum(b, V(2), 11);
   bi_mkvec_v2i16_to(b, V(3), H0(V(1)), H0(V(2)));
})

KEEP(KeepReplicate, {
   sum(b, H0(V(1)), 10);
   bi_mkvec_v2i16_to(b, V(3), H0(V(1)), H0(V(1)));
})

/* Of two packs that share a value, one can have it. The other reads it there */
TEST_F(MergeHalves, SharedValue)
{
   sum(A, H0(V(1)), 10);
   sum(A, H0(V(2)), 11);
   sum(A, H0(V(3)), 12);
   bi_mkvec_v2i16_to(A, V(4), H0(V(1)), H0(V(2)));
   bi_mkvec_v2i16_to(A, V(5), H0(V(2)), H0(V(3)));

   sum(B, H0(V(4)), 10);
   sum(B, H1(V(4)), 11)->keep_half = true;
   sum(B, H0(V(3)), 12);
   bi_mkvec_v2i16_to(B, V(5), H1(V(4)), H0(V(3)));

   run();
   SAME();
}

TEST_F(MergeHalves, NoSwizzleInItsLane)
{
   bi_csel_v2u16_to(A, V(1), V(11), zero, V(12), V(13), BI_CMPF_EQ);
   sum(A, H0(V(2)), 10);
   bi_mkvec_v2i16_to(A, V(3), H0(V(1)), H0(V(2)));

   bi_csel_v2u16_to(B, H0(V(3)), V(11), zero, V(12), V(13), BI_CMPF_EQ);
   sum(B, H1(V(3)), 10)->keep_half = true;

   run();
   SAME();
}

TEST_F(MergeHalves, NarrowReads)
{
   /* Only the upper lane of 2 is read, so it needs one half of its sources */
   bi_fma_v2f16_to(A, V(1), V(10), V(11), V(12));
   bi_fma_v2f16_to(A, V(2), V(1), bi_swz_16(V(1), true, false), H0(V(13)));
   bi_fadd_f32_to(A, V(3), H1(V(2)), mzero);

   bi_fma_v2f16_to(B, V(1), V(10), V(11), V(12));
   bi_fma_v2f16_to(B, V(2), H1(V(1)), H0(V(1)), H0(V(13)));
   bi_fadd_f32_to(B, V(3), H1(V(2)), mzero);

   bi_narrow_lane_reads(A->shader);
   SAME();
}

/* The half that stays must not be discarded, nor the register be dead before */
TEST_F(MergeHalves, LastUse)
{
   bi_instr *first = bi_fadd_f32_to(A, H0(R(3)), R(1), mzero);
   bi_instr *second = bi_fma_f32_to(A, H1(R(3)), H0(R(3)), R(2), mzero);
   second->keep_half = true;
   bi_instr *read = bi_fadd_v2f16_to(A, R(4), R(3), R(3));
   bi_fadd_f32_to(A, R(4), R(4), R(4));

   va_mark_last(A->shader);
   EXPECT_TRUE(first->src[0].discard);
   EXPECT_FALSE(second->src[0].discard);
   EXPECT_TRUE(second->src[1].discard);
   EXPECT_TRUE(read->src[0].discard);

   uint64_t live = bi_postra_liveness_ins(BITFIELD64_BIT(3), second);
   EXPECT_EQ(live, BITFIELD64_BIT(2) | BITFIELD64_BIT(3));
   EXPECT_EQ(bi_postra_liveness_ins(live, first),
             BITFIELD64_BIT(1) | BITFIELD64_BIT(2));
}
