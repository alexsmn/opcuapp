#include "opcua/types/numeric_range.h"

#include <gtest/gtest.h>

namespace opcua {
namespace {

// OPC UA Part 4 §7.27 NumericRange,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.27

NumericRange Parse(std::string_view text) {
  auto range = ParseNumericRange(text);
  EXPECT_TRUE(range.has_value()) << text;
  return std::move(range).value_or(NumericRange{});
}

TEST(NumericRangeTest, ParsesAnIndexARangeAndSeveralDimensions) {
  EXPECT_EQ(Parse("6"), (NumericRange{{{6, 6}}}));
  EXPECT_EQ(Parse("5:7"), (NumericRange{{{5, 7}}}));
  EXPECT_EQ(Parse("1:2,0:1"), (NumericRange{{{1, 2}, {0, 1}}}));
  EXPECT_EQ(Parse("1,1"), (NumericRange{{{1, 1}, {1, 1}}}));
}

// §7.27: "6,0" and "3,2" are named invalid in the text, but only for a
// single-dimension use; as two dimensions they parse. What is invalid in any
// use is a range whose lower bound is not below its upper one, or any
// character but digits, ':' and ','.
TEST(NumericRangeTest, RejectsBadSyntaxWithIndexRangeInvalid) {
  for (std::string_view text :
       {"", "7:5", "5:5", " 5", "5 ", "-1", "1:", ":1", "1:2:3", "1,", ",1",
        "a", "1;2", "4294967296"}) {
    auto range = ParseNumericRange(text);
    ASSERT_FALSE(range.has_value()) << text;
    EXPECT_EQ(range.error().code(), StatusCode::Bad_IndexRangeInvalid) << text;
  }
}

StatusCode ErrorOf(const StatusOr<Variant>& result) {
  return result.has_value() ? StatusCode::Good : result.error().code();
}

// The examples of Table 166.
TEST(NumericRangeTest, SelectsElementsAsTable166Shows) {
  const Variant array{std::vector<Int32>{2, 33, 12, 0, 99}};
  EXPECT_EQ(ApplyNumericRange(array, Parse("0:2")).value(),
            (Variant{std::vector<Int32>{2, 33, 12}}));
  // An upper bound past the end returns what there is.
  EXPECT_EQ(ApplyNumericRange(array, Parse("3:7")).value(),
            (Variant{std::vector<Int32>{0, 99}}));
  EXPECT_EQ(ErrorOf(ApplyNumericRange(array, Parse("7:9"))),
            StatusCode::Bad_IndexRangeNoData);
  EXPECT_EQ(ApplyNumericRange(array, Parse("4")).value(),
            (Variant{std::vector<Int32>{99}}));
}

TEST(NumericRangeTest, SelectsSubstringsOfAStringArrayAsTable166Shows) {
  const Variant strings{std::vector<String>{"TestString", "Test", "String"}};
  EXPECT_EQ(ApplyNumericRange(strings, Parse("0:1,7:9")).value(),
            (Variant{std::vector<String>{"ing", ""}}));
  EXPECT_EQ(ErrorOf(ApplyNumericRange(strings, Parse("0:1,10:15"))),
            StatusCode::Bad_IndexRangeNoData);
}

TEST(NumericRangeTest, SelectsASubstringOfAScalarStringOrByteString) {
  EXPECT_EQ(
      ApplyNumericRange(Variant{String{"TestString"}}, Parse("4:9")).value(),
      Variant{String{"String"}});
  EXPECT_EQ(ApplyNumericRange(Variant{ByteString{'a', 'b', 'c'}}, Parse("1:5"))
                .value(),
            (Variant{ByteString{'b', 'c'}}));
}

TEST(NumericRangeTest, AScalarOrTooManyDimensionsHasNoData) {
  EXPECT_EQ(ErrorOf(ApplyNumericRange(Variant{Double{1.5}}, Parse("0"))),
            StatusCode::Bad_IndexRangeNoData);
  EXPECT_EQ(ErrorOf(ApplyNumericRange(Variant{}, Parse("0"))),
            StatusCode::Bad_IndexRangeNoData);
  EXPECT_EQ(ErrorOf(ApplyNumericRange(Variant{std::vector<Int32>{1, 2}},
                                      Parse("0,0"))),
            StatusCode::Bad_IndexRangeNoData);
}

TEST(NumericRangeTest, SlicesArraysOfEveryKindItHolds) {
  EXPECT_EQ(ApplyNumericRange(Variant{std::vector<bool>{true, false, true}},
                              Parse("1:2"))
                .value(),
            (Variant{std::vector<bool>{false, true}}));
  EXPECT_EQ(
      ApplyNumericRange(Variant{std::vector<Double>{1.0, 2.0}}, Parse("1"))
          .value(),
      (Variant{std::vector<Double>{2.0}}));
  EXPECT_EQ(ApplyNumericRange(Variant{std::vector<LocalizedText>{
                                  LocalizedText{u"a"}, LocalizedText{u"b"}}},
                              Parse("0"))
                .value(),
            (Variant{std::vector<LocalizedText>{LocalizedText{u"a"}}}));
}

}  // namespace
}  // namespace opcua
