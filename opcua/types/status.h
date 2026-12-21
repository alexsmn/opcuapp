#pragma once

#include <cstdint>
#include <ostream>
#include <string>

namespace opcua {

// Severity field of a StatusCode (Good, Uncertain, Bad, or Reserved), held in
// the two most significant bits of the code. OPC UA Part 4 §7.38 StatusCode,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38
enum class StatusSeverity {
  // Indicates that the operation was successful and the associated results may
  // be used.
  Good = 0,

  // Indicates that the operation was partially successful and that associated
  // results might not be suitable for some purposes.
  Uncertain = 1,

  // Indicates that the operation failed and any associated results cannot be
  // used.
  Bad = 2,

  // Reserved for future use. All Clients should treat a StatusCode with this
  // severity as Bad.
  Reserved = 3
};

// Built-in OPC UA StatusCode: a numeric code describing the result of an
// operation. The constants below mix standard codes with
// opcuapp/vendor-specific ones. OPC UA Part 4 §7.38 StatusCode,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38
enum class StatusCode : unsigned {
  Good = static_cast<unsigned>(StatusSeverity::Good),
  Good_Pending = Good | 1,  // Async operation started
  Good_Sporadic = Good | 2,
  Good_Backup = Good | 3,     // Uncertain_SubNormal
  Good_Manual = Good | 4,     // Good_LocalOverride
  Good_Simulated = Good | 5,  // Good_LocalOverride
  Uncertain = static_cast<unsigned>(StatusSeverity::Uncertain) << 14,
  Uncertain_DeviceFlag = Uncertain | 1,
  Uncertain_Misconfigured = Uncertain | 2,
  Uncertain_Disconnected = Uncertain | 3,
  Uncertain_NotUpdated = Uncertain | 4,
  // Lock command was not changed state, because object is already
  // locked/unlocked.
  Uncertain_StateWasNotChanged = Uncertain | 5,
  Bad = static_cast<unsigned>(StatusSeverity::Bad) << 14,
  // Bad codes with a standard OPC UA equivalent carry the standard name and
  // SubCode (OPC UA Part 6 Annex A / Opc.Ua.StatusCodes.csv,
  // https://files.opcfoundation.org/schemas/UA/1.04/Opc.Ua.StatusCodes.csv);
  // `Status` shifts the enumerator left by 16, so `Bad_Foo` goes on the wire
  // as exactly the standard `BadFoo` code. Codes with no standard equivalent
  // keep their vendor names and live in the vendor-extension SubCode range
  // 0x2000+, which the standard does not define — spec-conforming clients
  // fall back to the severity bits instead of misreading them as unrelated
  // standard codes.
  Bad_IdentityTokenRejected = Bad | 0x21,
  Bad_UserIsAlreadyLoggedOn = Bad | 0x2005,
  Bad_ProtocolVersionUnsupported = Bad | 0xBE,
  // Another command is already executing on the object.
  Bad_ResourceUnavailable = Bad | 0x04,
  Bad_NodeIdUnknown = Bad | 0x34,
  Bad_WrongDeviceId = Bad | 0x2006,
  // Trying to perform command on disconnected object.
  Bad_NoCommunication = Bad | 0x31,
  // The session was terminated because the same user reconnected.
  Bad_SessionClosed = Bad | 0x26,
  Bad_Timeout = Bad | 0x0A,
  Bad_CantDeleteDependentNode = Bad | 0x2001,
  Bad_Shutdown = Bad | 0x0C,
  Bad_MethodInvalid = Bad | 0x75,
  Bad_CantDeleteOwnUser = Bad | 0x2007,
  Bad_NodeIdExists = Bad | 0x5E,
  Bad_UnsupportedFileVersion = Bad | 0x2002,
  Bad_TypeDefinitionInvalid = Bad | 0x63,
  Bad_ParentNodeIdInvalid = Bad | 0x5B,
  Bad_SessionIdInvalid = Bad | 0x25,
  Bad_SubscriptionIdInvalid = Bad | 0x28,
  Bad_ContinuationPointInvalid = Bad | 0x4A,
  Bad_Iec60870UnknownType = Bad | 0x2010,
  Bad_Iec60870UnknownCot = Bad | 0x2011,
  Bad_Iec60870UnknownDevice = Bad | 0x2012,
  Bad_Iec60870UnknownAddress = Bad | 0x2013,
  Bad_Iec60870UnknownError = Bad | 0x2014,
  Bad_InvalidArgument = Bad | 0xAB,
  // A string value could not be parsed into the attribute type.
  Bad_TypeMismatch = Bad | 0x74,
  // A supplied string exceeds the maximum accepted length.
  Bad_OutOfRange = Bad | 0x3C,
  Bad_WrongPropertyId = Bad | 0x2008,
  Bad_ReferenceTypeIdInvalid = Bad | 0x4C,
  Bad_NodeClassInvalid = Bad | 0x5F,
  Bad_AttributeIdInvalid = Bad | 0x35,
  Bad_Iec61850Error = Bad | 0x2015,
  Bad_NothingToDo = Bad | 0x0F,
  Bad_BrowseNameInvalid = Bad | 0x60,
  // The browse name is not unique among the parent's children
  // (BadBrowseNameDuplicated, wire 0x80610000) — OPC UA Part 4 §5.8.2.4
  // StatusCodes, Table 24 AddNodes Operation Level Result Codes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.8.2
  Bad_BrowseNameDuplicated = Bad | 0x61,
  Bad_TargetNodeIdInvalid = Bad | 0x65,
  Bad_MonitoredItemIdInvalid = Bad | 0x42,
  Bad_MessageNotAvailable = Bad | 0x7B,
  // The ActivateSession clientSignature did not verify against the client
  // application instance certificate (OPC UA Part 4 §5.7.3 ActivateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3).
  Bad_ApplicationSignatureInvalid = Bad | 0x58,
  // The request contained more operations than the server permits (the
  // OperationLimits exposed in the address space, OPC UA Part 4 §5.10).
  Bad_TooManyOperations = Bad | 0x10,
  // CreateMonitoredItems requested more items than MaxMonitoredItemsPerCall.
  Bad_TooManyMonitoredItems = Bad | 0xDB,
  // The server has reached its maximum number of sessions (BadTooManySessions,
  // wire 0x80560000) — OPC UA Part 4 §5.7.2.3 Service results (CreateSession),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2.3
  Bad_TooManySessions = Bad | 0x56,
  // A re-activation of a live session presented a different user identity,
  // and this server does not change the user of a session
  // (BadIdentityChangeNotSupported, wire 0x80C60000) — OPC UA Part 4 §5.7.3.3
  // Service results (ActivateSession),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3.3
  Bad_IdentityChangeNotSupported = Bad | 0xC6,
  // The server has reached its maximum number of subscriptions
  // (BadTooManySubscriptions, wire 0x80770000) — OPC UA Part 4 §5.14.2.3
  // Service results (CreateSubscription),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.2.3
  Bad_TooManySubscriptions = Bad | 0x77,
  // The server has reached the maximum number of queued Publish requests
  // (BadTooManyPublishRequests, wire 0x80780000) — OPC UA Part 4 §5.14.5.1
  // Publish Description,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.5.1
  Bad_TooManyPublishRequests = Bad | 0x78,
  // Method-call argument faults (BadArgumentsMissing 0x80760000,
  // BadTooManyArguments 0x80E50000), and BadInternalError 0x80020000
  // — OPC UA Part 4 §5.12.2.4 StatusCodes (Table 61, Call Operation Level
  // Result Codes),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.12.2.4 (values:
  // https://raw.githubusercontent.com/OPCFoundation/UA-Nodeset/latest/Schema/StatusCode.csv,
  // verified 2026-12-20).
  Bad_ArgumentsMissing = Bad | 0x76,
  Bad_TooManyArguments = Bad | 0xE5,
  Bad_InternalError = Bad | 0x02,
  // The host name the client dialled is not in the server certificate's SAN
  // (BadCertificateHostNameInvalid, wire 0x80160000) — OPC UA Part 4 §6.1.3
  // Determining if a Certificate is trusted,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/6.1.3
  Bad_CertificateHostNameInvalid = Bad | 0x16,
  // The ApplicationDescription's applicationUri is not the certificate's SAN
  // URI (BadCertificateUriInvalid, wire 0x80170000) — OPC UA Part 4 §6.1.3.
  Bad_CertificateUriInvalid = Bad | 0x17,
  // The certificate is not trusted (BadCertificateUntrusted, wire
  // 0x801A0000) — OPC UA Part 4 §6.1.3.
  Bad_CertificateUntrusted = Bad | 0x1A,
  // Undecodable (BadCertificateInvalid, 0x80120000) and outside its validity
  // period (BadCertificateTimeInvalid, 0x80140000) — OPC UA Part 4 §6.1.3.
  Bad_CertificateInvalid = Bad | 0x12,
  // The operation is not permitted over the current secure channel
  // (BadSecurityModeInsufficient, wire 0x80E60000): a session service on an
  // unsecured channel that serves discovery only — OPC UA Part 4 §5.5.1.
  Bad_SecurityModeInsufficient = Bad | 0xE6,
  Bad_CertificateTimeInvalid = Bad | 0x14,
  // A Publish acknowledgement referenced a sequence number the server does not
  // hold (unknown or already acknowledged) — OPC UA Part 4 §5.14.5 Publish,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.5
  Bad_SequenceNumberUnknown = Bad | 0x7A,
  // A secured chunk's SequenceNumber did not follow the previous one: a
  // replayed, dropped or reordered chunk (BadSequenceNumberInvalid, wire
  // 0x80880000) — OPC UA Part 6 §6.7.2.4 Sequence Header,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/6.7.2.4
  Bad_SequenceNumberInvalid = Bad | 0x88,
  // A ReverseHello named a Server or an EndpointUrl the Client does not
  // recognise, or one over 4096 bytes (BadTcpEndpointUrlInvalid, wire
  // 0x80830000) — OPC UA Part 6 §7.1.2.6 ReverseHello Message,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/7.1.2.6
  Bad_TcpEndpointUrlInvalid = Bad | 0x83,
  // The Client lacks the resources to keep a reverse-connect socket open
  // (BadServerTooBusy, wire 0x80EE0000) — OPC UA Part 6 §7.1.3 Establishing a
  // connection, Table 78,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/7.1.3
  Bad_ServerTooBusy = Bad | 0xEE,
  // The server has reached its maximum number of Browse continuation points and
  // cannot allocate another — OPC UA Part 4 §5.9.2 Browse,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.9.2
  Bad_NoContinuationPoints = Bad | 0x4B,
  // The TimestampsToReturn enumeration of a Read/HistoryRead is out of range —
  // OPC UA Part 4 §7.39 TimestampsToReturn,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.39
  Bad_TimestampsToReturnInvalid = Bad | 0x2B,
  // The Browse view (ViewDescription.viewId) is not known to the server —
  // OPC UA Part 4 §5.9.2 Browse,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.9.2
  Bad_ViewIdUnknown = Bad | 0x6B,
  // The HistoryRead details parameter is not valid (e.g. a raw read with no
  // time range and no continuation point) — OPC UA Part 11 §6.5
  // HistoryReadDetails parameters,
  // https://reference.opcfoundation.org/Core/Part11/v105/docs/6.5
  Bad_HistoryOperationInvalid = Bad | 0x71,
  // There is no subscription available for this session — OPC UA Part 4 §5.14.5
  // Publish, https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.5
  Bad_NoSubscription = Bad | 0x79,
  // The server does not support the requested service — OPC UA Part 4 §7.34
  // ServiceFault, https://reference.opcfoundation.org/Core/Part4/v105/docs/7.34
  Bad_ServiceUnsupported = Bad | 0x0B,
  // The user identity was authenticated but is not authorized for the
  // requested operation (BadUserAccessDenied) — OPC UA Part 4 §5.7.3,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.3. Distinct
  // from Bad_IdentityTokenRejected (BadIdentityTokenRejected), which means
  // the authentication itself failed.
  Bad_UserAccessDenied = Bad | 0x1F,
  // The requested operation is not supported by this implementation
  // (BadNotSupported) — OPC UA Part 4 §7.38.2 Common StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2
  Bad_NotSupported = Bad | 0x3D,
  // The server's license has expired: it stays up and keeps its endpoints open
  // but refuses service requests until the license is renewed
  // (BadLicenseExpired, wire 0x810E0000) — OPC UA Part 4 §7.38.2 Common
  // StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2
  Bad_LicenseExpired = Bad | 0x10E,
  // The server has the node but the underlying data source has not produced a
  // value for it yet, so the reported DataValue carries an empty Variant
  // (BadWaitingForInitialData, wire 0x80320000) — OPC UA Part 4 §7.38.2 Common
  // StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2
  Bad_WaitingForInitialData = Bad | 0x32,
  // The node's AccessLevel does not allow writing (BadNotWritable, wire
  // 0x803B0000) — OPC UA Part 4 §5.11.4.4 StatusCodes (Write),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.11.4.4
  Bad_NotWritable = Bad | 0x3B,
  // The encoded response exceeds a message size limit set by the client or the
  // server (BadResponseTooLarge, wire 0x80B90000). A server answers with this
  // ServiceFault rather than dropping the response — OPC UA Part 4 §5.3 Service
  // results, https://reference.opcfoundation.org/Core/Part4/v105/docs/5.3, and
  // §7.38.2 Common StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2
  Bad_ResponseTooLarge = Bad | 0xB9,
  // The object is closed, uninitialized or otherwise in the wrong state for
  // the operation (BadInvalidState, wire 0x80AF0000) — e.g. a FileType Read
  // on a file not opened for reading, OPC UA Part 20 §4.2.4 Read,
  // https://reference.opcfoundation.org/Core/Part20/v105/docs/4.2.4
  Bad_InvalidState = Bad | 0xAF,
  // The node cannot be read (BadNotReadable, wire 0x803A0000) — e.g. a
  // TemporaryFileTransferType that cannot generate a file for reading, OPC UA
  // Part 20 §4.4.3 GenerateFileForRead,
  // https://reference.opcfoundation.org/Core/Part20/v105/docs/4.4.3
  Bad_NotReadable = Bad | 0x3A,
  // The syntax of a NumericRange is invalid (BadIndexRangeInvalid, wire
  // 0x80360000); also answered for a valid range the server cannot write —
  // OPC UA Part 4 §7.27 NumericRange,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.27, and
  // §5.11.4.4 StatusCodes (Write),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.11.4.4
  Bad_IndexRangeInvalid = Bad | 0x36,
  // No data exists within the NumericRange (BadIndexRangeNoData, wire
  // 0x80370000) — OPC UA Part 4 §7.27 NumericRange,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.27
  Bad_IndexRangeNoData = Bad | 0x37,
  // The value written does not match the NumericRange
  // (BadIndexRangeDataMismatch, wire 0x80EA0000) — OPC UA Part 4 §5.11.4.4
  // StatusCodes (Write),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.11.4.4
  Bad_IndexRangeDataMismatch = Bad | 0xEA,
  // A monitoring filter cannot be used with the attribute specified
  // (BadFilterNotAllowed, wire 0x80450000) — OPC UA Part 4 §5.13.2.4
  // StatusCodes (CreateMonitoredItems),
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.13.2.4
  Bad_FilterNotAllowed = Bad | 0x45,
  // The deadband of a DataChangeFilter is invalid: a negative absolute
  // deadband, a percent outside 0..100, or a percent deadband on an item
  // without an EURange (BadDeadbandFilterInvalid, wire 0x808E0000) — OPC UA
  // Part 8 §7.2 PercentDeadband,
  // https://reference.opcfoundation.org/Core/Part8/v105/docs/7.2
  Bad_DeadbandFilterInvalid = Bad | 0x8E,
  // The server cannot perform the write as requested — here, a Write through
  // an IndexRange (BadWriteNotSupported, wire 0x80730000) — OPC UA Part 4
  // §5.11.4.2 Write Parameters,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.11.4.2
  Bad_WriteNotSupported = Bad | 0x73,
};

// Limit bits of a StatusCode, indicating whether the value is at a low/high
// limit or constant. OPC UA Part 4 §7.38 StatusCode,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38
enum class StatusLimit {
  // The value is free to change.
  None = 0,

  // The value is at the lower limit for the data source.
  Low = 1,

  // The value is at the higher limit for the data source.
  High = 2,

  // The value is constant and cannot change.
  Constant,
};

// The severity is the code's top two bits (bits 14-15 of the 16-bit code). The
// mask keeps a code carrying stray higher bits from yielding a "severity" that
// is none of the four.
inline constexpr StatusSeverity GetSeverity(StatusCode code) noexcept {
  return static_cast<StatusSeverity>((static_cast<unsigned>(code) >> 14) & 3u);
}

inline constexpr bool IsGood(StatusCode code) noexcept {
  return GetSeverity(code) == StatusSeverity::Good;
}

// Bad or Reserved: "All Clients should treat a StatusCode with this severity
// as Bad" (OPC UA Part 4 §7.38.1 General, Table 176 StatusCode bit assignments,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.1, verified
// 2026-11-23). A reserved-severity code arrives only from a peer; treating it
// as success would pass a malformed or future status as a usable result.
inline constexpr bool IsBad(StatusCode code) noexcept {
  return GetSeverity(code) >= StatusSeverity::Bad;
}

// The low 16 bits of a StatusCode (OPC UA Part 4 §7.38.1 General, Table 176
// StatusCode bit assignments and Table 177 DataValue InfoBits,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.1).
// `StatusCode` above holds only the high 16 bits, so a value that needs these
// carries them beside it (DataValue::status_info_bits).
//
// InfoType = DataValue (bits 10:11 = 01): the info bits qualify a data value.
inline constexpr std::uint16_t kStatusInfoTypeDataValue = 0x0400;
// Overflow (bit 7 of the DataValue InfoBits): "not every detected change has
// been returned since the Server's queue buffer for the MonitoredItem reached
// its limit and had to purge out data". Only meaningful with
// kStatusInfoTypeDataValue set.
inline constexpr std::uint16_t kStatusInfoBitOverflow = 0x0080;

// Wrapper around a full 32-bit OPC UA StatusCode, exposing its severity, limit
// bits, and the base StatusCode value. OPC UA Part 4 §7.38 StatusCode,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38
class Status {
 public:
  // Default-constructs to Good, matching the spec's default for a StatusCode
  // field. Needed so that Status can be an element of a decoded array.
  constexpr Status() noexcept : full_code_(0) {}

  constexpr Status(StatusCode code) noexcept
      : full_code_(static_cast<unsigned>(code) << 16) {}

  static Status FromFullCode(unsigned full_code);

  explicit constexpr operator bool() const noexcept { return !bad(); }
  constexpr bool operator!() const noexcept { return bad(); }

  constexpr StatusSeverity severity() const noexcept {
    return static_cast<StatusSeverity>(full_code_ >> 30);
  }

  constexpr bool good() const noexcept {
    return severity() == StatusSeverity::Good;
  }
  constexpr bool uncertain() const noexcept {
    return severity() == StatusSeverity::Uncertain;
  }
  // Bad or Reserved, as IsBad().
  constexpr bool bad() const noexcept {
    return severity() >= StatusSeverity::Bad;
  }

  StatusLimit limit() const noexcept {
    return static_cast<StatusLimit>(full_code_ & 3);
  }

  void set_limit(StatusLimit limit) noexcept {
    full_code_ &= ~3U;
    full_code_ |= static_cast<unsigned>(limit);
  }

  constexpr StatusCode code() const noexcept {
    return static_cast<StatusCode>(full_code_ >> 16);
  }

  constexpr unsigned full_code() const noexcept { return full_code_; }

  constexpr bool operator==(const Status& other) const noexcept {
    return full_code_ == other.full_code_;
  }

  constexpr bool operator!=(const Status& other) const noexcept {
    return !operator==(other);
  }

 private:
  unsigned full_code_;
};

const char* ToCString(opcua::StatusCode status_code);

std::string ToString(opcua::StatusCode status_code);
std::u16string ToString16(opcua::StatusCode status_code);

std::string ToString(const opcua::Status& status);
std::u16string ToString16(const opcua::Status& status);

inline std::ostream& operator<<(std::ostream& stream, StatusCode status_code) {
  return stream << ToString(status_code);
}

inline std::ostream& operator<<(std::ostream& stream, const Status& status) {
  return stream << ToString(status);
}

}  // namespace opcua
