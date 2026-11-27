#include "opcua/client/client_session.h"

#include "opcua/base/test/awaitable_test.h"
#include "opcua/base/test/scoped_log_capture.h"
#include "opcua/base/test/test_executor.h"
#include "opcua/monitored/monitored_item.h"
#include "opcua/transport/binary/secure_channel.h"
#include "opcua/transport/binary/service_codec.h"
#include "opcua/types/data_value.h"
#include "opcua/types/test/status_matchers.h"
#include "opcua/types/variant.h"
#include "transport/transport_factory.h"

#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using opcua::ClientSession;

class UnusedTransportFactory final : public transport::TransportFactory {
 public:
  transport::expected<transport::any_transport> CreateTransport(
      const transport::TransportString& /*transport_string*/,
      const transport::executor& /*executor*/,
      const transport::log_source& /*log*/) override {
    ADD_FAILURE() << "Unexpected transport construction";
    return transport::ERR_INVALID_ARGUMENT;
  }
};

struct ScriptedState {
  std::deque<std::string> incoming;
  std::vector<std::string> writes;
  bool opened = false;
  bool closed = false;
  // When set, a read with nothing scripted parks until the transport is
  // destroyed instead of answering end of stream -- a peer that went quiet on
  // an open socket, which is the read a reconnect has to tear down.
  bool park_when_empty = false;
};

class ScriptedTransport {
 public:
  ScriptedTransport(transport::executor executor,
                    std::shared_ptr<ScriptedState> state)
      : executor_{std::move(executor)},
        state_{std::move(state)},
        parked_{std::make_shared<boost::asio::steady_timer>(executor_)} {
    parked_->expires_at(boost::asio::steady_timer::time_point::max());
  }
  // Destroying the transport is how this codebase cancels a read in flight, so
  // this is what releases a parked read. A moved-from instance holds no timer.
  ~ScriptedTransport() {
    if (parked_) {
      parked_->cancel();
    }
  }
  ScriptedTransport(ScriptedTransport&&) = default;
  ScriptedTransport& operator=(ScriptedTransport&&) = default;
  ScriptedTransport(const ScriptedTransport&) = delete;
  ScriptedTransport& operator=(const ScriptedTransport&) = delete;

  transport::awaitable<transport::error_code> open() {
    state_->opened = true;
    co_return transport::OK;
  }

  transport::awaitable<transport::error_code> close() {
    state_->closed = true;
    co_return transport::OK;
  }

  transport::awaitable<transport::expected<transport::any_transport>> accept() {
    co_return transport::ERR_NOT_IMPLEMENTED;
  }

  transport::awaitable<transport::expected<size_t>> read(std::span<char> data) {
    if (state_->incoming.empty()) {
      if (!state_->park_when_empty) {
        co_return size_t{0};
      }
      // Touch only locals once parked: the transport may be gone on resume.
      auto parked = parked_;
      boost::system::error_code ec;
      co_await parked->async_wait(
          boost::asio::redirect_error(boost::asio::use_awaitable, ec));
      co_return transport::ERR_ABORTED;
    }
    auto chunk = std::move(state_->incoming.front());
    state_->incoming.pop_front();
    if (chunk.size() > data.size()) {
      co_return transport::ERR_INVALID_ARGUMENT;
    }
    std::ranges::copy(chunk, data.begin());
    co_return chunk.size();
  }

  transport::awaitable<transport::expected<size_t>> write(
      std::span<const char> data) {
    state_->writes.emplace_back(data.begin(), data.end());
    co_return data.size();
  }

  std::string name() const { return "ScriptedTransport"; }
  bool message_oriented() const { return false; }
  bool connected() const { return state_->opened && !state_->closed; }
  bool active() const { return true; }
  transport::executor get_executor() { return executor_; }

 private:
  transport::executor executor_;
  std::shared_ptr<ScriptedState> state_;
  std::shared_ptr<boost::asio::steady_timer> parked_;
};

class ScriptedTransportFactory final : public transport::TransportFactory {
 public:
  explicit ScriptedTransportFactory(std::shared_ptr<ScriptedState> state)
      : state_{std::move(state)} {}

  transport::expected<transport::any_transport> CreateTransport(
      const transport::TransportString& /*transport_string*/,
      const transport::executor& executor,
      const transport::log_source& /*log*/) override {
    return transport::any_transport{ScriptedTransport{executor, state_}};
  }

 private:
  std::shared_ptr<ScriptedState> state_;
};

std::string AsString(const std::vector<char>& bytes) {
  return {bytes.begin(), bytes.end()};
}

constexpr std::uint32_t kChannelId = 42;
constexpr std::uint32_t kTokenId = 1;

std::vector<char> BuildOpenResponseFrame() {
  const opcua::binary::OpenSecureChannelResponse response{
      .response_header = {.request_handle = 1,
                          .service_result = opcua::StatusCode::Good},
      .server_protocol_version = 0,
      .security_token = {.channel_id = kChannelId,
                         .token_id = kTokenId,
                         .created_at = {},
                         .revised_lifetime = 60000},
      .server_nonce = {},
  };
  const opcua::binary::SecureConversationMessage message{
      .frame_header = {.message_type = opcua::binary::MessageType::SecureOpen,
                       .chunk_type = 'F',
                       .message_size = 0},
      .secure_channel_id = kChannelId,
      .asymmetric_security_header =
          opcua::binary::AsymmetricSecurityHeader{
              .security_policy_uri =
                  std::string{opcua::binary::kSecurityPolicyNone},
              .sender_certificate = {},
              .receiver_certificate_thumbprint = {},
          },
      .sequence_header = {.sequence_number = 1, .request_id = 1},
      .body = opcua::binary::EncodeOpenSecureChannelResponseBody(response),
  };
  return opcua::binary::EncodeSecureConversationMessage(message);
}

std::vector<char> BuildServiceResponseFrame(std::uint32_t request_id,
                                            std::uint32_t request_handle,
                                            opcua::ResponseBody body) {
  const auto encoded =
      opcua::binary::EncodeServiceResponse(request_handle, std::move(body));
  const opcua::binary::SecureConversationMessage message{
      .frame_header = {.message_type =
                           opcua::binary::MessageType::SecureMessage,
                       .chunk_type = 'F',
                       .message_size = 0},
      .secure_channel_id = kChannelId,
      .asymmetric_security_header = std::nullopt,
      .symmetric_security_header =
          opcua::binary::SymmetricSecurityHeader{.token_id = kTokenId},
      .sequence_header = {.sequence_number = request_id + 1,
                          .request_id = request_id},
      .body = encoded.value(),
  };
  return opcua::binary::EncodeSecureConversationMessage(message);
}

void PrimeConnectAndOpen(const std::shared_ptr<ScriptedState>& state) {
  state->incoming.push_back(AsString(opcua::binary::EncodeAcknowledgeMessage(
      {.receive_buffer_size = 65535, .send_buffer_size = 65535})));
  state->incoming.push_back(AsString(BuildOpenResponseFrame()));
}

void PrimeSessionEstablishment(
    const std::shared_ptr<ScriptedState>& state,
    std::vector<opcua::EndpointDescription> server_endpoints = {}) {
  state->incoming.push_back(AsString(BuildServiceResponseFrame(
      /*request_id=*/2, /*request_handle=*/1,
      opcua::ResponseBody{opcua::CreateSessionResponse{
          .status = opcua::StatusCode::Good,
          .session_id = opcua::NodeId{111},
          .authentication_token = opcua::NodeId{222},
          .server_nonce = opcua::ByteString{},
          .revised_timeout = opcua::Duration::FromSeconds(60),
          .server_endpoints = std::move(server_endpoints),
      }})));
  state->incoming.push_back(AsString(BuildServiceResponseFrame(
      /*request_id=*/3, /*request_handle=*/2,
      opcua::ResponseBody{
          opcua::ActivateSessionResponse{.status = opcua::StatusCode::Good}})));
}

// After ActivateSession (request_id 3) the session reads Server_NamespaceArray;
// this is request_id 4 / request_handle 3.
void PrimeNamespaceArray(const std::shared_ptr<ScriptedState>& state) {
  opcua::DataValue value;
  value.value = opcua::Variant{std::vector<std::string>{
      "http://opcfoundation.org/UA/", "http://telecontrol.ru/opcua/scada"}};
  state->incoming.push_back(AsString(BuildServiceResponseFrame(
      /*request_id=*/4, /*request_handle=*/3,
      opcua::ResponseBody{opcua::ua::ReadResponse{
          .response_header = {.service_result = opcua::StatusCode::Good},
          .results = {std::move(value)}}})));
}

// Subscription creation follows the namespace-array read, so its requests are
// request_id 5 / 6 (request_handle 4 / 5).
void PrimeSubscriptionCreation(const std::shared_ptr<ScriptedState>& state) {
  state->incoming.push_back(AsString(BuildServiceResponseFrame(
      /*request_id=*/5, /*request_handle=*/4,
      opcua::ResponseBody{opcua::CreateSubscriptionResponse{
          .status = opcua::StatusCode::Good,
          .subscription_id = 77,
          .revised_publishing_interval_ms = 500.0,
          .revised_lifetime_count = 1200,
          .revised_max_keep_alive_count = 20}})));
  state->incoming.push_back(AsString(BuildServiceResponseFrame(
      /*request_id=*/6, /*request_handle=*/5,
      opcua::ResponseBody{opcua::CreateMonitoredItemsResponse{
          .status = opcua::StatusCode::Good,
          .results = {opcua::MonitoredItemCreateResult{
              .status = opcua::StatusCode::Good,
              .monitored_item_id = 101,
              .revised_sampling_interval_ms = 250.0,
              .revised_queue_size = 1,
          }}}})));
}

// The lines of `log` that contain `needle`, so an assertion on a tag is made
// against the line that carries the message and not the capture as a whole.
std::vector<std::string> LinesContaining(const std::string& log,
                                         std::string_view needle) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < log.size()) {
    std::size_t end = log.find('\n', start);
    if (end == std::string::npos) {
      end = log.size();
    }
    std::string line = log.substr(start, end - start);
    if (line.find(needle) != std::string::npos) {
      lines.push_back(std::move(line));
    }
    start = end + 1;
  }
  return lines;
}

std::vector<opcua::RequestBody> DecodeServiceRequests(
    const std::vector<std::string>& writes) {
  std::vector<opcua::RequestBody> requests;
  for (const auto& write : writes) {
    const std::vector<char> bytes{write.begin(), write.end()};
    auto message = opcua::binary::DecodeSecureConversationMessage(bytes);
    if (!message) {
      continue;
    }
    auto request = opcua::binary::DecodeServiceRequest(message->body);
    if (request) {
      requests.push_back(std::move(request->body));
    }
  }
  return requests;
}

class ClientSessionTest : public ::testing::Test {
 protected:
  opcua::TestExecutor executor_;
  UnusedTransportFactory transport_factory_;
};

TEST_F(ClientSessionTest, InvalidEndpointRejectsAwaitableWithStatus) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);

  auto status = opcua::WaitAwaitable(
      executor_, session->ConnectAsync({.connection_string = "http://host"}));
  EXPECT_EQ(status.code(), opcua::StatusCode::Bad);
}

TEST_F(ClientSessionTest, InvalidEndpointRejectsConnectWithStatus) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);

  auto status = opcua::WaitAwaitable(
      executor_, session->ConnectStatus({.connection_string = "http://host"}));
  EXPECT_EQ(status.code(), opcua::StatusCode::Bad);
}

TEST_F(ClientSessionTest, SessionServiceRejectsInvalidEndpoint) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);
  auto& coroutine_session = *session;

  auto status = opcua::WaitAwaitable(
      executor_,
      coroutine_session.ConnectStatus({.connection_string = "http://host"}));
  EXPECT_EQ(status.code(), opcua::StatusCode::Bad);
}

TEST_F(ClientSessionTest, SessionServiceReportsDisconnectedMetadata) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);
  auto& coroutine_session = *session;

  opcua::Duration ping_delay;
  EXPECT_FALSE(coroutine_session.IsConnected(&ping_delay));
  EXPECT_TRUE(ping_delay.is_zero());
  EXPECT_NE(coroutine_session.GetAccessRights(), 0u);
  EXPECT_FALSE(coroutine_session.IsScada());
  EXPECT_EQ(coroutine_session.GetUserId(), opcua::NodeId{});
  EXPECT_EQ(coroutine_session.GetHostName(), "");
  EXPECT_EQ(coroutine_session.GetSessionDebugger(), nullptr);

  EXPECT_NO_THROW(
      opcua::WaitAwaitable(executor_, coroutine_session.Reconnect()));
  EXPECT_NO_THROW(
      opcua::WaitAwaitable(executor_, coroutine_session.Disconnect()));
}

TEST_F(ClientSessionTest, SessionServiceConnectsClientSession) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  auto& coroutine_session = *session;

  bool state_changed = false;
  auto subscription = coroutine_session.SubscribeSessionStateChanged(
      [&](bool connected, const opcua::Status& status) {
        state_changed = true;
        EXPECT_TRUE(connected);
        EXPECT_EQ(status.code(), opcua::StatusCode::Good);
      });

  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, coroutine_session.Connect({.host = "localhost:4840"})));

  EXPECT_TRUE(state_changed);
  EXPECT_TRUE(coroutine_session.IsConnected());
  EXPECT_TRUE(session->IsConnected());
  // What the client's status bar names the server by.
  EXPECT_EQ(coroutine_session.GetHostName(), "localhost:4840");

  const auto requests = DecodeServiceRequests(state->writes);
  EXPECT_NE(
      std::ranges::find_if(
          requests,
          [](const opcua::RequestBody& body) {
            return std::holds_alternative<opcua::CreateSessionRequest>(body);
          }),
      requests.end());
  EXPECT_NE(
      std::ranges::find_if(
          requests,
          [](const opcua::RequestBody& body) {
            return std::holds_alternative<opcua::ActivateSessionRequest>(body);
          }),
      requests.end());
}

// The unsecured connect runs no discovery, so the anonymous token's policyId
// comes from the endpoints CreateSession returns. open62541 refuses a token
// whose policyId names none of its policies (BadIdentityTokenInvalid), which
// kept this client off it until 2026-11-15 (backlog 1052).
// OPC UA Part 4 §7.40.3 AnonymousIdentityToken,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.40.3
TEST_F(ClientSessionTest, AnonymousTokenNamesTheUnsecuredEndpointsPolicy) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(
      state, {opcua::EndpointDescription{
                 .endpoint_url = "opc.tcp://localhost:4840",
                 .security_mode = opcua::MessageSecurityMode::None,
                 .security_policy_uri =
                     "http://opcfoundation.org/UA/SecurityPolicy#None",
                 .user_identity_tokens = {
                     {.policy_id = "username-policy",
                      .token_type = opcua::UserTokenType::UserName},
                     {.policy_id = "open62541-anonymous-policy",
                      .token_type = opcua::UserTokenType::Anonymous}}}});
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_TRUE(session->IsConnected());

  const auto requests = DecodeServiceRequests(state->writes);
  const auto activate =
      std::ranges::find_if(requests, [](const opcua::RequestBody& body) {
        return std::holds_alternative<opcua::ActivateSessionRequest>(body);
      });
  ASSERT_NE(activate, requests.end());
  EXPECT_EQ(
      std::get<opcua::ActivateSessionRequest>(*activate).user_token_policy_id,
      "open62541-anonymous-policy");
}

TEST_F(ClientSessionTest, ConnectReadsServerNamespaceArray) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);

  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));

  const auto& table = session->namespace_table();
  ASSERT_EQ(table.size(), 2u);
  EXPECT_EQ(table.UriForIndex(0), "http://opcfoundation.org/UA/");
  EXPECT_EQ(table.IndexForUri("http://telecontrol.ru/opcua/scada"), 1);
}

TEST_F(ClientSessionTest, AwaitableServicesReportDisconnected) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);

  auto read_inputs = std::make_shared<const std::vector<opcua::ReadValueId>>(
      std::vector<opcua::ReadValueId>{});
  auto read_result =
      opcua::WaitAwaitable(executor_, session->Read({}, read_inputs));
  EXPECT_THAT(read_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));

  auto write_inputs = std::make_shared<const std::vector<opcua::WriteValue>>(
      std::vector<opcua::WriteValue>{});
  auto write_result =
      opcua::WaitAwaitable(executor_, session->Write({}, write_inputs));
  EXPECT_THAT(write_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));

  auto browse_result = opcua::WaitAwaitable(executor_, session->Browse({}, {}));
  EXPECT_THAT(browse_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));

  auto translate_result =
      opcua::WaitAwaitable(executor_, session->TranslateBrowsePaths({}));
  EXPECT_THAT(translate_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));

  auto call_result =
      opcua::WaitAwaitable(executor_, session->Call({}, {}, {}, {}));
  EXPECT_EQ(call_result.status().code(),
            opcua::StatusCode::Bad_NoCommunication);
}

// Backlog 895: the OPC UA login announced "reconnecting" and never did --
// ReconnectAsync was empty, and a dead stream was never even reported. Now the
// loss is reported as a disconnect, and Reconnect repeats the original connect
// over a fresh stack.
TEST_F(ClientSessionTest, ReconnectsAfterTheStreamIsLost) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);

  std::vector<std::pair<bool, opcua::StatusCode>> state_changes;
  auto subscription = session->SubscribeSessionStateChanged(
      [&](bool connected, const opcua::Status& status) {
        state_changes.emplace_back(connected, status.code());
      });

  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_TRUE(session->IsConnected());

  // Nothing more is scripted, so the next response read hits end of stream.
  auto read_inputs = std::make_shared<const std::vector<opcua::ReadValueId>>(
      std::vector<opcua::ReadValueId>{{.node_id = opcua::NodeId{1}}});
  auto read_result =
      opcua::WaitAwaitable(executor_, session->Read({}, read_inputs));
  EXPECT_THAT(read_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));
  executor_.Poll();

  EXPECT_FALSE(session->IsConnected());
  ASSERT_FALSE(state_changes.empty());
  EXPECT_EQ(state_changes.back(),
            std::pair(false, opcua::StatusCode::Bad_NoCommunication));

  // The server is back: a fresh connection answers the handshake again.
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);
  ASSERT_NO_THROW(opcua::WaitAwaitable(executor_, session->Reconnect()));

  EXPECT_TRUE(session->IsConnected());
  EXPECT_EQ(state_changes.back(), std::pair(true, opcua::StatusCode::Good));
  const auto requests = DecodeServiceRequests(state->writes);
  EXPECT_EQ(
      std::ranges::count_if(
          requests,
          [](const opcua::RequestBody& body) {
            return std::holds_alternative<opcua::CreateSessionRequest>(body);
          }),
      2);
}

// A session that lost its stream and is connected again -- through Connect,
// as an aggregating proxy's reconnect loop does -- must close the views of the
// subscription that died with the stream. Left open, they wait for ever on a
// subscription the new stack knows nothing about, and the proxy's re-routing of
// monitored items (backlog 854) never learns its backend is gone.
TEST_F(ClientSessionTest, ReconnectingClosesTheLostStreamsViews) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  auto subscription = session->CreateSubscription({}, {});
  ASSERT_TRUE(subscription.ok());

  // Nothing more is scripted, so the next response read hits end of stream.
  auto read_inputs = std::make_shared<const std::vector<opcua::ReadValueId>>(
      std::vector<opcua::ReadValueId>{{.node_id = opcua::NodeId{1}}});
  (void)opcua::WaitAwaitable(executor_, session->Read({}, read_inputs));
  executor_.Poll();
  ASSERT_FALSE(session->IsConnected());

  // The server is back, and the owner connects again.
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_TRUE(session->IsConnected());

  // ReadNext(0) answers a closed view's status at once and an open view's
  // empty batch, so it tells the two apart without waiting.
  const auto next =
      opcua::WaitAwaitable(executor_, (*subscription)->ReadNext(0));
  EXPECT_THAT(next,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));
}

// A reconnect timer that fires after the operator disconnected must not sign
// them back in.
TEST_F(ClientSessionTest, ReconnectAfterDisconnectDoesNothing) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_NO_THROW(opcua::WaitAwaitable(executor_, session->Disconnect()));

  const size_t writes_before = state->writes.size();
  ASSERT_NO_THROW(opcua::WaitAwaitable(executor_, session->Reconnect()));

  EXPECT_FALSE(session->IsConnected());
  EXPECT_EQ(state->writes.size(), writes_before);
}

// A subscription needs a live session, like every other service. One handed
// out while disconnected built its protocol subscription on the null channel at
// the first AddItems and crashed the process: an aggregating proxy re-routing
// items to a downstream still reconnecting did exactly that (2026-10-26).
TEST_F(ClientSessionTest, SubscriptionOnADisconnectedSessionIsRefused) {
  auto session = std::make_shared<ClientSession>(executor_, transport_factory_);

  auto subscription = session->CreateSubscription({}, {});

  EXPECT_THAT(subscription,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));
}

// A view that has been closed -- by its consumer, or by the session when it
// dropped -- answers AddItems with the reason, instead of promising Good for an
// item that will never be created.
TEST_F(ClientSessionTest, AddItemsOnAClosedViewIsRefused) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  auto subscription = session->CreateSubscription({}, {});
  ASSERT_TRUE(subscription.ok());

  (*subscription)->Close(opcua::StatusCode::Bad_NoCommunication);
  const auto results = opcua::WaitAwaitable(
      executor_,
      (*subscription)
          ->AddItems({opcua::MonitoredItemCreateRequest{
              .item_to_monitor = {.node_id = opcua::NodeId{1},
                                  .attribute_id = opcua::AttributeId::Value},
              .requested_parameters = {.client_handle = 1}}}));

  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0].status.code(), opcua::StatusCode::Bad_NoCommunication);
}

// A monitored item's whole lifecycle must reach the wire: creating the first
// item lazily opens the server-side subscription, adding it issues
// CreateMonitoredItems, and dropping it issues DeleteMonitoredItems. The last
// leg is the one worth pinning — a subscription that never sends the delete
// leaks the item's server-side binding for the life of the session.
//
// Rewritten from the removed scada::LegacyMonitoredItemAdapter onto the
// MonitoredItemSubscription boundary that replaced it; the assertion is
// unchanged.
TEST_F(ClientSessionTest, MonitoredItemLifecycleReachesTheWire) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);
  PrimeSubscriptionCreation(state);

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);

  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));

  auto subscription = session->CreateSubscription({}, {});
  ASSERT_TRUE(subscription.ok());

  const auto results = opcua::WaitAwaitable(
      executor_,
      (*subscription)
          ->AddItems({opcua::MonitoredItemCreateRequest{
              .item_to_monitor = {.node_id = opcua::NodeId{1},
                                  .attribute_id = opcua::AttributeId::Value},
              .requested_parameters = {.client_handle = 1,
                                       .sampling_interval_ms = 250,
                                       .queue_size = 1}}}));
  ASSERT_EQ(results.size(), 1u);
  Drain(executor_);

  const opcua::MonitoredItemId item_id = results[0].monitored_item_id;
  opcua::WaitAwaitable(executor_,
                       (*subscription)->RemoveItems(std::span{&item_id, 1}));
  Drain(executor_);

  const auto requests = DecodeServiceRequests(state->writes);
  EXPECT_NE(
      std::ranges::find_if(
          requests,
          [](const opcua::RequestBody& body) {
            return std::holds_alternative<opcua::CreateSubscriptionRequest>(
                body);
          }),
      requests.end());
  EXPECT_NE(
      std::ranges::find_if(
          requests,
          [](const opcua::RequestBody& body) {
            return std::holds_alternative<opcua::CreateMonitoredItemsRequest>(
                body);
          }),
      requests.end());
  EXPECT_NE(
      std::ranges::find_if(requests,
                           [](const opcua::RequestBody& body) {
                             return std::holds_alternative<
                                 opcua::ua::DeleteMonitoredItemsRequest>(body);
                           }),
      requests.end());
}

// Replacing a stack while a request is still waiting on it must leave that
// stack alive until the request's coroutines have unwound. The read loop is a
// detached coroutine parked in the old transport's read; tearing the stack down
// fails that read, and the loop then resumes on its ClientChannel to log the
// failure and settle the waiting request. When the stack was freed
// synchronously that resumption ran on a destroyed channel: the warning
// printed a freed `Endpoint` and the heap writes after it corrupted malloc's
// lists. The demo's proxy and historian crashed that way three times in
// November 2026 (SIGABRT "malloc(): unaligned tcache chunk detected",
// SIGSEGV, SIGABRT "malloc(): unsorted double linked list corrupted"). An ASan
// build reports the old shape as a heap-use-after-free; a plain build checks
// the observable half -- the request is answered, and the warning names the
// peer it was talking to.
TEST_F(ClientSessionTest,
       ReconnectingUnderAnInFlightRequestKeepsItsStackAlive) {
  auto state = std::make_shared<ScriptedState>();
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);
  state->park_when_empty = true;

  ScriptedTransportFactory transport_factory{state};
  auto session = std::make_shared<ClientSession>(executor_, transport_factory);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_TRUE(session->IsConnected());

  // Nothing answers this Read: the read loop parks in the transport's read.
  auto read_inputs = std::make_shared<const std::vector<opcua::ReadValueId>>(
      std::vector<opcua::ReadValueId>{{.node_id = opcua::NodeId{1}}});
  auto pending_read =
      opcua::StartAwaitable(executor_, session->Read({}, read_inputs));
  opcua::Drain(executor_);
  ASSERT_FALSE(pending_read->done);

  // The owner connects again over the live stack, as the aggregating proxy's
  // reconnect loop does, which replaces it.
  const std::weak_ptr<void> old_stack = session->stack_lifetime();
  opcua::ScopedLogCapture log;
  PrimeConnectAndOpen(state);
  PrimeSessionEstablishment(state);
  PrimeNamespaceArray(state);
  ASSERT_NO_THROW(opcua::WaitAwaitable(
      executor_, session->Connect({.host = "localhost:4840"})));
  ASSERT_TRUE(session->IsConnected());

  const auto read_result = opcua::WaitResult(executor_, pending_read);
  EXPECT_THAT(read_result,
              opcua::test::StatusIs(opcua::StatusCode::Bad_NoCommunication));

  const auto lines = LinesContaining(log.str(), "OPC UA response read failed");
  ASSERT_EQ(lines.size(), 1u) << log.str();
  EXPECT_NE(lines[0].find("Endpoint = opc.tcp://localhost:4840"),
            std::string::npos)
      << lines[0];

  // Kept alive only until its coroutines unwound -- not leaked by the read
  // loop's hold on it.
  opcua::Drain(executor_);
  EXPECT_TRUE(old_stack.expired());
}

}  // namespace
