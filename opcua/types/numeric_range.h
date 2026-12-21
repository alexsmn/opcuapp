#pragma once

#include "opcua/types/basic_types.h"
#include "opcua/types/status_or.h"
#include "opcua/types/variant.h"

#include <string_view>
#include <vector>

namespace opcua {

// One dimension of a NumericRange: the inclusive index range [low, high]. A
// single index has low == high.
struct NumericRangeDimension {
  bool operator==(const NumericRangeDimension&) const = default;

  UInt32 low = 0;
  UInt32 high = 0;
};

// A parsed NumericRange: one range per array dimension, in the order of the
// ArrayDimensions Attribute. OPC UA Part 4 §7.27 NumericRange,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.27
struct NumericRange {
  bool operator==(const NumericRange&) const = default;

  std::vector<NumericRangeDimension> dimensions;
};

// Parses the string form of a NumericRange ("6", "5:7", "1:2,0:1"). A range
// must name a lower index strictly below its upper one, and nothing but digits,
// ':' and ',' is allowed. Fails with Bad_IndexRangeInvalid, which is "only used
// for invalid syntax" (OPC UA Part 4 §7.27; the grammar is Annex A.3 BNF of
// NumericRange, https://reference.opcfoundation.org/Core/Part4/v105/docs/A.3).
// An empty string is invalid here: callers treat empty as "not used" before
// parsing.
[[nodiscard]] StatusOr<NumericRange> ParseNumericRange(std::string_view text);

// Selects `range` out of `value` for a Read or a data-change notification
// (OPC UA Part 4 §7.27):
// - one dimension selects elements of an array, or a substring of a String or
//   ByteString scalar;
// - two dimensions on an array of String or ByteString select elements, then
//   a substring of each; an element whose substring is wholly out of bounds
//   reads as empty;
// - an upper bound past the end is clipped (partial results); a lower bound
//   past the end, a scalar of any other type, or any other dimension count
//   is Bad_IndexRangeNoData.
// The values are one-dimensional: opcuapp's Variant carries no matrix
// dimensions, so a range naming more dimensions than the value has never
// matches.
[[nodiscard]] StatusOr<Variant> ApplyNumericRange(const Variant& value,
                                                  const NumericRange& range);

}  // namespace opcua
