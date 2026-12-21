#include "opcua/types/variant.h"

#include <gtest/gtest.h>

namespace opcua {
namespace {

// opcuapp carries no operator-facing wording, so a bool renders as an
// invariant word in every string form rather than in any one language.
TEST(VariantTest, BoolRendersAsInvariantText) {
  EXPECT_EQ(ToString16(Variant{true}), u"true");
  EXPECT_EQ(ToString16(Variant{false}), u"false");

  LocalizedText text;
  ASSERT_TRUE(Variant{true}.get(text));
  EXPECT_EQ(ToString16(text), u"true");
  ASSERT_TRUE(Variant{false}.get(text));
  EXPECT_EQ(ToString16(text), u"false");
}

// The narrow form was already invariant; pinned so the two cannot drift into
// disagreeing about what a bool is.
TEST(VariantTest, BoolNarrowFormIsNumeric) {
  EXPECT_EQ(ToString(Variant{true}), "1");
  EXPECT_EQ(ToString(Variant{false}), "0");
}

// Two equal Double arrays are equal. type() reports an array's element type,
// and the scalar epsilon comparison used to catch Double arrays too and fail
// them, since get(double) refuses an array.
TEST(VariantTest, EqualDoubleArraysCompareEqual) {
  EXPECT_EQ((Variant{std::vector<Double>{1.0, 2.0}}),
            (Variant{std::vector<Double>{1.0, 2.0}}));
  EXPECT_NE((Variant{std::vector<Double>{1.0, 2.0}}),
            (Variant{std::vector<Double>{1.0, 3.0}}));
  EXPECT_EQ(Variant{Double{1.0}}, Variant{Int32{1}});
}

}  // namespace
}  // namespace opcua
