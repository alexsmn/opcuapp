#include "opcua/types/numeric_range.h"

#include <algorithm>
#include <charconv>
#include <memory>
#include <optional>

namespace opcua {

namespace {

constexpr Status kInvalid{StatusCode::Bad_IndexRangeInvalid};
constexpr Status kNoData{StatusCode::Bad_IndexRangeNoData};

// Parses one <index>: a non-empty run of decimal digits that fits a UInt32.
std::optional<UInt32> ParseIndex(std::string_view text) {
  if (text.empty())
    return std::nullopt;
  UInt32 value = 0;
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (ec != std::errc{} || ptr != end)
    return std::nullopt;
  return value;
}

// Parses one dimension: "<index>" or "<index>:<index>" with low < high
// (§7.27: "5:5" and "7:5" are invalid).
std::optional<NumericRangeDimension> ParseDimension(std::string_view text) {
  const auto colon = text.find(':');
  if (colon == std::string_view::npos) {
    const auto index = ParseIndex(text);
    if (!index)
      return std::nullopt;
    return NumericRangeDimension{.low = *index, .high = *index};
  }
  const auto low = ParseIndex(text.substr(0, colon));
  const auto high = ParseIndex(text.substr(colon + 1));
  if (!low || !high || *low >= *high)
    return std::nullopt;
  return NumericRangeDimension{.low = *low, .high = *high};
}

// Clips `dimension` to a sequence of `size` elements: nullopt when the lower
// bound is past the end, otherwise [low, min(high, size - 1)].
std::optional<NumericRangeDimension> Clip(NumericRangeDimension dimension,
                                          std::size_t size) {
  if (dimension.low >= size)
    return std::nullopt;
  dimension.high =
      static_cast<UInt32>(std::min<std::size_t>(dimension.high, size - 1));
  return dimension;
}

// The elements [low, high] of `sequence` (a vector or a string).
template <class Sequence>
Sequence Slice(const Sequence& sequence, NumericRangeDimension dimension) {
  return Sequence(sequence.begin() + dimension.low,
                  sequence.begin() + dimension.high + 1);
}

// Applies one dimension to a vector or string. nullopt means no data.
template <class Sequence>
std::optional<Sequence> SliceClipped(const Sequence& sequence,
                                     NumericRangeDimension dimension) {
  const auto clipped = Clip(dimension, sequence.size());
  if (!clipped)
    return std::nullopt;
  return Slice(sequence, *clipped);
}

// Applies [outer, inner] to an array of strings: elements, then a substring of
// each. An element whose substring has no data reads as empty; when none has
// any, the whole read has none (Table 166, "0:1,10:15").
template <class StringType>
StatusOr<Variant> SliceStringArray(const std::vector<StringType>& strings,
                                   NumericRangeDimension outer,
                                   NumericRangeDimension inner) {
  const auto elements = SliceClipped(strings, outer);
  if (!elements)
    return kNoData;
  std::vector<StringType> result;
  result.reserve(elements->size());
  bool any = false;
  for (const auto& element : *elements) {
    auto substring = SliceClipped(element, inner);
    any |= substring.has_value();
    result.push_back(substring ? std::move(*substring) : StringType{});
  }
  if (!any)
    return kNoData;
  return Variant{std::move(result)};
}

// Applies a one-dimensional range to the array alternative `T` of `value`, if
// that is what `value` holds.
template <class T>
std::optional<StatusOr<Variant>> TrySliceArray(const Variant& value,
                                               NumericRangeDimension range) {
  const auto* array = value.get_if<std::vector<T>>();
  if (!array)
    return std::nullopt;
  auto slice = SliceClipped(*array, range);
  if (!slice)
    return StatusOr<Variant>{kNoData};
  return StatusOr<Variant>{Variant{std::move(*slice)}};
}

template <class... T>
std::optional<StatusOr<Variant>> SliceAnyArray(const Variant& value,
                                               NumericRangeDimension range) {
  std::optional<StatusOr<Variant>> result;
  // Stops at the first alternative that matches.
  static_cast<void>(
      ((result = TrySliceArray<T>(value, range)).has_value() || ...));
  return result;
}

}  // namespace

StatusOr<NumericRange> ParseNumericRange(std::string_view text) {
  NumericRange range;
  for (;;) {
    const auto comma = text.find(',');
    const auto dimension = ParseDimension(text.substr(0, comma));
    if (!dimension)
      return kInvalid;
    range.dimensions.push_back(*dimension);
    if (comma == std::string_view::npos)
      break;
    text.remove_prefix(comma + 1);
  }
  return range;
}

StatusOr<Variant> ApplyNumericRange(const Variant& value,
                                    const NumericRange& range) {
  const auto& dimensions = range.dimensions;
  if (dimensions.size() == 1) {
    if (const auto* string = value.get_if<String>()) {
      auto slice = SliceClipped(*string, dimensions[0]);
      return slice ? StatusOr<Variant>{Variant{std::move(*slice)}} : kNoData;
    }
    if (const auto* bytes = value.get_if<ByteString>()) {
      auto slice = SliceClipped(*bytes, dimensions[0]);
      return slice ? StatusOr<Variant>{Variant{std::move(*slice)}} : kNoData;
    }
    auto result = SliceAnyArray<
        bool, Int8, UInt8, Int16, UInt16, Int32, UInt32, Int64, UInt64, Float,
        Double, String, DateTime, Guid, ByteString, XmlElement, NodeId,
        ExpandedNodeId, Status, QualifiedName, LocalizedText, ExtensionObject,
        std::shared_ptr<const DataValue>, Variant, DiagnosticInfo>(
        value, dimensions[0]);
    return result ? std::move(*result) : kNoData;
  }
  if (dimensions.size() == 2) {
    if (const auto* strings = value.get_if<std::vector<String>>())
      return SliceStringArray(*strings, dimensions[0], dimensions[1]);
    if (const auto* bytes = value.get_if<std::vector<ByteString>>())
      return SliceStringArray(*bytes, dimensions[0], dimensions[1]);
  }
  return kNoData;
}

}  // namespace opcua
