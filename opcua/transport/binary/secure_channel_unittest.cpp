#include "opcua/transport/binary/secure_channel.h"

#include "opcua/base/test/awaitable_test.h"
#include "opcua/transport/binary/codec_utils.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string_view>

namespace opcua::binary {
namespace {

opcua::TestExecutor executor_;

std::vector<char> EncodeOpenRequestBody(
    std::uint32_t request_handle,
    SecurityTokenRequestType request_type = SecurityTokenRequestType::Issue,
    MessageSecurityMode security_mode = MessageSecurityMode::None,
    std::uint32_t requested_lifetime = 60000) {
  auto append_u8 = [](std::vector<char>& bytes, std::uint8_t value) {
    bytes.push_back(static_cast<char>(value));
  };
  auto append_u16 = [](std::vector<char>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xff));
    bytes.push_back(static_cast<char>((value >> 8) & 0xff));
  };
  auto append_u32 = [](std::vector<char>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xff));
    bytes.push_back(static_cast<char>((value >> 8) & 0xff));
    bytes.push_back(static_cast<char>((value >> 16) & 0xff));
    bytes.push_back(static_cast<char>((value >> 24) & 0xff));
  };
  auto append_i32 = [&](std::vector<char>& bytes, std::int32_t value) {
    append_u32(bytes, static_cast<std::uint32_t>(value));
  };
  auto append_i64 = [](std::vector<char>& bytes, std::int64_t value) {
    const auto raw = static_cast<std::uint64_t>(value);
    for (int i = 0; i < 8; ++i) {
      bytes.push_back(static_cast<char>((raw >> (8 * i)) & 0xff));
    }
  };
  auto append_string = [&](std::vector<char>& bytes, std::string_view value) {
    append_i32(bytes, static_cast<std::int32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
  };
  auto append_bytes = [&](std::vector<char>& bytes,
                          const opcua::ByteString& value) {
    append_i32(bytes, static_cast<std::int32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
  };
  // OPC UA Part 6 §5.2.2.9 Table 6: TwoByte NodeId is the encoding byte 0x00
  // followed by a one-byte identifier (a null NodeId is identifier 0).
  auto append_nodeid = [&](std::vector<char>& bytes, std::uint32_t id) {
    if (id <= 0xff) {
      append_u8(bytes, 0x00);
      append_u8(bytes, static_cast<std::uint8_t>(id));
    } else {
      append_u8(bytes, 0x01);
      append_u8(bytes, 0);
      append_u16(bytes, static_cast<std::uint16_t>(id));
    }
  };
  // OPC UA Part 6 §6.7: the chunk body is the TypeId NodeId followed directly
  // by the encoded message — no ExtensionObject encoding byte or length.
  auto append_message = [&](std::vector<char>& bytes, std::uint32_t type_id,
                            const std::vector<char>& payload) {
    append_nodeid(bytes, type_id);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
  };

  std::vector<char> payload;
  append_nodeid(payload, 0);
  append_i64(payload, 0);
  append_u32(payload, request_handle);
  append_u32(payload, 0);
  append_string(payload, "");
  append_u32(payload, 0);
  append_nodeid(payload, 0);
  append_u8(payload, 0x00);
  append_u32(payload, 0);
  append_u32(payload, static_cast<std::uint32_t>(request_type));
  append_u32(payload, static_cast<std::uint32_t>(security_mode));
  append_bytes(payload, {});
  append_u32(payload, requested_lifetime);

  std::vector<char> body;
  append_message(body, OpenSecureChannelRequest::kBinaryEncodingId, payload);
  return body;
}

std::vector<char> EncodeCloseRequestBody(std::uint32_t request_handle) {
  auto append_u8 = [](std::vector<char>& bytes, std::uint8_t value) {
    bytes.push_back(static_cast<char>(value));
  };
  auto append_u16 = [](std::vector<char>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xff));
    bytes.push_back(static_cast<char>((value >> 8) & 0xff));
  };
  auto append_u32 = [](std::vector<char>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xff));
    bytes.push_back(static_cast<char>((value >> 8) & 0xff));
    bytes.push_back(static_cast<char>((value >> 16) & 0xff));
    bytes.push_back(static_cast<char>((value >> 24) & 0xff));
  };
  auto append_i32 = [&](std::vector<char>& bytes, std::int32_t value) {
    append_u32(bytes, static_cast<std::uint32_t>(value));
  };
  auto append_i64 = [](std::vector<char>& bytes, std::int64_t value) {
    const auto raw = static_cast<std::uint64_t>(value);
    for (int i = 0; i < 8; ++i) {
      bytes.push_back(static_cast<char>((raw >> (8 * i)) & 0xff));
    }
  };
  auto append_string = [&](std::vector<char>& bytes, std::string_view value) {
    append_i32(bytes, static_cast<std::int32_t>(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
  };
  // OPC UA Part 6 §5.2.2.9 Table 6: TwoByte NodeId is the encoding byte 0x00
  // followed by a one-byte identifier (a null NodeId is identifier 0).
  auto append_nodeid = [&](std::vector<char>& bytes, std::uint32_t id) {
    if (id <= 0xff) {
      append_u8(bytes, 0x00);
      append_u8(bytes, static_cast<std::uint8_t>(id));
    } else {
      append_u8(bytes, 0x01);
      append_u8(bytes, 0);
      append_u16(bytes, static_cast<std::uint16_t>(id));
    }
  };
  // OPC UA Part 6 §6.7: the chunk body is the TypeId NodeId followed directly
  // by the encoded message — no ExtensionObject encoding byte or length.
  auto append_message = [&](std::vector<char>& bytes, std::uint32_t type_id,
                            const std::vector<char>& payload) {
    append_nodeid(bytes, type_id);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
  };

  std::vector<char> payload;
  append_nodeid(payload, 0);
  append_i64(payload, 0);
  append_u32(payload, request_handle);
  append_u32(payload, 0);
  append_string(payload, "");
  append_u32(payload, 0);
  append_nodeid(payload, 0);
  append_u8(payload, 0x00);

  std::vector<char> body;
  append_message(body, CloseSecureChannelRequest::kBinaryEncodingId, payload);
  return body;
}

TEST(SecureChannelTest, DecodesAndEncodesOpenRequestResponse) {
  const auto body = EncodeOpenRequestBody(77);
  const auto request = DecodeOpenSecureChannelRequestBody(body);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->request_header.request_handle, 77u);
  EXPECT_EQ(request->security_mode, MessageSecurityMode::None);

  const auto response_body = EncodeOpenSecureChannelResponseBody(
      {.response_header = {.request_handle = 77,
                           .service_result = opcua::StatusCode::Good},
       .server_protocol_version = 0,
       .security_token = {.channel_id = 91,
                          .token_id = 4,
                          .created_at = {},
                          .revised_lifetime = 60000},
       .server_nonce = {}});
  EXPECT_FALSE(response_body.empty());
}

TEST(SecureChannelTest, OpenRequestProducesOpenResponseFrame) {
  SecureChannel channel{91};
  const auto frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 8},
       .body = EncodeOpenRequestBody(55)});

  const auto result =
      opcua::WaitAwaitable(executor_, channel.HandleFrame(frame));
  ASSERT_TRUE(result.outbound_frame.has_value());
  EXPECT_FALSE(result.close_transport);
  EXPECT_TRUE(channel.opened());

  const auto response = DecodeSecureConversationMessage(*result.outbound_frame);
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->frame_header.message_type, MessageType::SecureOpen);
  EXPECT_EQ(response->secure_channel_id, 91u);
  EXPECT_EQ(response->sequence_header.request_id, 8u);
}

// Interop golden: the exact OPN frame a spec-conforming third-party client
// (e.g. open62541) sends for SecurityPolicy None — TwoByte null NodeIds carry
// their identifier byte (OPC UA Part 6 §5.2.2.9) and the body is the TypeId
// followed directly by the message, with no ExtensionObject wrapper (Part 6
// §6.7). Byte-for-byte, independent of this stack's encoders, so an
// opcuapp-to-opcuapp-only framing regression cannot pass unnoticed again.
TEST(SecureChannelTest, AcceptsSpecEncodedOpenRequestFromThirdPartyClient) {
  const std::string_view policy = kSecurityPolicyNone;
  std::vector<char> frame;
  auto u8 = [&](std::uint8_t v) { frame.push_back(static_cast<char>(v)); };
  auto u32 = [&](std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
      u8(static_cast<std::uint8_t>((v >> (8 * i)) & 0xff));
  };
  frame.insert(frame.end(), {'O', 'P', 'N', 'F'});
  u32(0);  // message size, patched below
  u32(0);  // secure channel id
  u32(static_cast<std::uint32_t>(policy.size()));
  frame.insert(frame.end(), policy.begin(), policy.end());
  u32(0xffffffff);  // sender certificate: null ByteString
  u32(0xffffffff);  // receiver certificate thumbprint: null ByteString
  u32(1);           // sequence number
  u32(1);           // request id
  frame.insert(frame.end(),
               {0x01, 0x00, static_cast<char>(0xbe), 0x01});  // TypeId i=446
  u8(0x00);  // authenticationToken: TwoByte null NodeId...
  u8(0x00);  // ...with its one-byte identifier
  for (int i = 0; i < 8; ++i)
    u8(0x00);       // timestamp
  u32(1);           // request handle
  u32(0);           // return diagnostics
  u32(0xffffffff);  // audit entry id: null String
  u32(0);           // timeout hint
  u8(0x00);         // additionalHeader: TwoByte null NodeId...
  u8(0x00);         // ...identifier byte...
  u8(0x00);         // ...and ExtensionObject encoding mask (no body)
  u32(0);           // client protocol version
  u32(0);           // request type: Issue
  u32(1);           // security mode: None
  u32(0xffffffff);  // client nonce: null ByteString
  u32(3600000);     // requested lifetime
  const auto size = static_cast<std::uint32_t>(frame.size());
  std::memcpy(frame.data() + 4, &size, sizeof(size));

  SecureChannel channel{33};
  const auto result =
      opcua::WaitAwaitable(executor_, channel.HandleFrame(frame));
  EXPECT_FALSE(result.close_transport);
  ASSERT_TRUE(result.outbound_frame.has_value());
  EXPECT_TRUE(channel.opened());

  const auto response = DecodeSecureConversationMessage(*result.outbound_frame);
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->frame_header.message_type, MessageType::SecureOpen);
  EXPECT_EQ(response->secure_channel_id, 33u);
  EXPECT_EQ(response->sequence_header.request_id, 1u);
}

TEST(SecureChannelTest, RejectsUnsupportedSecurityModeInOpen) {
  SecureChannel channel{19};
  const auto frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 2},
       .body = EncodeOpenRequestBody(12, SecurityTokenRequestType::Issue,
                                     MessageSecurityMode::Sign)});

  const auto result =
      opcua::WaitAwaitable(executor_, channel.HandleFrame(frame));
  ASSERT_TRUE(result.outbound_frame.has_value());
  EXPECT_FALSE(channel.opened());
}

TEST(SecureChannelTest, RoutesMessageBodyAfterOpen) {
  SecureChannel channel{7};
  const auto open_frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 4},
       .body = EncodeOpenRequestBody(44)});
  ASSERT_TRUE(opcua::WaitAwaitable(executor_, channel.HandleFrame(open_frame))
                  .outbound_frame.has_value());

  const std::vector<char> payload{'x', 'y', 'z'};
  const auto msg_frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureMessage,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 7,
       .symmetric_security_header =
           SymmetricSecurityHeader{.token_id = channel.token_id()},
       .sequence_header = {.sequence_number = 2, .request_id = 5},
       .body = payload});

  const auto result =
      opcua::WaitAwaitable(executor_, channel.HandleFrame(msg_frame));
  ASSERT_TRUE(result.service_payload.has_value());
  EXPECT_EQ(*result.service_payload, payload);
  ASSERT_TRUE(result.request_id.has_value());
  EXPECT_EQ(*result.request_id, 5u);

  const auto response_frame = channel.BuildServiceResponse(
      *result.request_id, std::vector<char>{'o', 'k'});
  const auto response = DecodeSecureConversationMessage(response_frame);
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->frame_header.message_type, MessageType::SecureMessage);
  EXPECT_EQ(response->sequence_header.request_id, 5u);
  EXPECT_EQ(response->body, (std::vector<char>{'o', 'k'}));
}

// Regression: the Renew response must advertise the token the server expects
// NEXT (OPC UA Part 4 §5.6.2 OpenSecureChannel, ChannelSecurityToken) — it used
// to encode the superseded id (rotation happened after building the response),
// so a client adopting the advertised token was dropped on its next MSG. In
// deployment this killed every SecurityPolicy-None inter-tier session at each
// renewal and surfaced as the aggregating proxy's periodic downstream flaps.
// The previous token also stays accepted during the switchover (Part 6 §6.7.4).
TEST(SecureChannelTest, RenewAdvertisesUsableTokenAndKeepsPreviousValid) {
  SecureChannel channel{21};
  auto open = [&](std::uint32_t request_handle, SecurityTokenRequestType type,
                  std::uint32_t sequence, std::uint32_t request_id) {
    return EncodeSecureConversationMessage(
        {.frame_header = {.message_type = MessageType::SecureOpen,
                          .chunk_type = 'F',
                          .message_size = 0},
         .secure_channel_id =
             type == SecurityTokenRequestType::Renew ? 21u : 0u,
         .asymmetric_security_header =
             AsymmetricSecurityHeader{
                 .security_policy_uri = std::string{kSecurityPolicyNone},
                 .sender_certificate = {},
                 .receiver_certificate_thumbprint = {},
             },
         .sequence_header = {.sequence_number = sequence,
                             .request_id = request_id},
         .body = EncodeOpenRequestBody(request_handle, type,
                                       MessageSecurityMode::None)});
  };

  ASSERT_TRUE(opcua::WaitAwaitable(
                  executor_,
                  channel.HandleFrame(open(1, SecurityTokenRequestType::Issue,
                                           /*sequence=*/1, /*request_id=*/1)))
                  .outbound_frame.has_value());
  const std::uint32_t issued_token_id = channel.token_id();

  const auto renew_result = opcua::WaitAwaitable(
      executor_, channel.HandleFrame(open(2, SecurityTokenRequestType::Renew,
                                          /*sequence=*/2, /*request_id=*/2)));
  ASSERT_TRUE(renew_result.outbound_frame.has_value());
  EXPECT_FALSE(renew_result.close_transport);

  const auto renew_response =
      DecodeSecureConversationMessage(*renew_result.outbound_frame);
  ASSERT_TRUE(renew_response.has_value());
  const auto renew_body =
      DecodeOpenSecureChannelResponseBody(renew_response->body);
  ASSERT_TRUE(renew_body.has_value());
  // The advertised token is the one the server now expects.
  EXPECT_EQ(renew_body->security_token.token_id, channel.token_id());
  EXPECT_NE(renew_body->security_token.token_id, issued_token_id);

  auto message_with_token = [&](std::uint32_t token_id, std::uint32_t sequence,
                                std::uint32_t request_id) {
    return EncodeSecureConversationMessage(
        {.frame_header = {.message_type = MessageType::SecureMessage,
                          .chunk_type = 'F',
                          .message_size = 0},
         .secure_channel_id = 21,
         .symmetric_security_header =
             SymmetricSecurityHeader{.token_id = token_id},
         .sequence_header = {.sequence_number = sequence,
                             .request_id = request_id},
         .body = std::vector<char>{'m'}});
  };

  // An MSG with the advertised (renewed) token must be routed, not dropped.
  const auto renewed_msg = opcua::WaitAwaitable(
      executor_, channel.HandleFrame(message_with_token(
                     renew_body->security_token.token_id, /*sequence=*/3,
                     /*request_id=*/3)));
  EXPECT_FALSE(renewed_msg.close_transport);
  EXPECT_TRUE(renewed_msg.service_payload.has_value());

  // A straggler still secured with the superseded token stays accepted.
  const auto straggler_msg = opcua::WaitAwaitable(
      executor_, channel.HandleFrame(message_with_token(
                     issued_token_id, /*sequence=*/4, /*request_id=*/4)));
  EXPECT_FALSE(straggler_msg.close_transport);
  EXPECT_TRUE(straggler_msg.service_payload.has_value());

  // A token never issued is still rejected.
  const auto bogus_msg = opcua::WaitAwaitable(
      executor_, channel.HandleFrame(message_with_token(channel.token_id() + 7,
                                                        /*sequence=*/5,
                                                        /*request_id=*/5)));
  EXPECT_TRUE(bogus_msg.close_transport);
  // And says which check it failed, so the transport's one close line can
  // tell a stale token from a bad signature (backlog 647).
  EXPECT_EQ(bogus_msg.close_reason, "token id was never issued");
}

TEST(SecureChannelTest, OpenRequestBodyRoundTrips) {
  const OpenSecureChannelRequest request{
      .request_header = {.request_handle = 123,
                         .return_diagnostics = 0,
                         .audit_entry_id = {},
                         .timeout_hint = 0},
      .client_protocol_version = 0,
      .request_type = SecurityTokenRequestType::Renew,
      .security_mode = MessageSecurityMode::None,
      .client_nonce = opcua::ByteString{'a', 'b', 'c', 'd'},
      .requested_lifetime = 90000,
  };
  const auto body = EncodeOpenSecureChannelRequestBody(request);
  const auto decoded = DecodeOpenSecureChannelRequestBody(body);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->request_header.request_handle, 123u);
  EXPECT_EQ(decoded->request_type, SecurityTokenRequestType::Renew);
  EXPECT_EQ(decoded->security_mode, MessageSecurityMode::None);
  EXPECT_EQ(decoded->client_nonce, request.client_nonce);
  EXPECT_EQ(decoded->requested_lifetime, 90000u);
}

TEST(SecureChannelTest, OpenResponseBodyRoundTrips) {
  const auto created_at = opcua::DateTime::FromDeltaSinceWindowsEpoch(
      opcua::Duration::FromMicroseconds(1234567));
  const OpenSecureChannelResponse response{
      .response_header = {.request_handle = 77,
                          .service_result = opcua::StatusCode::Good},
      .server_protocol_version = 0,
      .security_token = {.channel_id = 91,
                         .token_id = 4,
                         .created_at = created_at,
                         .revised_lifetime = 60000},
      .server_nonce = opcua::ByteString{'x', 'y'},
  };
  const auto body = EncodeOpenSecureChannelResponseBody(response);
  const auto decoded = DecodeOpenSecureChannelResponseBody(body);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->response_header.request_handle, 77u);
  EXPECT_TRUE(decoded->response_header.service_result.good());
  EXPECT_EQ(decoded->security_token.channel_id, 91u);
  EXPECT_EQ(decoded->security_token.token_id, 4u);
  EXPECT_EQ(decoded->security_token.created_at, created_at);
  EXPECT_EQ(decoded->security_token.revised_lifetime, 60000u);
  EXPECT_EQ(decoded->server_nonce, response.server_nonce);
}

TEST(SecureChannelTest, CloseRequestBodyRoundTrips) {
  const CloseSecureChannelRequest request{
      .request_header = {.request_handle = 321},
  };
  const auto body = EncodeCloseSecureChannelRequestBody(request);
  const auto decoded = DecodeCloseSecureChannelRequestBody(body);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->request_header.request_handle, 321u);
}

// A client can build the same OpenSecureChannel request body that the
// existing server-side SecureChannel already accepts end-to-end
// (wrapped in a SecureOpen frame). This wires up the new client encoder
// against the existing server handler without standing up a transport.
TEST(SecureChannelTest, ClientOpenRequestAcceptedByServerChannel) {
  const OpenSecureChannelRequest client_request{
      .request_header = {.request_handle = 42},
      .client_protocol_version = 0,
      .request_type = SecurityTokenRequestType::Issue,
      .security_mode = MessageSecurityMode::None,
      .client_nonce = {},
      .requested_lifetime = 60000,
  };
  const auto body = EncodeOpenSecureChannelRequestBody(client_request);
  SecureChannel server_channel{123};
  const auto frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 7},
       .body = body});

  const auto result =
      opcua::WaitAwaitable(executor_, server_channel.HandleFrame(frame));
  ASSERT_TRUE(result.outbound_frame.has_value());
  EXPECT_FALSE(result.close_transport);
  EXPECT_TRUE(server_channel.opened());

  // The server produces a valid OpenSecureChannelResponse body that the
  // client-side decoder consumes.
  const auto response_message =
      DecodeSecureConversationMessage(*result.outbound_frame);
  ASSERT_TRUE(response_message.has_value());
  const auto response_body =
      DecodeOpenSecureChannelResponseBody(response_message->body);
  ASSERT_TRUE(response_body.has_value());
  EXPECT_EQ(response_body->response_header.request_handle, 42u);
  EXPECT_TRUE(response_body->response_header.service_result.good());
  EXPECT_EQ(response_body->security_token.channel_id, 123u);
  EXPECT_EQ(response_body->security_token.token_id, server_channel.token_id());
}

TEST(SecureChannelTest, CloseRequestClosesTransport) {
  SecureChannel channel{11};
  const auto open_frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 1},
       .body = EncodeOpenRequestBody(1)});
  ASSERT_TRUE(opcua::WaitAwaitable(executor_, channel.HandleFrame(open_frame))
                  .outbound_frame.has_value());

  const auto close_frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureClose,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 11,
       .symmetric_security_header =
           SymmetricSecurityHeader{.token_id = channel.token_id()},
       .sequence_header = {.sequence_number = 2, .request_id = 2},
       .body = EncodeCloseRequestBody(2)});

  const auto result =
      opcua::WaitAwaitable(executor_, channel.HandleFrame(close_frame));
  EXPECT_TRUE(result.close_transport);
}

TEST(SecureChannelTest, DecodeOpenResponseRejectsTruncatedPayload) {
  // A well-formed body wraps the response payload in an ExtensionObject with
  // type_id = OpenSecureChannelResponse::kBinaryEncodingId. Truncating past
  // the wrapper should yield std::nullopt, not garbage.
  auto body = EncodeOpenSecureChannelResponseBody(
      {.response_header = {.request_handle = 1,
                           .service_result = opcua::StatusCode::Good},
       .server_protocol_version = 0,
       .security_token = {.channel_id = 1,
                          .token_id = 1,
                          .created_at = {},
                          .revised_lifetime = 60000},
       .server_nonce = {}});
  ASSERT_GT(body.size(), 16u);
  body.resize(body.size() - 4);
  const auto decoded = DecodeOpenSecureChannelResponseBody(body);
  EXPECT_FALSE(decoded.has_value());
}

TEST(SecureChannelTest, DecodeOpenResponseRejectsWrongExtensionTypeId) {
  // Hand-roll a body whose extension object has a bogus type id and confirm
  // the decoder refuses it rather than treating arbitrary bytes as a
  // response payload.
  std::vector<char> body;
  Encoder encoder{body};
  encoder.Encode(opcua::NodeId{/*numeric id*/ 9999});  // wrong type id
  encoder.Encode(std::uint8_t{0x01});                  // ByteString encoding
  encoder.Encode(std::int32_t{0});                     // empty payload
  EXPECT_FALSE(DecodeOpenSecureChannelResponseBody(body).has_value());
}

// A rejected OpenSecureChannel reaches the client as the *exact* code the
// server chose, not merely as "something bad". The hand-written response-header
// encoder this codec replaced wrote `service_result.good() ? 0 : 0x80000000`,
// so every rejection collapsed to a generic Bad and the client could not tell
// an unsupported protocol version from any other refusal (OPC UA Part 4 §7.34
// ResponseHeader,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.34).
TEST(SecureChannelTest, OpenResponseRoundTripPreservesBadStatus) {
  auto round_trip = [](Status service_result) {
    const OpenSecureChannelResponse response{
        .response_header = {.request_handle = 11,
                            .service_result = service_result},
        .server_protocol_version = 0,
        .security_token = {.channel_id = 5,
                           .token_id = 1,
                           .created_at = {},
                           .revised_lifetime = 0},
        .server_nonce = {},
    };
    return DecodeOpenSecureChannelResponseBody(
        EncodeOpenSecureChannelResponseBody(response));
  };

  const auto generic = round_trip(opcua::StatusCode::Bad);
  ASSERT_TRUE(generic.has_value());
  EXPECT_EQ(generic->response_header.request_handle, 11u);
  EXPECT_TRUE(generic->response_header.service_result.bad());

  const auto specific =
      round_trip(opcua::StatusCode::Bad_ProtocolVersionUnsupported);
  ASSERT_TRUE(specific.has_value());
  EXPECT_EQ(specific->response_header.service_result,
            Status{opcua::StatusCode::Bad_ProtocolVersionUnsupported});
}

TEST(SecureChannelTest, DecodeCloseRequestRejectsWrongExtensionTypeId) {
  std::vector<char> body;
  Encoder encoder{body};
  encoder.Encode(opcua::NodeId{/*numeric id*/ 12345});
  encoder.Encode(std::uint8_t{0x01});
  encoder.Encode(std::int32_t{0});
  EXPECT_FALSE(DecodeCloseSecureChannelRequestBody(body).has_value());
}

// Opens a SecurityPolicy=None channel so BuildServiceResponse can be driven.
void OpenNoneChannel(SecureChannel& channel) {
  const auto open_frame = EncodeSecureConversationMessage(
      {.frame_header = {.message_type = MessageType::SecureOpen,
                        .chunk_type = 'F',
                        .message_size = 0},
       .secure_channel_id = 0,
       .asymmetric_security_header =
           AsymmetricSecurityHeader{
               .security_policy_uri = std::string{kSecurityPolicyNone},
               .sender_certificate = {},
               .receiver_certificate_thumbprint = {},
           },
       .sequence_header = {.sequence_number = 1, .request_id = 4},
       .body = EncodeOpenRequestBody(44)});
  ASSERT_TRUE(opcua::WaitAwaitable(executor_, channel.HandleFrame(open_frame))
                  .outbound_frame.has_value());
}

// Splits a concatenation of MessageChunks back into decoded chunks.
std::vector<SecureConversationMessage> SplitChunks(
    const std::vector<char>& bytes) {
  std::vector<SecureConversationMessage> chunks;
  std::size_t offset = 0;
  while (offset + 8 <= bytes.size()) {
    std::uint32_t size = 0;
    std::memcpy(&size, bytes.data() + offset + 4, sizeof(size));
    if (size < 8 || offset + size > bytes.size())
      break;
    const std::vector<char> frame{
        bytes.begin() + static_cast<std::ptrdiff_t>(offset),
        bytes.begin() + static_cast<std::ptrdiff_t>(offset + size)};
    auto message = DecodeSecureConversationMessage(frame);
    if (!message.has_value())
      break;
    chunks.push_back(std::move(*message));
    offset += size;
  }
  EXPECT_EQ(offset, bytes.size()) << "trailing bytes after the last chunk";
  return chunks;
}

std::vector<char> PatternBody(std::size_t size) {
  std::vector<char> body(size);
  for (std::size_t i = 0; i < size; ++i)
    body[i] = static_cast<char>(i * 31 + 7);
  return body;
}

// OPC UA Part 6 §6.7.2.5.1 / §7.1.2.3: a response larger than the client's
// ReceiveBufferSize goes out as 'C' chunks and a final 'F', none larger than
// that size, with consecutive sequence numbers and one request id, and the
// bodies concatenate back to the response (backlog 824).
TEST(SecureChannelTest, SplitsAResponseIntoChunksTheClientCanReceive) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);
  channel.SetOutboundLimits({.max_chunk_size = 8192});

  const auto body = PatternBody(20000);
  const auto bytes = channel.BuildServiceResponse(9, body);
  const auto chunks = SplitChunks(bytes);

  ASSERT_EQ(chunks.size(), 3u);
  EXPECT_EQ(chunks[0].frame_header.chunk_type, 'C');
  EXPECT_EQ(chunks[1].frame_header.chunk_type, 'C');
  EXPECT_EQ(chunks[2].frame_header.chunk_type, 'F');
  std::vector<char> reassembled;
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    EXPECT_LE(chunks[i].frame_header.message_size, 8192u);
    EXPECT_EQ(chunks[i].sequence_header.request_id, 9u);
    EXPECT_EQ(chunks[i].sequence_header.sequence_number,
              chunks[0].sequence_header.sequence_number + i);
    reassembled.insert(reassembled.end(), chunks[i].body.begin(),
                       chunks[i].body.end());
  }
  // The intermediate chunks are filled to the limit.
  EXPECT_EQ(chunks[0].frame_header.message_size, 8192u);
  EXPECT_EQ(reassembled, body);
}

TEST(SecureChannelTest, AResponseThatFitsIsOneFinalChunk) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);
  channel.SetOutboundLimits({.max_chunk_size = 8192});

  const auto body = PatternBody(8192 - 24);
  const auto chunks = SplitChunks(channel.BuildServiceResponse(9, body));
  ASSERT_EQ(chunks.size(), 1u);
  EXPECT_EQ(chunks[0].frame_header.chunk_type, 'F');
  EXPECT_EQ(chunks[0].frame_header.message_size, 8192u);
  EXPECT_EQ(chunks[0].body, body);
}

// A Hello below the 8192-byte minimum of Part 6 §7.1.2.3 is clamped, so the
// body capacity can never reach zero.
TEST(SecureChannelTest, ATinyReceiveBufferIsClampedToTheMinimumChunk) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);
  channel.SetOutboundLimits({.max_chunk_size = 16});

  const auto chunks =
      SplitChunks(channel.BuildServiceResponse(9, PatternBody(10000)));
  ASSERT_EQ(chunks.size(), 2u);
  EXPECT_EQ(chunks[0].frame_header.message_size, SecureChannel::kMinChunkSize);
}

// Status a single abort chunk carries (Part 6 §6.7.3, Table 63).
std::uint32_t AbortError(const SecureConversationMessage& chunk) {
  std::uint32_t error = 0;
  EXPECT_GE(chunk.body.size(), sizeof(error));
  if (chunk.body.size() >= sizeof(error))
    std::memcpy(&error, chunk.body.data(), sizeof(error));
  return error;
}

// Part 6 §7.1.2.3 MaxMessageSize: a response over the client's limit is
// replaced by one 'A' abort chunk carrying Bad_ResponseTooLarge, and nothing
// of the response is sent.
TEST(SecureChannelTest, AResponseOverMaxMessageSizeIsAborted) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);
  channel.SetOutboundLimits(
      {.max_chunk_size = 8192, .max_message_size = 10000});

  const auto chunks =
      SplitChunks(channel.BuildServiceResponse(9, PatternBody(10001)));
  ASSERT_EQ(chunks.size(), 1u);
  EXPECT_EQ(chunks[0].frame_header.chunk_type, 'A');
  EXPECT_EQ(chunks[0].sequence_header.request_id, 9u);
  EXPECT_EQ(AbortError(chunks[0]),
            Status{StatusCode::Bad_ResponseTooLarge}.full_code());

  // A body exactly at the limit is still sent.
  const auto fits =
      SplitChunks(channel.BuildServiceResponse(10, PatternBody(10000)));
  ASSERT_EQ(fits.size(), 2u);
  EXPECT_EQ(fits.back().frame_header.chunk_type, 'F');
}

// Part 6 §7.1.2.3 MaxChunkCount.
TEST(SecureChannelTest, AResponseNeedingTooManyChunksIsAborted) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);
  channel.SetOutboundLimits({.max_chunk_size = 8192, .max_chunk_count = 2});

  const auto chunks =
      SplitChunks(channel.BuildServiceResponse(9, PatternBody(20000)));
  ASSERT_EQ(chunks.size(), 1u);
  EXPECT_EQ(chunks[0].frame_header.chunk_type, 'A');
  EXPECT_EQ(AbortError(chunks[0]),
            Status{StatusCode::Bad_ResponseTooLarge}.full_code());
}

// Without limits (no Hello applied) a response stays one chunk, whatever its
// size: what every channel did before chunking.
TEST(SecureChannelTest, WithoutLimitsAResponseIsOneChunk) {
  SecureChannel channel{7};
  OpenNoneChannel(channel);

  const auto body = PatternBody(100000);
  const auto chunks = SplitChunks(channel.BuildServiceResponse(9, body));
  ASSERT_EQ(chunks.size(), 1u);
  EXPECT_EQ(chunks[0].frame_header.chunk_type, 'F');
  EXPECT_EQ(chunks[0].body, body);
}

}  // namespace
}  // namespace opcua::binary
