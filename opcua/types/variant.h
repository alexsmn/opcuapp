#pragma once

#include "opcua/types/basic_types.h"
#include "opcua/types/date_time.h"
#include "opcua/types/diagnostic_info.h"
#include "opcua/types/expanded_node_id.h"
#include "opcua/types/extension_object.h"
#include "opcua/types/guid.h"
#include "opcua/types/localized_text.h"
#include "opcua/types/node_id.h"
#include "opcua/types/qualified_name.h"
#include "opcua/types/status.h"
#include "opcua/types/string.h"
#include "opcua/types/xml_element.h"

#include <concepts>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

namespace opcua {

// Held by Variant behind a shared pointer: DataValue contains a Variant, so the
// two types are mutually recursive.
class DataValue;

// Built-in OPC UA Variant: a union that can hold a scalar or array of any other
// built-in type, used wherever a value of dynamic type is carried. OPC UA Part
// 6 §5.1.9 Variant,
// https://reference.opcfoundation.org/Core/Part6/v105/docs/5.1.9
class Variant {
 private:
  // The alternatives a Variant can hold, named here — ahead of the converting
  // constructors — so `Variant(std::vector<T>)` can be constrained to the
  // array alternatives that actually exist. Left unconstrained, that
  // constructor is a viable implicit conversion for *every* `std::vector<T>`,
  // which makes `operator<<(std::ostream&, const Variant&)` a viable overload
  // for printing unrelated vectors: streaming a `std::vector<DataValue>` then
  // hard-errors inside this class instead of falling back to the caller's own
  // printer. That is how `EXPECT_THAT(status_or_vector, StatusIs(...))` became
  // unwritable for any `StatusOr<std::vector<T>>` whose T is not a Variant
  // alternative.
  //
  // Alternatives are ordered so that the scalar half's index equals the `Type`
  // enumerator (and therefore the spec BuiltInType id), and the array half
  // repeats that order shifted by `COUNT`. DataValue and Variant are held
  // behind a shared pointer because both are recursive through this class.
  using Data = std::variant<std::monostate,
                            bool,
                            Int8,
                            UInt8,
                            Int16,
                            UInt16,
                            Int32,
                            UInt32,
                            Int64,
                            UInt64,
                            Float,
                            Double,
                            String,
                            DateTime,
                            Guid,
                            ByteString,
                            XmlElement,
                            NodeId,
                            ExpandedNodeId,
                            Status,
                            QualifiedName,
                            LocalizedText,
                            ExtensionObject,
                            std::shared_ptr<const DataValue>,
                            std::shared_ptr<const Variant>,
                            DiagnosticInfo,
                            std::vector<std::monostate>,
                            std::vector<bool>,
                            std::vector<Int8>,
                            std::vector<UInt8>,
                            std::vector<Int16>,
                            std::vector<UInt16>,
                            std::vector<Int32>,
                            std::vector<UInt32>,
                            std::vector<Int64>,
                            std::vector<UInt64>,
                            std::vector<Float>,
                            std::vector<Double>,
                            std::vector<String>,
                            std::vector<DateTime>,
                            std::vector<Guid>,
                            std::vector<ByteString>,
                            std::vector<XmlElement>,
                            std::vector<NodeId>,
                            std::vector<ExpandedNodeId>,
                            std::vector<Status>,
                            std::vector<QualifiedName>,
                            std::vector<LocalizedText>,
                            std::vector<ExtensionObject>,
                            std::vector<std::shared_ptr<const DataValue> >,
                            std::vector<Variant>,
                            std::vector<DiagnosticInfo> >;

 public:
  // The built-in type held by a Variant. The enumerator values ARE the spec's
  // BuiltInType ids, which is also what the Binary and JSON encodings put on
  // the wire — so the codecs cast rather than translate through a mapping
  // table, and a new built-in cannot be given the wrong wire id. The
  // enumerators must stay in lockstep with the order of `data_`'s alternatives
  // (see `type()`), which is asserted in variant.cpp. OPC UA Part 6 §5.1.2
  // Built-in Types,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/5.1.2
  enum Type {
    EMPTY = 0,
    BOOL = 1,
    INT8 = 2,
    UINT8 = 3,
    INT16 = 4,
    UINT16 = 5,
    INT32 = 6,
    UINT32 = 7,
    INT64 = 8,
    UINT64 = 9,
    FLOAT = 10,
    DOUBLE = 11,
    STRING = 12,
    DATE_TIME = 13,
    GUID = 14,
    BYTE_STRING = 15,
    XML_ELEMENT = 16,
    NODE_ID = 17,
    EXPANDED_NODE_ID = 18,
    STATUS_CODE = 19,
    QUALIFIED_NAME = 20,
    LOCALIZED_TEXT = 21,
    EXTENSION_OBJECT = 22,
    DATA_VALUE = 23,
    VARIANT = 24,
    DIAGNOSTIC_INFO = 25,
    COUNT = 26
  };

  constexpr Variant() noexcept = default;
  constexpr Variant(bool value) noexcept : data_{value} {}
  constexpr Variant(Int8 value) noexcept : data_{value} {}
  constexpr Variant(UInt8 value) noexcept : data_{value} {}
  constexpr Variant(Int16 value) noexcept : data_{value} {}
  constexpr Variant(UInt16 value) noexcept : data_{value} {}
  constexpr Variant(Int32 value) noexcept : data_{value} {}
  constexpr Variant(UInt32 value) noexcept : data_{value} {}
  constexpr Variant(Int64 value) noexcept : data_{value} {}
  constexpr Variant(UInt64 value) noexcept : data_{value} {}
  constexpr Variant(Float value) noexcept : data_{value} {}
  constexpr Variant(Double value) noexcept : data_{value} {}
  Variant(ByteString str) noexcept : data_{std::move(str)} {}
  Variant(String str) noexcept : data_{std::move(str)} {}
  Variant(QualifiedName value) noexcept : data_{std::move(value)} {}
  Variant(LocalizedText str) noexcept : data_{std::move(str)} {}
  constexpr Variant(DateTime value) noexcept : data_{value} {}
  constexpr Variant(Guid value) noexcept : data_{value} {}
  Variant(XmlElement value) noexcept : data_{std::move(value)} {}
  constexpr Variant(Status value) noexcept : data_{value} {}
  Variant(DiagnosticInfo value) noexcept : data_{std::move(value)} {}
  // Takes the nested value by shared pointer; both alternatives are recursive
  // through this class, so a null pointer is treated as an absent value by the
  // codecs rather than being representable inline.
  Variant(std::shared_ptr<const DataValue> value) noexcept
      : data_{std::move(value)} {}
  Variant(std::shared_ptr<const Variant> value) noexcept
      : data_{std::move(value)} {}
  Variant(const char* str) : data_{str ? String{str} : String{}} {}
  Variant(const char16_t* str)
      : data_{str ? LocalizedText{str} : LocalizedText{}} {}
  Variant(NodeId node_id) noexcept : data_{std::move(node_id)} {}
  Variant(ExpandedNodeId node_id) noexcept : data_{std::move(node_id)} {}
  Variant(ExtensionObject source) noexcept : data_{std::move(source)} {}
  // Constrained to the array alternatives `Data` actually has: see the note on
  // `Data`. An unconstrained form is viable for every std::vector<T> and so
  // silently captures overload resolution for unrelated vector types.
  template <class T>
    requires std::constructible_from<Data, std::vector<T> >
  Variant(std::vector<T> value) noexcept : data_{std::move(value)} {}

  Variant(const Variant& source) = default;
  Variant(Variant&& source) noexcept = default;

  ~Variant() { clear(); }

  void clear();

  constexpr bool is_null() const noexcept { return type() == EMPTY; }

  constexpr Type type() const noexcept;
  constexpr bool is_scalar() const noexcept;
  constexpr bool is_array() const noexcept { return !is_scalar(); }

  NodeId data_type_id() const;

  bool as_bool() const { return std::get<bool>(data_); }
  Int32 as_int32() const { return std::get<Int32>(data_); }
  UInt32 as_uint32() const { return std::get<UInt32>(data_); }
  Int64 as_int64() const { return std::get<Int64>(data_); }
  UInt64 as_uint64() const { return std::get<UInt64>(data_); }
  Double as_double() const { return std::get<Double>(data_); }
  const String& as_string() const { return std::get<String>(data_); }
  const LocalizedText& as_localized_text() const {
    return std::get<LocalizedText>(data_);
  }
  const NodeId& as_node_id() const { return std::get<NodeId>(data_); }

  template <class T>
  constexpr const T& get() const {
    return std::get<T>(data_);
  }
  template <class T>
  constexpr T& get() {
    return std::get<T>(data_);
  }

  bool get(bool& bool_value) const;
  bool get(Int8& value) const { return get_int<Int8>(value); }
  bool get(UInt8& value) const { return get_int<UInt8>(value); }
  bool get(Int16& value) const { return get_int<Int16>(value); }
  bool get(UInt16& value) const { return get_int<UInt16>(value); }
  bool get(Int32& value) const { return get_int<Int32>(value); }
  bool get(UInt32& value) const { return get_int<UInt32>(value); }
  bool get(Int64& value) const;
  bool get(UInt64& value) const { return get_int<UInt64>(value); }
  bool get(Double& value) const;
  bool get(String& value) const;
  bool get(QualifiedName& value) const;
  bool get(LocalizedText& value) const;
  bool get(NodeId& value) const;

  template <class T>
  bool get(T& value) const;

  template <class T>
  T get_or(T or_value) const;

  template <class T>
  constexpr T* get_if() noexcept;

  template <class T>
  constexpr const T* get_if() const noexcept;

  Variant& operator=(const Variant& source) = default;
  Variant& operator=(Variant&& source) = default;

  constexpr bool operator==(const Variant& other) const noexcept;
  constexpr bool operator!=(const Variant& other) const noexcept {
    return !operator==(other);
  }

  bool ChangeType(Variant::Type new_type);
  template <typename T>
  bool ChangeTypeTo();

  void Dump(std::ostream& stream) const;

  // The words a bool renders as in its `LocalizedText`/`std::u16string`
  // form. Invariant on purpose: opcuapp is a standalone protocol library and
  // carries no operator-facing wording, so translating a bool for display is
  // the application's job, done on the value rather than on this text.
  static constexpr std::u16string_view kTrueString = u"true";
  static constexpr std::u16string_view kFalseString = u"false";

 private:
  template <class T>
  constexpr bool get_int(T& value) const;

  template <class String>
  bool ToStringHelper(String& string_value) const;

  Data data_;
};

inline constexpr Variant::Type Variant::type() const noexcept {
  if (data_.index() < static_cast<size_t>(Type::COUNT))
    return static_cast<Type>(data_.index());
  else
    return static_cast<Type>(data_.index() - static_cast<size_t>(Type::COUNT));
}

inline constexpr bool Variant::is_scalar() const noexcept {
  return data_.index() < static_cast<size_t>(Type::COUNT);
}

inline constexpr bool Variant::operator==(const Variant& other) const noexcept {
  // A scalar Double compares within an epsilon, against any number. Arrays
  // compare element for element: type() names an array's element type too, and
  // get(double) fails on any array, so taking this path for a Double array
  // made two equal arrays unequal.
  if (is_scalar() && other.is_scalar() &&
      (type() == Type::DOUBLE || other.type() == DOUBLE)) {
    double a = 0.0, b = 0.0;
    return get(a) && other.get(b) &&
           std::abs(a - b) < std::numeric_limits<double>::epsilon();
  }

  return data_ == other.data_;
}

template <class T>
inline bool Variant::ChangeTypeTo() {
  T value;
  if (!get(value))
    return false;
  data_ = std::move(value);
  return true;
}

template <class T>
inline bool Variant::get(T& value) const {
  auto* ptr = get_if<T>();
  if (!ptr)
    return false;
  value = *ptr;
  return true;
}

template <class T>
inline constexpr bool Variant::get_int(T& value) const {
  Int64 int64_value;
  if (!get(int64_value))
    return false;

  value = static_cast<T>(int64_value);
  return static_cast<Int64>(value) == int64_value;
}

template <class T>
inline constexpr T* Variant::get_if() noexcept {
  return std::get_if<T>(&data_);
}

template <class T>
inline constexpr const T* Variant::get_if() const noexcept {
  return std::get_if<T>(&data_);
}

template <class T>
inline T Variant::get_or(T or_value) const {
  auto result = std::move(or_value);
  get(result);
  return result;
}

NodeId ToNodeId(Variant::Type type);

std::string ToString(opcua::Variant::Type type);

std::string ToString(const opcua::Variant& value);
std::u16string ToString16(const opcua::Variant& value);

inline std::ostream& operator<<(std::ostream& stream, const Variant& v) {
  v.Dump(stream);
  return stream;
}

inline std::ostream& operator<<(std::ostream& stream, Variant::Type type) {
  return stream << ToString(type);
}

}  // namespace opcua
