#include "opcua/transport/binary/tcp_connection.h"

#include "opcua/base/boost_log.h"

#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <chrono>
#include <exception>

namespace opcua::binary {
namespace {

BoostLogger logger_{LOG_NAME("OpcUaBinaryTcpConnection")};

// UA Secure Conversation chunk types (the 4th byte of the message header).
// OPC UA Part 6 §6.7.2,
// https://reference.opcfoundation.org/Core/Part6/v105/docs/6.7.2
constexpr char kIntermediateChunk = 'C';
constexpr char kFinalChunk = 'F';
constexpr char kAbortChunk = 'A';

// Safety cap on the number of chunks per message when the peer negotiated no
// max_chunk_count (0 = unlimited on the wire).
constexpr std::size_t kDefaultMaxChunkCount = 8192;

std::vector<char> SubspanToVector(const std::vector<char>& bytes,
                                  std::size_t offset,
                                  std::size_t size) {
  return {bytes.begin() + static_cast<std::ptrdiff_t>(offset),
          bytes.begin() + static_cast<std::ptrdiff_t>(offset + size)};
}

}  // namespace

TcpConnection::TcpConnection(TcpConnectionContext&& context)
    : TcpConnectionContext{std::move(context)},
      secure_channel_{secure_channel_config} {}

Awaitable<void> TcpConnection::Run() {
  [[maybe_unused]] auto open_result = co_await transport.open();
  peer_ = transport.peer();
  ArmHandshakeTimeout();
  transport::WriteQueue write_queue{transport};
  std::vector<char> read_buffer(read_buffer_size);
  std::vector<char> pending_bytes;

  // This drain covers every path that RETURNS from the read loop. It
  // deliberately does not cover an unwind: catching to re-run it would mean
  // exception plumbing this library does not want, and a destructor cannot
  // co_await. A service frame that outlives the connection instead has to
  // detect that for itself — see the `alive_` token in StartServiceFrame.
  for (;;) {
    auto read_result = co_await transport.read(read_buffer);
    if (!read_result.ok() || *read_result == 0) {
      break;
    }

    pending_bytes.insert(
        pending_bytes.end(), read_buffer.begin(),
        read_buffer.begin() + static_cast<std::ptrdiff_t>(*read_result));
    if (!(co_await ProcessBufferedFrames(write_queue, pending_bytes))) {
      break;
    }
  }

  co_await WaitForServiceFrames();
  [[maybe_unused]] auto close_result = co_await transport.close();
}

Awaitable<bool> TcpConnection::ProcessBufferedFrames(
    transport::WriteQueue& write_queue,
    std::vector<char>& pending_bytes) {
  for (;;) {
    if (pending_bytes.size() < 8) {
      co_return true;
    }

    const auto header = DecodeFrameHeader(
        std::vector<char>{pending_bytes.begin(), pending_bytes.begin() + 8});
    if (!header.has_value()) {
      co_return co_await WriteErrorAndClose(write_queue, StatusCode::Bad,
                                            "Invalid UA TCP frame header");
    }
    if (header->message_size > max_frame_size) {
      co_return co_await WriteErrorAndClose(write_queue, StatusCode::Bad,
                                            "UA TCP frame too large");
    }
    if (pending_bytes.size() < header->message_size) {
      co_return true;
    }

    auto frame = SubspanToVector(pending_bytes, 0, header->message_size);
    pending_bytes.erase(pending_bytes.begin(),
                        pending_bytes.begin() +
                            static_cast<std::ptrdiff_t>(header->message_size));
    if (!(co_await ProcessFrame(write_queue, frame))) {
      co_return false;
    }
  }
}

Awaitable<bool> TcpConnection::ProcessFrame(transport::WriteQueue& write_queue,
                                            const std::vector<char>& frame) {
  const auto header = DecodeFrameHeader(frame);
  if (!header.has_value()) {
    co_return co_await WriteErrorAndClose(write_queue, StatusCode::Bad,
                                          "Invalid UA TCP frame header");
  }

  switch (header->message_type) {
    case MessageType::Hello: {
      if (hello_received_) {
        co_return co_await WriteErrorAndClose(
            write_queue, StatusCode::Bad,
            "Hello may only be sent once per connection");
      }

      const auto hello = DecodeHelloMessage(frame);
      if (!hello.has_value()) {
        co_return co_await WriteErrorAndClose(write_queue, StatusCode::Bad,
                                              "Malformed Hello message");
      }

      const auto negotiated = NegotiateHello(*hello, limits);
      if (negotiated.error.has_value()) {
        const auto encoded = EncodeErrorMessage(*negotiated.error);
        [[maybe_unused]] auto write_result =
            co_await write_queue.Write({encoded.data(), encoded.size()});
        co_return false;
      }

      hello_received_ = true;
      // Responses are chunked to what the client said it can receive (OPC UA
      // Part 6 §7.1.2.3 Hello Message,
      // https://reference.opcfoundation.org/Core/Part6/v105/docs/7.1.2.3):
      // the Acknowledge's SendBufferSize is already min(client
      // ReceiveBufferSize, our SendBufferSize).
      secure_channel_.SetOutboundLimits(
          {.max_chunk_size = negotiated.acknowledge->send_buffer_size,
           .max_message_size = hello->max_message_size,
           .max_chunk_count = hello->max_chunk_count});
      const auto encoded = EncodeAcknowledgeMessage(*negotiated.acknowledge);
      RecordEgress(encoded.size());
      [[maybe_unused]] auto write_result =
          co_await write_queue.Write({encoded.data(), encoded.size()});
      co_return true;
    }

    case MessageType::SecureOpen:
    case MessageType::SecureMessage:
    case MessageType::SecureClose: {
      if (!hello_received_) {
        co_return co_await WriteErrorAndClose(
            write_queue, StatusCode::Bad,
            "SecureChannel traffic received before Hello/Acknowledge");
      }

      auto result = co_await secure_channel_.HandleFrame(frame);
      if (result.outbound_frame.has_value() &&
          !result.outbound_frame->empty()) {
        RecordEgress(result.outbound_frame->size());
        [[maybe_unused]] auto write_result = co_await write_queue.Write(
            {result.outbound_frame->data(), result.outbound_frame->size()});
      }
      if (result.close_transport) {
        // A frame that fails secure-channel decode (malformed OPN/MSG/CLO,
        // disallowed security policy, bad token) is dropped without an ERR
        // response by design; log it so a failing standard client is
        // diagnosable server-side instead of vanishing as a silent close. A
        // well-formed CloseSecureChannel also closes the transport (OPC UA
        // Part 4 §5.5.3, no response is sent) but is not an error.
        //
        // `Reason` names the check the frame failed. Without it this one line
        // stood for 36 different rejections, and the one that mattered -- a
        // demo tier hanging up on the aggregating proxy's MSG frame, which is
        // what started backlog 647's outages -- could not be attributed to a
        // bad token, a bad signature or a truncated frame even with a full
        // capture (backlog 541 still carries that question).
        if (!result.graceful_close) {
          LOG_WARNING(logger_)
              << "Undecodable or unsupported secure-channel frame; closing "
                 "connection"
              << LOG_TAG("MessageType", static_cast<int>(header->message_type))
              << LOG_TAG("Reason", std::string{result.close_reason})
              << LOG_TAG("Peer", peer_);
        }
        co_return false;
      }
      if (result.service_payload.has_value() && result.request_id.has_value()) {
        co_return co_await ProcessSecureMessageChunk(
            write_queue, header->chunk_type, std::move(*result.service_payload),
            *result.request_id);
      }
      co_return true;
    }

    case MessageType::Acknowledge:
    case MessageType::Error:
    case MessageType::ReverseHello:
      co_return co_await WriteErrorAndClose(
          write_queue, StatusCode::Bad,
          "Unexpected UA TCP message type for server connection");
  }

  co_return false;
}

Awaitable<bool> TcpConnection::ProcessSecureMessageChunk(
    transport::WriteQueue& write_queue,
    char chunk_type,
    std::vector<char> payload,
    std::uint32_t request_id) {
  // An abort chunk discards the partial message (OPC UA Part 6 §6.7.3,
  // https://reference.opcfoundation.org/Core/Part6/v105/docs/6.7.3).
  if (chunk_type == kAbortChunk) {
    ResetReassembly();
    co_return true;
  }
  if (chunk_type != kIntermediateChunk && chunk_type != kFinalChunk) {
    ResetReassembly();
    co_return co_await WriteErrorAndClose(
        write_queue, StatusCode::Bad,
        "Invalid UA Secure Conversation chunk type");
  }

  const std::size_t max_chunk_count = limits.max_chunk_count != 0
                                          ? limits.max_chunk_count
                                          : kDefaultMaxChunkCount;
  if (partial_chunk_count_ + 1 > max_chunk_count) {
    ResetReassembly();
    co_return co_await WriteErrorAndClose(
        write_queue, StatusCode::Bad,
        "UA Secure Conversation message exceeds max chunk count");
  }

  const std::size_t max_message_bytes =
      limits.max_message_size != 0 ? limits.max_message_size : max_frame_size;
  if (partial_message_.size() + payload.size() > max_message_bytes) {
    ResetReassembly();
    co_return co_await WriteErrorAndClose(
        write_queue, StatusCode::Bad,
        "UA Secure Conversation message too large");
  }

  ++partial_chunk_count_;
  partial_request_id_ = request_id;
  partial_message_.insert(partial_message_.end(), payload.begin(),
                          payload.end());

  if (chunk_type == kIntermediateChunk) {
    co_return true;  // Wait for more chunks.
  }

  handshake_complete_ = true;
  auto message = std::move(partial_message_);
  const auto reassembled_request_id = *partial_request_id_;
  ResetReassembly();
  StartServiceFrame(write_queue, std::move(message), reassembled_request_id);
  co_return true;
}

void TcpConnection::ResetReassembly() {
  partial_message_.clear();
  partial_request_id_.reset();
  partial_chunk_count_ = 0;
}

void TcpConnection::StartServiceFrame(transport::WriteQueue write_queue,
                                      std::vector<char> payload,
                                      std::uint32_t request_id) {
  if (pending_service_frames_++ == 0) {
    service_frames_drained_.emplace(transport.get_executor());
  }

  SecureFrameContext secure_context{
      .secure = secure_channel_.secure(),
      .client_certificate = secure_channel_.client_certificate(),
  };
  // `alive` guards every resume: dispatching a service can take seconds, and
  // this coroutine is detached, so the connection may be gone by the time it
  // continues. Nothing below may touch a member — including `write_queue`,
  // whose State points at the connection-owned transport by raw pointer —
  // without checking it first.
  CoSpawn(
      transport.get_executor(),
      [this, alive = std::weak_ptr{alive_},
       write_queue = std::move(write_queue), payload = std::move(payload),
       request_id,
       secure_context =
           std::move(secure_context)]() mutable -> Awaitable<void> {
        // co_spawn posts: this body first runs on a later turn of the
        // executor, and the connection can be destroyed in between -- a
        // read that fails right after the frame is dispatched unwinds Run()
        // first. Calling the handler then read a freed member.
        if (alive.expired()) {
          co_return;
        }
        // A copy, not the member: the handler's coroutine runs out of the
        // closure it was called on, and it may still be suspended when the
        // connection -- and the member -- is destroyed. The copy lives in
        // this frame, which outlives the call. Both found by
        // AddressSanitizer on ServiceFrameOutlivingTheConnectionWritesNothing,
        // which crashed under GCC 14 Release.
        SecureFrameHandler handler = on_secure_frame;
        try {
          auto outbound_payload =
              co_await handler(std::move(payload), std::move(secure_context));
          if (alive.expired()) {
            co_return;
          }
          if (outbound_payload.has_value() && !outbound_payload->empty()) {
            auto outbound_frame = secure_channel_.BuildServiceResponse(
                request_id, std::move(*outbound_payload));
            // The day's budget is spent: end the connection rather than
            // send, so a listener over budget stops costing egress.
            if (egress_budget && egress_budget->exhausted()) {
              LOG_WARNING(logger_)
                  << "OPC UA egress budget spent; closing connection"
                  << LOG_TAG("Peer", peer_);
              [[maybe_unused]] auto close_result = co_await transport.close();
              if (!alive.expired())
                FinishServiceFrame();
              co_return;
            }
            if (const auto delay = pacer_.DelayFor(outbound_frame.size());
                delay > Duration{}) {
              boost::asio::steady_timer timer{transport.get_executor()};
              timer.expires_after(
                  std::chrono::microseconds{delay.InMicroseconds()});
              boost::system::error_code ec;
              co_await timer.async_wait(
                  boost::asio::redirect_error(boost::asio::use_awaitable, ec));
              if (alive.expired()) {
                co_return;
              }
            }
            RecordEgress(outbound_frame.size());
            [[maybe_unused]] auto write_result = co_await write_queue.Write(
                {outbound_frame.data(), outbound_frame.size()});
            if (alive.expired()) {
              co_return;
            }
          }
        } catch (const std::exception& e) {
          if (alive.expired()) {
            co_return;
          }
          LOG_WARNING(logger_)
              << "OPC UA service frame handling failed"
              << LOG_TAG("RequestId", request_id) << LOG_TAG("Error", e.what())
              << LOG_TAG("Peer", peer_);
        } catch (...) {
          if (alive.expired()) {
            co_return;
          }
          LOG_WARNING(logger_)
              << "OPC UA service frame handling failed"
              << LOG_TAG("RequestId", request_id) << LOG_TAG("Peer", peer_);
        }
        FinishServiceFrame();
      });
}

Awaitable<void> TcpConnection::WaitForServiceFrames() {
  if (pending_service_frames_ == 0 || !service_frames_drained_.has_value()) {
    co_return;
  }
  co_await service_frames_drained_->Wait();
}

void TcpConnection::FinishServiceFrame() {
  if (pending_service_frames_ == 0) {
    return;
  }

  --pending_service_frames_;
  if (pending_service_frames_ == 0 && service_frames_drained_.has_value()) {
    service_frames_drained_->Complete();
  }
}

void TcpConnection::RecordEgress(std::size_t bytes) {
  if (egress_budget)
    egress_budget->Record(bytes);
}

void TcpConnection::ArmHandshakeTimeout() {
  if (handshake_timeout.is_zero())
    return;
  PostDelayedTask(
      transport.get_executor(),
      std::chrono::microseconds{handshake_timeout.InMicroseconds()},
      [this, alive = std::weak_ptr{alive_}] {
        if (alive.expired() || handshake_complete_)
          return;
        LOG_WARNING(logger_)
            << "OPC UA handshake not completed in time; closing connection"
            << LOG_TAG("Peer", peer_);
        // Closing the transport fails the read Run() is parked in, which
        // ends the connection through its normal path.
        CoSpawn(transport.get_executor(), [this, alive]() -> Awaitable<void> {
          if (alive.expired())
            co_return;
          [[maybe_unused]] auto result = co_await transport.close();
        });
      });
}

Awaitable<bool> TcpConnection::WriteErrorAndClose(
    transport::WriteQueue& write_queue,
    Status error,
    std::string reason) {
  LOG_WARNING(logger_) << "Rejecting OPC UA binary frame; closing connection"
                       << LOG_TAG("Reason", reason) << LOG_TAG("Peer", peer_);
  const auto encoded =
      EncodeErrorMessage({.error = error, .reason = std::move(reason)});
  [[maybe_unused]] auto write_result =
      co_await write_queue.Write({encoded.data(), encoded.size()});
  co_return false;
}

}  // namespace opcua::binary
