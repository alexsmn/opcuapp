#include "opcua/transport/binary/secure_channel.h"
#include "opcua/transport/binary/codec_utils.h"
#include "opcua/types/date_time.h"
#include "opcua/ua/ua_binary_codec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace opcua::binary {
namespace {

// A close_transport Result carrying the reason the frame was rejected; see
// Result::close_reason. `reason` must be a string literal.
SecureChannel::Result CloseTransport(std::string_view reason) {
  return SecureChannel::Result{.close_transport = true, .close_reason = reason};
}

constexpr std::size_t kRsaOaepSha1Overhead = 42;
constexpr std::size_t kHmacSha256TagSize = 32;
constexpr std::size_t kAesBlockSize = 16;

// ByteString is std::vector<char>, so one overload covers both.
std::span<const std::uint8_t> ByteSpan(const std::vector<char>& v) {
  return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size()};
}

// Rewrite the frame header's message_size field (bytes 4..7, little-endian) to
// match the actual byte count of the assembled frame.
void FixUpFrameSize(std::vector<char>& frame) {
  const auto size = static_cast<std::uint32_t>(frame.size());
  std::memcpy(frame.data() + 4, &size, sizeof(size));
}

// Decodes one SecureChannel handshake message body: the NodeId-prefixed
// envelope AppendMessage/ReadMessage write, then the generated codec for the
// message itself. `T::kBinaryEncodingId` is the schema's DefaultBinary id, so
// the expected id can never disagree with the layout that follows it — the
// mistake a separately-maintained constant invites. Rejects a body that does
// not decode exactly, per OPC UA Part 6 §5.2.2 Built-in Types,
// https://reference.opcfoundation.org/Core/Part6/v105/docs/5.2.2
template <class T>
std::optional<T> DecodeHandshakeBody(const std::vector<char>& body) {
  Decoder body_decoder{body};
  const auto message = ReadMessage(body_decoder);
  if (!message.has_value() || message->first != T::kBinaryEncodingId) {
    return std::nullopt;
  }

  T value;
  Decoder payload_decoder{message->second};
  if (!ua::Decode(payload_decoder, value) || !payload_decoder.consumed()) {
    return std::nullopt;
  }
  return value;
}

// Encode counterpart of DecodeHandshakeBody.
template <class T>
std::vector<char> EncodeHandshakeBody(const T& value) {
  std::vector<char> payload;
  Encoder payload_encoder{payload};
  ua::Encode(payload_encoder, value);

  std::vector<char> body;
  Encoder body_encoder{body};
  AppendMessage(body_encoder, T::kBinaryEncodingId, payload);
  return body;
}

}  // namespace

bool IsNextSequenceNumber(std::uint32_t last, std::uint32_t next) {
  // UInt32.MaxValue - 1024: a legacy sender shall not wrap before passing it.
  constexpr std::uint32_t kWrapFloor = 4'294'966'271u;
  if (last != std::numeric_limits<std::uint32_t>::max() && next == last + 1) {
    return true;
  }
  return last > kWrapFloor && next < 1024;
}

std::optional<SecureConversationMessage> DecodeSecureConversationMessage(
    const std::vector<char>& frame) {
  const auto frame_header = DecodeFrameHeader(frame);
  if (!frame_header || frame_header->message_size != frame.size()) {
    return std::nullopt;
  }

  SecureConversationMessage message;
  message.frame_header = *frame_header;
  Decoder decoder{std::span<const char>{frame}.subspan(8)};
  if (!decoder.Decode(message.secure_channel_id)) {
    return std::nullopt;
  }

  if (frame_header->message_type == MessageType::SecureOpen) {
    AsymmetricSecurityHeader header;
    if (!decoder.Decode(header.security_policy_uri) ||
        !decoder.Decode(header.sender_certificate) ||
        !decoder.Decode(header.receiver_certificate_thumbprint)) {
      return std::nullopt;
    }
    message.asymmetric_security_header = std::move(header);
  } else {
    SymmetricSecurityHeader header;
    if (!decoder.Decode(header.token_id)) {
      return std::nullopt;
    }
    message.symmetric_security_header = header;
  }

  if (!decoder.Decode(message.sequence_header.sequence_number) ||
      !decoder.Decode(message.sequence_header.request_id)) {
    return std::nullopt;
  }

  message.body.assign(
      frame.begin() + static_cast<std::ptrdiff_t>(8 + decoder.offset()),
      frame.end());
  return message;
}

std::vector<char> EncodeSecureConversationMessage(
    const SecureConversationMessage& message) {
  std::vector<char> frame =
      EncodeFrameHeader({.message_type = message.frame_header.message_type,
                         .chunk_type = message.frame_header.chunk_type,
                         .message_size = 0});
  Encoder encoder{frame};
  encoder.Encode(message.secure_channel_id);

  if (message.frame_header.message_type == MessageType::SecureOpen) {
    const auto& header = *message.asymmetric_security_header;
    encoder.Encode(header.security_policy_uri);
    encoder.Encode(header.sender_certificate);
    encoder.Encode(header.receiver_certificate_thumbprint);
  } else {
    encoder.Encode(message.symmetric_security_header->token_id);
  }

  encoder.Encode(message.sequence_header.sequence_number);
  encoder.Encode(message.sequence_header.request_id);
  frame.insert(frame.end(), message.body.begin(), message.body.end());

  const auto message_size = static_cast<std::uint32_t>(frame.size());
  std::memcpy(frame.data() + 4, &message_size, sizeof(message_size));
  return frame;
}

std::optional<OpenSecureChannelRequest> DecodeOpenSecureChannelRequestBody(
    const std::vector<char>& body) {
  return DecodeHandshakeBody<OpenSecureChannelRequest>(body);
}

std::vector<char> EncodeOpenSecureChannelResponseBody(
    const OpenSecureChannelResponse& response) {
  return EncodeHandshakeBody(response);
}

std::optional<CloseSecureChannelRequest> DecodeCloseSecureChannelRequestBody(
    const std::vector<char>& body) {
  return DecodeHandshakeBody<CloseSecureChannelRequest>(body);
}

std::vector<char> EncodeOpenSecureChannelRequestBody(
    const OpenSecureChannelRequest& request) {
  return EncodeHandshakeBody(request);
}

std::optional<OpenSecureChannelResponse> DecodeOpenSecureChannelResponseBody(
    const std::vector<char>& body) {
  return DecodeHandshakeBody<OpenSecureChannelResponse>(body);
}

std::vector<char> EncodeCloseSecureChannelRequestBody(
    const CloseSecureChannelRequest& request) {
  return EncodeHandshakeBody(request);
}

StatusOr<std::shared_ptr<const SecureChannelServerConfig>>
MakeSecureChannelServerConfig(
    crypto::Certificate certificate,
    crypto::PrivateKey private_key,
    bool allow_none,
    std::function<Status(std::span<const std::uint8_t>)>
        validate_client_certificate) {
  auto config = std::make_shared<SecureChannelServerConfig>();
  config->allow_none = allow_none;
  config->validate_client_certificate = std::move(validate_client_certificate);

  if (!certificate.empty()) {
    auto der = crypto::CertificateDer(certificate);
    if (!der.ok()) {
      return StatusOr<std::shared_ptr<const SecureChannelServerConfig>>{
          der.status()};
    }
    auto thumbprint = crypto::CertificateThumbprint(certificate);
    if (!thumbprint.ok()) {
      return StatusOr<std::shared_ptr<const SecureChannelServerConfig>>{
          thumbprint.status()};
    }
    config->certificate_der = std::move(*der);
    config->certificate_thumbprint = std::move(*thumbprint);
    config->allow_basic256sha256 = !private_key.empty();
    config->allow_aes128_sha256_rsaoaep = !private_key.empty();
  }
  config->certificate = std::move(certificate);
  config->private_key = std::move(private_key);
  return StatusOr<std::shared_ptr<const SecureChannelServerConfig>>{
      std::shared_ptr<const SecureChannelServerConfig>{std::move(config)}};
}

SecureChannel::SecureChannel(std::uint32_t channel_id)
    : channel_id_{channel_id} {}

SecureChannel::SecureChannel(
    std::shared_ptr<const SecureChannelServerConfig> config,
    std::uint32_t channel_id)
    : config_{std::move(config)}, channel_id_{channel_id} {}

Awaitable<SecureChannel::Result> SecureChannel::HandleFrame(
    std::vector<char> frame) {
  const auto frame_header = DecodeFrameHeader(frame);
  if (!frame_header || frame_header->message_size != frame.size()) {
    co_return CloseTransport("frame header undecodable or size mismatch");
  }

  switch (frame_header->message_type) {
    case MessageType::SecureOpen: {
      // Peek the asymmetric security policy URI without decrypting: it precedes
      // the (possibly encrypted) body in the clear (OPC UA Part 6 §6.7.2).
      Decoder dec{std::span<const char>{frame}.subspan(8)};
      std::uint32_t requested_channel_id = 0;
      std::string policy_uri;
      if (!dec.Decode(requested_channel_id) || !dec.Decode(policy_uri)) {
        co_return CloseTransport("OpenSecureChannel header undecodable");
      }
      if (policy_uri == kSecurityPolicyNone) {
        // Accepted even when `allow_none` is false: see its comment.
        co_return HandleOpenNone(frame);
      }
      const bool policy_allowed =
          config_ && !config_->certificate_der.empty() &&
          ((policy_uri == kSecurityPolicyBasic256Sha256 &&
            config_->allow_basic256sha256) ||
           (policy_uri == kSecurityPolicyAes128Sha256RsaOaep &&
            config_->allow_aes128_sha256_rsaoaep));
      if (policy_allowed) {
        co_return HandleOpenSecure(frame, policy_uri);
      }
      co_return CloseTransport("security policy unsupported");
    }

    case MessageType::SecureMessage:
      co_return HandleSecureMessage(frame, /*is_close=*/false);

    case MessageType::SecureClose:
      co_return HandleSecureMessage(frame, /*is_close=*/true);

    case MessageType::Hello:
    case MessageType::Acknowledge:
    case MessageType::Error:
    case MessageType::ReverseHello:
      co_return CloseTransport("message type not valid for a server");
  }

  co_return CloseTransport("message type unknown");
}

SecureChannel::Result SecureChannel::HandleOpenNone(
    const std::vector<char>& frame) {
  const auto message = DecodeSecureConversationMessage(frame);
  if (!message.has_value()) {
    return CloseTransport("OpenSecureChannel message undecodable");
  }
  const auto request = DecodeOpenSecureChannelRequestBody(message->body);
  if (!request.has_value()) {
    return CloseTransport("OpenSecureChannel request body undecodable");
  }

  const auto supported_security =
      request->security_mode == MessageSecurityMode::None &&
      message->asymmetric_security_header &&
      message->asymmetric_security_header->security_policy_uri ==
          kSecurityPolicyNone;

  // Rotate the token BEFORE building the response: the response advertises
  // the token the client must use next (OPC UA Part 4 §5.6.2
  // OpenSecureChannel, its ChannelSecurityToken), so bumping after encoding
  // handed the client the superseded id — its next MSG then failed the
  // exact-match token check and the server dropped the transport. In deployment
  // this killed every (SecurityPolicy None) inter-tier session at each renewal
  // (~3/4 of the 60s token lifetime), which surfaced as the aggregating proxy's
  // periodic downstream flaps and Browse stalls. The Basic256Sha256 path
  // (HandleOpenSecure) already rotated first.
  if (supported_security &&
      request->request_type == SecurityTokenRequestType::Renew) {
    previous_token_id_ = token_id_;
    ++token_id_;
  }
  auto response = BuildOpenResponse(
      *message, *request,
      supported_security ? StatusCode::Good : StatusCode::Bad);
  if (supported_security) {
    opened_ = true;
  }
  return Result{.outbound_frame = std::move(response)};
}

SecureChannel::Result SecureChannel::HandleOpenSecure(
    const std::vector<char>& frame,
    std::string_view policy_uri) {
  // A Renew keeps the policy the channel was opened with.
  if (basic256_active_ && policy_uri != active_policy_uri_) {
    return CloseTransport("security policy changed on renew");
  }
  // Parse the cleartext prefix: channel id + asymmetric security header
  // (policy URI, sender certificate = client cert DER, receiver thumbprint).
  Decoder dec{std::span<const char>{frame}.subspan(8)};
  std::uint32_t requested_channel_id = 0;
  AsymmetricSecurityHeader header;
  if (!dec.Decode(requested_channel_id) ||
      !dec.Decode(header.security_policy_uri) ||
      !dec.Decode(header.sender_certificate) ||
      !dec.Decode(header.receiver_certificate_thumbprint)) {
    return CloseTransport("asymmetric security header undecodable");
  }
  const std::size_t header_end = 8 + dec.offset();
  if (header_end >= frame.size()) {
    return CloseTransport("asymmetric security header exceeds frame");
  }

  // The client must address this server: the receiver thumbprint has to match
  // our own certificate (OPC UA Part 6 §6.7.2).
  if (header.receiver_certificate_thumbprint !=
      config_->certificate_thumbprint) {
    return CloseTransport("receiver certificate thumbprint is not ours");
  }

  // Validate and load the client application instance certificate.
  if (header.sender_certificate.empty()) {
    return CloseTransport("client certificate missing");
  }
  if (config_->validate_client_certificate) {
    const auto validation = config_->validate_client_certificate(
        ByteSpan(header.sender_certificate));
    if (validation.bad()) {
      return CloseTransport("client certificate rejected");
    }
  }
  auto client_cert =
      crypto::LoadDerCertificate(ByteSpan(header.sender_certificate));
  if (!client_cert.ok()) {
    return CloseTransport("client certificate undecodable");
  }
  auto client_public_key = crypto::CertificatePublicKey(*client_cert);
  if (!client_public_key.ok()) {
    return CloseTransport("client certificate public key unusable");
  }

  // Decrypt the ciphertext with our private key.
  std::span<const char> cipher_span{frame.data() + header_end,
                                    frame.size() - header_end};
  auto plaintext = crypto::RsaOaepDecrypt(
      config_->private_key,
      {reinterpret_cast<const std::uint8_t*>(cipher_span.data()),
       cipher_span.size()});
  if (!plaintext.ok()) {
    return CloseTransport("OpenSecureChannel decrypt failed");
  }

  // Verify the client signature over [prefix][plaintext minus signature].
  const std::size_t signature_size =
      static_cast<std::size_t>(client_public_key->KeySizeBytes());
  if (plaintext->size() < signature_size + 1) {
    return CloseTransport(
        "OpenSecureChannel plaintext shorter than its signature");
  }
  const auto sig_begin = plaintext->size() - signature_size;
  std::vector<char> signed_region;
  signed_region.reserve(header_end + sig_begin);
  signed_region.insert(signed_region.end(), frame.begin(),
                       frame.begin() + static_cast<std::ptrdiff_t>(header_end));
  signed_region.insert(
      signed_region.end(), plaintext->begin(),
      plaintext->begin() + static_cast<std::ptrdiff_t>(sig_begin));
  std::span<const std::uint8_t> signature_bytes{
      reinterpret_cast<const std::uint8_t*>(plaintext->data() + sig_begin),
      signature_size};
  if (!crypto::RsaPkcs1Sha256Verify(*client_public_key, ByteSpan(signed_region),
                                    signature_bytes)) {
    return CloseTransport("OpenSecureChannel signature invalid");
  }

  // Strip padding, then split into sequence header (8 bytes) and body.
  const auto pad_size = static_cast<std::uint8_t>((*plaintext)[sig_begin - 1]);
  if (sig_begin < static_cast<std::size_t>(1 + pad_size) + 8) {
    return CloseTransport("OpenSecureChannel padding invalid");
  }
  const auto body_end = sig_begin - 1 - pad_size;
  SequenceHeader sequence_header;
  Decoder seq_dec{std::span<const char>{plaintext->data(), 8}};
  if (!seq_dec.Decode(sequence_header.sequence_number) ||
      !seq_dec.Decode(sequence_header.request_id)) {
    return CloseTransport("OpenSecureChannel sequence header undecodable");
  }
  const std::vector<char> body{
      plaintext->begin() + 8,
      plaintext->begin() + static_cast<std::ptrdiff_t>(body_end)};

  const auto request = DecodeOpenSecureChannelRequestBody(body);
  if (!request.has_value() ||
      request->security_mode != MessageSecurityMode::SignAndEncrypt) {
    return CloseTransport(
        "OpenSecureChannel body undecodable or mode not SignAndEncrypt");
  }
  const bool renew = request->request_type == SecurityTokenRequestType::Renew;
  if (renew != basic256_active_) {
    return CloseTransport(renew ? "Renew on a channel that was never issued"
                                : "Issue on a channel already open");
  }
  // "The Server shall reject renew requests if the SenderCertificate is not
  // the same as the one used to create the SecureChannel" (OPC UA Part 6
  // §6.7.4 Establishing a SecureChannel,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/6.7.4).
  if (renew && header.sender_certificate != client_certificate_der_) {
    return CloseTransport("Renew presented a different client certificate");
  }
  if (renew && !IsNextSequenceNumber(*last_inbound_sequence_number_,
                                     sequence_header.sequence_number)) {
    return CloseTransport("OpenSecureChannel sequence number out of order");
  }

  // Generate the server nonce and derive the symmetric keys. inbound keys
  // verify/decrypt client traffic (P_SHA256(serverNonce, clientNonce));
  // outbound keys sign/encrypt server traffic (P_SHA256(clientNonce,
  // serverNonce)). OPC UA Part 6 §6.7.5.
  ByteString server_nonce;
  if (config_->server_nonce_generator) {
    auto generated = config_->server_nonce_generator();
    if (!generated.ok() || generated->size() != 32) {
      return CloseTransport("server nonce generator failed");
    }
    server_nonce = std::move(*generated);
  } else {
    auto generated = crypto::GenerateNonce(32);
    if (!generated.ok()) {
      return CloseTransport("server nonce generation failed");
    }
    server_nonce = std::move(*generated);
  }
  if (request->client_nonce.size() != 32) {
    return CloseTransport("client nonce is not 32 bytes");
  }

  auto client_thumbprint = crypto::CertificateThumbprint(*client_cert);
  if (!client_thumbprint.ok()) {
    return CloseTransport("client certificate thumbprint failed");
  }

  if (renew) {
    // Keep the superseded token's keys: requests already in flight still use
    // them, and the server answers under the old token until the client
    // switches (see previous_inbound_keys_).
    previous_token_id_ = token_id_;
    previous_inbound_keys_ = inbound_keys_;
    previous_outbound_keys_ = outbound_keys_;
    ++token_id_;
  }

  active_policy_uri_ = std::string{policy_uri};
  auto response = BuildSecureOpenResponse(*request, sequence_header.request_id,
                                          *client_public_key,
                                          *client_thumbprint, server_nonce);
  if (!response.ok()) {
    return CloseTransport("OpenSecureChannel response build failed");
  }

  const auto key_length = EncryptingKeyLengthFor(active_policy_uri_);
  inbound_keys_ = crypto::DeriveKeys(
      ByteSpan(server_nonce), ByteSpan(request->client_nonce), key_length);
  outbound_keys_ = crypto::DeriveKeys(ByteSpan(request->client_nonce),
                                      ByteSpan(server_nonce), key_length);
  server_nonce_ = std::move(server_nonce);
  client_certificate_der_ = std::move(header.sender_certificate);
  last_inbound_sequence_number_ = sequence_header.sequence_number;
  basic256_active_ = true;
  opened_ = true;
  return Result{.outbound_frame = std::move(*response)};
}

SecureChannel::Result SecureChannel::HandleSecureMessage(
    const std::vector<char>& frame,
    bool is_close) {
  if (!opened_) {
    return CloseTransport("secure channel not open");
  }

  if (!basic256_active_) {
    const auto message = DecodeSecureConversationMessage(frame);
    if (!message.has_value() || message->secure_channel_id != channel_id_ ||
        !message->symmetric_security_header) {
      return CloseTransport(
          "message undecodable, or channel id or symmetric header wrong");
    }
    // Accept the previous token during the renewal overlap: messages the
    // client wrote before it processed the renew response still carry the
    // superseded id (OPC UA Part 6 §6.7.4 — the server shall accept the prior
    // token until it expires). The encrypted path cannot do this without also
    // keeping the prior keys; None has no keys to swap.
    const std::uint32_t message_token_id =
        message->symmetric_security_header->token_id;
    if (message_token_id != token_id_ &&
        (previous_token_id_ == 0 || message_token_id != previous_token_id_)) {
      return CloseTransport("token id was never issued");
    }
    if (is_close) {
      const auto request = DecodeCloseSecureChannelRequestBody(message->body);
      opened_ = false;
      return Result{
          .close_transport = true,
          .graceful_close = request.has_value(),
          .close_reason = request.has_value()
                              ? "CloseSecureChannel"
                              : "CloseSecureChannel body undecodable"};
    }
    return Result{.service_payload = message->body,
                  .request_id = message->sequence_header.request_id};
  }

  // Symmetric SignAndEncrypt: header is 16 bytes (type + size + channel id +
  // token id); the remainder is AES-256-CBC ciphertext ending in an
  // HMAC-SHA256 tag (OPC UA Part 6 §6.7.3).
  constexpr std::size_t kHeaderSize = 16;
  if (frame.size() < kHeaderSize) {
    return CloseTransport("encrypted message shorter than its header");
  }
  std::uint32_t channel_id = 0;
  std::uint32_t token_id = 0;
  std::memcpy(&channel_id, frame.data() + 8, 4);
  std::memcpy(&token_id, frame.data() + 12, 4);
  if (channel_id != channel_id_) {
    return CloseTransport("encrypted message channel id mismatch");
  }
  const bool previous_token =
      previous_token_id_ != 0 && token_id == previous_token_id_;
  if (token_id != token_id_ && !previous_token) {
    return CloseTransport("encrypted message token id was never issued");
  }
  const crypto::DerivedKeys& inbound_keys =
      previous_token ? previous_inbound_keys_ : inbound_keys_;

  std::span<const char> cipher_span{frame.data() + kHeaderSize,
                                    frame.size() - kHeaderSize};
  auto decrypted = crypto::AesCbcDecrypt(
      ByteSpan(inbound_keys.encrypting_key),
      ByteSpan(inbound_keys.initialization_vector),
      {reinterpret_cast<const std::uint8_t*>(cipher_span.data()),
       cipher_span.size()});
  if (!decrypted.ok() || decrypted->size() < kHmacSha256TagSize) {
    return CloseTransport("message decrypt failed");
  }

  const auto sig_begin = decrypted->size() - kHmacSha256TagSize;
  std::vector<char> signed_region;
  signed_region.reserve(kHeaderSize + sig_begin);
  signed_region.insert(
      signed_region.end(), frame.begin(),
      frame.begin() + static_cast<std::ptrdiff_t>(kHeaderSize));
  signed_region.insert(
      signed_region.end(), decrypted->begin(),
      decrypted->begin() + static_cast<std::ptrdiff_t>(sig_begin));
  const auto expected_tag = crypto::HmacSha256(
      ByteSpan(inbound_keys.signing_key), ByteSpan(signed_region));
  if (expected_tag.size() != kHmacSha256TagSize ||
      std::memcmp(expected_tag.data(), decrypted->data() + sig_begin,
                  kHmacSha256TagSize) != 0) {
    return CloseTransport("message signature invalid");
  }
  // Only a verified chunk may advance the sequence or retire the old token:
  // the header is cleartext, so acting on it before the HMAC check would let
  // anyone on the path drive the channel's state.
  std::uint32_t sequence_number = 0;
  std::memcpy(&sequence_number, decrypted->data(), 4);
  if (!IsNextSequenceNumber(*last_inbound_sequence_number_, sequence_number)) {
    return CloseTransport("message sequence number out of order");
  }
  last_inbound_sequence_number_ = sequence_number;
  if (!previous_token && previous_token_id_ != 0) {
    // The client now secures with the new token, so the old one is done for
    // both directions (OPC UA Part 6 §6.7.4).
    previous_token_id_ = 0;
    previous_inbound_keys_ = {};
    previous_outbound_keys_ = {};
  }

  const auto pad_size = static_cast<std::uint8_t>((*decrypted)[sig_begin - 1]);
  if (sig_begin < static_cast<std::size_t>(1 + pad_size) + 8) {
    return CloseTransport("message padding invalid");
  }
  const auto body_end = sig_begin - 1 - pad_size;
  std::uint32_t request_id = 0;
  std::memcpy(&request_id, decrypted->data() + 4, 4);
  std::vector<char> body{
      decrypted->begin() + 8,
      decrypted->begin() + static_cast<std::ptrdiff_t>(body_end)};

  if (is_close) {
    const auto request = DecodeCloseSecureChannelRequestBody(body);
    opened_ = false;
    return Result{.close_transport = true,
                  .graceful_close = request.has_value(),
                  .close_reason = request.has_value()
                                      ? "CloseSecureChannel"
                                      : "CloseSecureChannel body undecodable"};
  }
  return Result{.service_payload = std::move(body), .request_id = request_id};
}

std::optional<std::size_t> SecureChannel::MaxChunkBodySize() const {
  if (outbound_limits_.max_chunk_size == 0)
    return std::nullopt;
  const std::size_t chunk_size =
      std::max(outbound_limits_.max_chunk_size, kMinChunkSize);
  // MessageHeader (8) + SecureChannelId (4) + TokenId (4).
  constexpr std::size_t kHeaderSize = 16;
  constexpr std::size_t kSequenceHeaderSize = 8;
  if (!basic256_active_)
    return chunk_size - kHeaderSize - kSequenceHeaderSize;
  // OPC UA Part 6 §6.7.2.5.1 sizes the encrypted part as whole cipher blocks
  // holding [SequenceHeader][Body][Padding][PaddingSize][Signature],
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/6.7.2.5.1. The
  // spec's MaxBodySize formula subtracts the PaddingSize byte inside the
  // floor and so leaves a body that still needs padding; taking the largest
  // block-aligned cipher text and solving for the body with zero padding fills
  // the chunk exactly, which is what "write MaxBodySize bytes with a
  // PaddingSize of 0" asks for.
  const std::size_t cipher_size =
      (chunk_size - kHeaderSize) / kAesBlockSize * kAesBlockSize;
  return cipher_size - kSequenceHeaderSize - 1 - kHmacSha256TagSize;
}

StatusOr<std::vector<char>> SecureChannel::BuildServiceChunk(
    std::uint32_t request_id,
    std::span<const char> body,
    char chunk_type) {
  if (basic256_active_)
    return BuildSecureServiceResponse(request_id, body, chunk_type);

  SecureConversationMessage message{
      .frame_header = {.message_type = MessageType::SecureMessage,
                       .chunk_type = chunk_type,
                       .message_size = 0},
      .secure_channel_id = channel_id_,
      .symmetric_security_header =
          SymmetricSecurityHeader{.token_id = token_id_},
      .sequence_header = {.sequence_number = next_sequence_number_++,
                          .request_id = request_id},
      .body = std::vector<char>{body.begin(), body.end()},
  };
  return StatusOr<std::vector<char>>{EncodeSecureConversationMessage(message)};
}

std::vector<char> SecureChannel::BuildServiceResponse(std::uint32_t request_id,
                                                      std::vector<char> body) {
  // The response is cut into MessageChunks no larger than the client's
  // ReceiveBufferSize (OPC UA Part 6 §7.1.2.3 Hello Message,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/7.1.2.3;
  // §6.7.2.5.1 "If the BytesToWrite is greater than MaxBodySize the sender
  // shall write MaxBodySize bytes with a PaddingSize of 0. The remaining ...
  // shall be sent in subsequent MessageChunks"). Until backlog 824 every
  // response went out as one 'F' chunk whatever the client negotiated, which a
  // strict third-party client with a 64 KiB buffer rejects.
  const std::optional<std::size_t> max_body = MaxChunkBodySize();
  const std::size_t chunk_count =
      !max_body.has_value() || body.empty()
          ? 1
          : (body.size() + *max_body - 1) / *max_body;

  // Over a client limit: abort instead (Part 6 §7.1.2.3, MaxMessageSize and
  // MaxChunkCount, both "Bad_ResponseTooLarge"; §6.7.3 and Table 63 for the
  // abort chunk). Nothing has been sent yet, and §7.1.2.3 would allow an ERR
  // Message there too, but ERR ends the whole connection -- every session and
  // request on it -- where an abort fails this one request and "shall not
  // close the SecureChannel".
  const bool too_large = (outbound_limits_.max_message_size != 0 &&
                          body.size() > outbound_limits_.max_message_size) ||
                         (outbound_limits_.max_chunk_count != 0 &&
                          chunk_count > outbound_limits_.max_chunk_count);
  if (too_large) {
    std::vector<char> abort_body;
    Encoder encoder{abort_body};
    encoder.Encode(static_cast<std::uint32_t>(
        Status{StatusCode::Bad_ResponseTooLarge}.full_code()));
    encoder.Encode(std::string_view{
        "Response exceeds the client's MaxMessageSize or MaxChunkCount"});
    auto chunk = BuildServiceChunk(request_id, abort_body, 'A');
    return chunk.ok() ? std::move(*chunk) : std::vector<char>{};
  }

  if (chunk_count == 1) {
    auto chunk = BuildServiceChunk(request_id, body, 'F');
    return chunk.ok() ? std::move(*chunk) : std::vector<char>{};
  }

  std::vector<char> frames;
  for (std::size_t i = 0; i < chunk_count; ++i) {
    const std::size_t offset = i * *max_body;
    const std::size_t size = std::min(*max_body, body.size() - offset);
    const bool last = i + 1 == chunk_count;
    auto chunk = BuildServiceChunk(
        request_id, std::span<const char>{body.data() + offset, size},
        last ? 'F' : 'C');
    // Securing a chunk failed part way: nothing has been written yet, so
    // sending nothing is still possible and leaves no half Message behind.
    if (!chunk.ok())
      return {};
    frames.insert(frames.end(), chunk->begin(), chunk->end());
  }
  return frames;
}

std::vector<char> SecureChannel::BuildOpenResponse(
    const SecureConversationMessage& request_message,
    const OpenSecureChannelRequest& request,
    Status service_result) {
  OpenSecureChannelResponse response{
      .response_header = {.request_handle =
                              request.request_header.request_handle,
                          .service_result = service_result},
      .server_protocol_version = request.client_protocol_version,
      // CreatedAt is the UtcTime the token was issued (OPC UA Part 4 §5.6.2
      // OpenSecureChannel, its ChannelSecurityToken,
      // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.6.2);
      // clients validate token lifetime against it and warn or renew early on
      // a zero/epoch value.
      .security_token = {.channel_id = channel_id_,
                         .token_id = token_id_,
                         .created_at = DateTime::Now(),
                         .revised_lifetime = request.requested_lifetime},
      .server_nonce = {},
  };

  SecureConversationMessage message{
      .frame_header = {.message_type = MessageType::SecureOpen,
                       .chunk_type = 'F',
                       .message_size = 0},
      .secure_channel_id = channel_id_,
      .asymmetric_security_header =
          AsymmetricSecurityHeader{
              .security_policy_uri = std::string{kSecurityPolicyNone},
              .sender_certificate = {},
              .receiver_certificate_thumbprint = {},
          },
      .sequence_header = {.sequence_number = next_sequence_number_++,
                          .request_id =
                              request_message.sequence_header.request_id},
      .body = EncodeOpenSecureChannelResponseBody(response),
  };
  return EncodeSecureConversationMessage(message);
}

StatusOr<std::vector<char>> SecureChannel::BuildSecureOpenResponse(
    const OpenSecureChannelRequest& request,
    std::uint32_t request_id,
    const crypto::PrivateKey& client_public_key,
    const ByteString& client_certificate_thumbprint,
    const ByteString& server_nonce) {
  const OpenSecureChannelResponse response{
      .response_header = {.request_handle =
                              request.request_header.request_handle,
                          .service_result = StatusCode::Good},
      .server_protocol_version = request.client_protocol_version,
      // CreatedAt: see BuildOpenResponse.
      .security_token = {.channel_id = channel_id_,
                         .token_id = token_id_,
                         .created_at = DateTime::Now(),
                         .revised_lifetime = request.requested_lifetime},
      .server_nonce = server_nonce,
  };
  const auto body = EncodeOpenSecureChannelResponseBody(response);

  // Cleartext prefix: frame header + channel id + asymmetric security header
  // (policy URI, our certificate, the client's certificate thumbprint).
  std::vector<char> prefix;
  prefix.insert(prefix.end(), {'O', 'P', 'N', 'F', 0, 0, 0, 0});
  {
    Encoder enc{prefix};
    enc.Encode(channel_id_);
    enc.Encode(active_policy_uri_);
    enc.Encode(config_->certificate_der);
    enc.Encode(client_certificate_thumbprint);
  }

  // Plaintext to encrypt: [seq header][body][padding][PaddingSize][signature].
  // Encryption uses the client's public key (block = clientKeyBytes - 42);
  // the signature is RSA-PKCS1-SHA256 with our private key (clientKeyBytes
  // not relevant — signature_size is our key size).
  std::vector<char> to_encrypt;
  {
    Encoder enc{to_encrypt};
    enc.Encode(next_sequence_number_++);
    enc.Encode(request_id);
  }
  to_encrypt.insert(to_encrypt.end(), body.begin(), body.end());

  const std::size_t client_key_bytes =
      static_cast<std::size_t>(client_public_key.KeySizeBytes());
  const std::size_t server_key_bytes =
      static_cast<std::size_t>(config_->private_key.KeySizeBytes());
  if (client_key_bytes <= kRsaOaepSha1Overhead || server_key_bytes == 0) {
    return StatusOr<std::vector<char>>{Status{StatusCode::Bad}};
  }
  const std::size_t plain_block = client_key_bytes - kRsaOaepSha1Overhead;
  const std::size_t signature_size = server_key_bytes;

  const std::size_t unpadded = to_encrypt.size() + 1 + signature_size;
  const std::size_t pad_count =
      (plain_block - unpadded % plain_block) % plain_block;
  if (pad_count > 255) {
    return StatusOr<std::vector<char>>{Status{StatusCode::Bad}};
  }
  to_encrypt.insert(to_encrypt.end(), pad_count, static_cast<char>(pad_count));
  to_encrypt.push_back(static_cast<char>(pad_count));

  // Stamp the final frame size into the prefix before signing so the signature
  // covers the chunk header (OPC UA Part 6 §6.7.2).
  const std::size_t total_plaintext = to_encrypt.size() + signature_size;
  const std::size_t num_blocks = total_plaintext / plain_block;
  const std::size_t cipher_size = num_blocks * client_key_bytes;
  const std::size_t predicted_final_size = prefix.size() + cipher_size;
  {
    const auto size32 = static_cast<std::uint32_t>(predicted_final_size);
    std::memcpy(prefix.data() + 4, &size32, sizeof(size32));
  }

  std::vector<char> to_sign;
  to_sign.reserve(prefix.size() + to_encrypt.size());
  to_sign.insert(to_sign.end(), prefix.begin(), prefix.end());
  to_sign.insert(to_sign.end(), to_encrypt.begin(), to_encrypt.end());
  auto signature =
      crypto::RsaPkcs1Sha256Sign(config_->private_key, ByteSpan(to_sign));
  if (!signature.ok()) {
    return StatusOr<std::vector<char>>{signature.status()};
  }
  to_encrypt.insert(to_encrypt.end(), signature->begin(), signature->end());

  auto ciphertext =
      crypto::RsaOaepEncrypt(client_public_key, ByteSpan(to_encrypt));
  if (!ciphertext.ok()) {
    return StatusOr<std::vector<char>>{ciphertext.status()};
  }

  std::vector<char> final_frame;
  final_frame.reserve(prefix.size() + ciphertext->size());
  final_frame.insert(final_frame.end(), prefix.begin(), prefix.end());
  final_frame.insert(final_frame.end(), ciphertext->begin(), ciphertext->end());
  FixUpFrameSize(final_frame);
  return StatusOr<std::vector<char>>{std::move(final_frame)};
}

StatusOr<std::vector<char>> SecureChannel::BuildSecureServiceResponse(
    std::uint32_t request_id,
    std::span<const char> body,
    char chunk_type) {
  // Plaintext: [seq header][body][padding][PaddingSize], padded so the whole
  // (payload + 1 + 32-byte HMAC tag) is a multiple of the AES block size.
  std::vector<char> plaintext_payload;
  {
    Encoder enc{plaintext_payload};
    enc.Encode(next_sequence_number_++);
    enc.Encode(request_id);
  }
  plaintext_payload.insert(plaintext_payload.end(), body.begin(), body.end());

  const std::size_t pad_count =
      (kAesBlockSize -
       (plaintext_payload.size() + 1 + kHmacSha256TagSize) % kAesBlockSize) %
      kAesBlockSize;
  if (pad_count > 255) {
    return StatusOr<std::vector<char>>{Status{StatusCode::Bad}};
  }
  plaintext_payload.insert(plaintext_payload.end(), pad_count,
                           static_cast<char>(pad_count));
  plaintext_payload.push_back(static_cast<char>(pad_count));

  // Until the client has sent under a renewed token, the server keeps
  // securing its messages with the previous one (OPC UA Part 4 §5.6.2
  // OpenSecureChannel,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.6.2).
  const bool use_previous = previous_token_id_ != 0;
  const crypto::DerivedKeys& outbound_keys =
      use_previous ? previous_outbound_keys_ : outbound_keys_;

  // 16-byte header: "MSG" + chunk type + size + channel id + token id.
  std::vector<char> header_portion;
  header_portion.insert(header_portion.end(),
                        {'M', 'S', 'G', chunk_type, 0, 0, 0, 0});
  {
    Encoder enc{header_portion};
    enc.Encode(channel_id_);
    enc.Encode(use_previous ? previous_token_id_ : token_id_);
  }

  const std::size_t cipher_size = plaintext_payload.size() + kHmacSha256TagSize;
  const std::size_t predicted_final_size = header_portion.size() + cipher_size;
  {
    const auto size32 = static_cast<std::uint32_t>(predicted_final_size);
    std::memcpy(header_portion.data() + 4, &size32, sizeof(size32));
  }

  std::vector<char> to_sign;
  to_sign.reserve(header_portion.size() + plaintext_payload.size());
  to_sign.insert(to_sign.end(), header_portion.begin(), header_portion.end());
  to_sign.insert(to_sign.end(), plaintext_payload.begin(),
                 plaintext_payload.end());
  const auto signature = crypto::HmacSha256(ByteSpan(outbound_keys.signing_key),
                                            ByteSpan(to_sign));

  std::vector<char> encrypted_input;
  encrypted_input.reserve(plaintext_payload.size() + signature.size());
  encrypted_input.insert(encrypted_input.end(), plaintext_payload.begin(),
                         plaintext_payload.end());
  encrypted_input.insert(encrypted_input.end(), signature.begin(),
                         signature.end());
  auto ciphertext = crypto::AesCbcEncrypt(
      ByteSpan(outbound_keys.encrypting_key),
      ByteSpan(outbound_keys.initialization_vector), ByteSpan(encrypted_input));
  if (!ciphertext.ok()) {
    return StatusOr<std::vector<char>>{ciphertext.status()};
  }

  std::vector<char> frame;
  frame.reserve(header_portion.size() + ciphertext->size());
  frame.insert(frame.end(), header_portion.begin(), header_portion.end());
  frame.insert(frame.end(), ciphertext->begin(), ciphertext->end());
  FixUpFrameSize(frame);
  return StatusOr<std::vector<char>>{std::move(frame)};
}

}  // namespace opcua::binary
