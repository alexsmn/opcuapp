#pragma once

#include "opcua/types/date_time.h"
#include "opcua/types/qualifier.h"
#include "opcua/types/variant.h"

namespace opcua {

// Built-in OPC UA DataValue: a Value together with its StatusCode and source/
// server timestamps; the quality bits are held in a Qualifier. OPC UA Part 4
// §7.11 DataValue,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.11
class DataValue {
 public:
  constexpr DataValue() = default;

  constexpr DataValue(StatusCode status_code, DateTime server_timestamp)
      : server_timestamp{server_timestamp}, status_code{status_code} {
    assert(!IsGood(status_code));
  }

  template <class T>
  DataValue(T&& value,
            Qualifier qualifier,
            DateTime source_timestamp,
            DateTime server_timestamp)
      : value(std::forward<T>(value)),
        qualifier(std::move(qualifier)),
        source_timestamp(source_timestamp),
        server_timestamp(server_timestamp) {
    if (qualifier.failed())
      status_code = StatusCode::Bad;
  }

  DataValue(const DataValue&) = default;
  DataValue& operator=(const DataValue&) = default;

  DataValue(DataValue&&) = default;
  DataValue& operator=(DataValue&&) = default;

  constexpr bool is_null() const noexcept {
    return value.is_null() && qualifier.raw() == 0;
  }

  bool operator==(const DataValue& other) const {
    return source_timestamp == other.source_timestamp &&
           server_timestamp == other.server_timestamp && value == other.value &&
           qualifier == other.qualifier && status_code == other.status_code &&
           status_info_bits == other.status_info_bits;
  }

  // The full 32-bit StatusCode as it goes on the wire: `status_code` in the
  // high half, `status_info_bits` in the low.
  Status status() const {
    return Status::FromFullCode((static_cast<unsigned>(status_code) << 16) |
                                status_info_bits);
  }

  // True when the wire StatusCode is not plain Good: the encodings omit the
  // field only then (OPC UA Part 6 §5.2.2.17 DataValue).
  bool has_status() const {
    return !IsGood(status_code) || status_info_bits != 0;
  }

  // Sets both halves from a full wire StatusCode.
  void set_status(Status status) {
    status_code = status.code();
    status_info_bits = static_cast<std::uint16_t>(status.full_code() & 0xFFFF);
  }

  Variant value;
  Qualifier qualifier;
  DateTime source_timestamp;
  DateTime server_timestamp;
  StatusCode status_code = StatusCode::Good;
  // Low 16 bits of the StatusCode: InfoType, InfoBits and the
  // Structure/SemanticsChanged flags (see kStatusInfoTypeDataValue). Zero for
  // nearly every value; the Overflow bit of a queued data change is the case
  // that sets it.
  std::uint16_t status_info_bits = 0;
};

inline std::ostream& operator<<(std::ostream& stream, const DataValue& v) {
  return stream << "{value: " << v.value << ", qualifier: " << v.qualifier
                << ", source_timestamp: " << v.source_timestamp
                << ", server_timestamp: " << v.server_timestamp
                << ", status_code: " << v.status_code << "}";
}

}  // namespace opcua
