#include "opcua/client/client_session.h"

#include "opcua/base/any_executor.h"
#include "opcua/base/boost_log.h"
#include "opcua/client/client_security.h"
#include "opcua/client/client_subscription.h"
#include "opcua/client/discovery_client.h"
#include "opcua/client/endpoint_selection.h"
#include "opcua/client/endpoint_url.h"
#include "opcua/net/net_executor_adapter.h"
#include "opcua/session/session_types.h"
#include "opcua/transport/binary/crypto.h"
#include "opcua/types/co_result.h"
#include "opcua/types/read_value_id.h"
#include "opcua/types/standard_node_ids.h"
#include "transport/transport_factory.h"
#include "transport/transport_string.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace opcua {

namespace {

BoostLogger logger_{LOG_NAME("OpcUaClientSession")};

// The context's trace id, when it is a W3C traceparent suitable for the
// request-header AdditionalHeader carrier; empty otherwise (legacy UUID trace
// ids never reach the wire header).
// The end user a Write or Call is made for: the one this context already
// acts for, else its own user. On the aggregating proxy the downstream
// context is the operator's own, so the edge can name the operator in its
// audit records; the edge believes it only from a trusted caller.
NodeId OnBehalfOfFrom(const ServiceContext& context) {
  return context.on_behalf_of().is_null() ? context.user_id()
                                          : context.on_behalf_of();
}

std::string TraceParentFrom(const ServiceContext& context) {
  return IsW3CTraceParent(context.trace_id()) ? context.trace_id()
                                              : std::string{};
}

}  // namespace

// static
ClientSession::ParsedEndpoint ClientSession::ParseEndpointUrl(
    const std::string& url) {
  // Delegates to the shared parser so the session and DiscoveryClient agree on
  // how an "opc.tcp://" URL maps to a transport target.
  const ParsedEndpointUrl parsed = ParseOpcTcpUrl(url);
  return ParsedEndpoint{
      .host = parsed.host, .port = parsed.port, .valid = parsed.valid};
}

ClientSession::ClientSession(AnyExecutor executor,
                             transport::TransportFactory& transport_factory)
    : executor_{std::move(executor)},
      any_executor_{executor_},
      transport_factory_{transport_factory} {}

ClientSession::~ClientSession() {
  // A consumer's subscription view can outlive this session, and closing one
  // reaches back into the session (its executor) to release the view's items.
  // Closing them here makes that a no-op, so a late view teardown cannot touch
  // a destroyed session.
  if (default_subscription_)
    default_subscription_->CloseAllViews(StatusCode::Bad_NoCommunication);
  // A coroutine still parked on the stack keeps it alive past this session;
  // abort its transport so that coroutine unwinds now rather than waiting on a
  // socket nobody will ever drain.
  if (stack_)
    stack_->transport->Abort();
}

Awaitable<void> ClientSession::Connect(SessionConnectParams params) {
  (void)co_await ConnectStatus(std::move(params));
}

CoStatus ClientSession::ConnectStatus(SessionConnectParams params) {
  co_return co_await ConnectAsync(std::move(params));
}

Awaitable<void> ClientSession::Disconnect() {
  co_await DisconnectAsync();
}

Awaitable<void> ClientSession::Reconnect() {
  co_await ReconnectAsync();
}

CoStatus ClientSession::ConnectAsync(SessionConnectParams params) {
  last_connect_params_ = params;
  // Use `connection_string` when populated, otherwise compose from `host`.
  std::string endpoint = params.connection_string.empty()
                             ? std::string{"opc.tcp://"} + params.host
                             : params.connection_string;
  const auto parsed = ParseEndpointUrl(endpoint);
  if (!parsed.valid) {
    co_return StatusCode::Bad;
  }

  // Optionally run GetEndpoints discovery to choose the endpoint security
  // before opening the working channel. With the default (Mode::None) this is
  // skipped entirely and the connection uses SecurityPolicy=None, preserving
  // the legacy behaviour and leaving non-secure callers unaffected.
  std::optional<binary::ClientSecureChannel::Security> security;
  ByteString expected_server_certificate;
  std::vector<EndpointDescription> discovered_endpoints;
  std::optional<EndpointDescription> chosen_endpoint;
  if (params.security.mode != SessionSecuritySettings::Mode::None) {
    auto discovered =
        co_await DiscoverAndSelectEndpoint(endpoint, params.security);
    if (!discovered.ok()) {
      NotifyStateChanged(false, discovered.status());
      co_return discovered.status();
    }
    // Remember the endpoint's certificate so the session can confirm the server
    // presents the same one in CreateSession.
    expected_server_certificate = discovered->chosen.server_certificate;
    chosen_endpoint = discovered->chosen;
    // And the whole list, so CreateSession can check it against the
    // serverEndpoints the server sends over the established channel.
    discovered_endpoints = std::move(discovered->offered);
    auto built =
        BuildChannelSecurity(discovered->chosen, params.security, parsed.host);
    if (!built.ok()) {
      NotifyStateChanged(false, built.status());
      co_return built.status();
    }
    security = std::move(*built);
  }

  // Capture the client certificate (DER) and a fresh client nonce before the
  // Security is moved into the secure channel below. Both are sent in
  // CreateSession so the server can bind and verify the ActivateSession
  // signature.
  ByteString client_certificate_der;
  ByteString client_nonce;
  const bool secured = security.has_value();
  if (secured) {
    if (auto der = binary::crypto::CertificateDer(security->client_certificate);
        der.ok()) {
      client_certificate_der = std::move(*der);
    }
    if (auto nonce = binary::crypto::GenerateNonce(32); nonce.ok()) {
      client_nonce = std::move(*nonce);
    }
  }

  transport::TransportString ts;
  ts.SetProtocol(transport::TransportString::TCP);
  ts.SetActive(true);
  ts.SetParam(transport::TransportString::kParamHost, parsed.host);
  ts.SetParam(transport::TransportString::kParamPort, parsed.port);

  const transport::executor net_executor{executor_};
  auto transport_result = transport_factory_.CreateTransport(
      ts, net_executor, transport::log_source{});
  if (!transport_result.ok()) {
    co_return StatusCode::Bad_NoCommunication;
  }

  endpoint_url_ = std::move(endpoint);
  // Connecting over a previous stack -- an owner whose stream failed
  // (OnStreamFailed) reconnecting through Connect rather than Reconnect, as
  // the aggregating proxy does -- drops it first, exactly as ReconnectAsync
  // does. That closes its subscription's views, so their consumers see the
  // loss instead of waiting on a subscription that died with the stream, and
  // leaves nothing pointing at the channel replaced below. The proxy's
  // re-routing of monitored items (backlog 854) waits on exactly that close;
  // without it the in-place reconnect left every routed item silent.
  if (stack_)
    Reset();
  // Held locally as well as in `stack_` for the whole connect: a Reset() that
  // lands while CreateSession is in flight must not free the stack under it.
  const auto stack = std::make_shared<Stack>();
  stack->transport =
      std::make_unique<binary::ClientTransport>(binary::ClientTransportContext{
          .transport = std::move(*transport_result),
          .endpoint_url = endpoint_url_,
          .limits = {},
      });
  stack->secure_channel =
      security
          ? std::make_unique<binary::ClientSecureChannel>(*stack->transport,
                                                          std::move(*security))
          : std::make_unique<binary::ClientSecureChannel>(*stack->transport);
  stack->connection = std::make_unique<binary::ClientConnection>(
      binary::ClientConnection::Context{
          .transport = *stack->transport,
          .secure_channel = *stack->secure_channel,
      });
  stack->channel = std::make_unique<ClientChannel>(ClientChannel::Context{
      .executor = any_executor_,
      .connection = *stack->connection,
      .endpoint_url = endpoint_url_,
      // Posted, never run inline: the channel's read loop is on the stack, and
      // a state-change observer may well react by reconnecting, which tears
      // the channel down (backlog 895). Captures nothing of `this`: the read
      // loop holds the stack, so it can outlive this session.
      .on_stream_failed =
          [executor = any_executor_, weak_session = weak_from_this(),
           generation = stack_generation_] {
            CoSpawn(executor, weak_session,
                    [generation](std::shared_ptr<ClientSession> self)
                        -> Awaitable<void> {
                      self->OnStreamFailed(generation);
                      co_return;
                    });
          },
      .lifetime = stack,
  });
  stack->session =
      std::make_unique<ClientProtocolSession>(ClientProtocolSession::Context{
          .connection = *stack->connection,
          .channel = *stack->channel,
      });
  stack_ = stack;

  ClientProtocolSession::Identity identity;
  if (!params.user_name.empty()) {
    identity.user_name = params.user_name;
    identity.password = params.password;
  }
  identity.locale_ids = params.locale_ids;

  // For a secured channel, supply the credentials and a signer that produces
  // the ActivateSession signature from the secure channel's client key. The
  // channel outlives this Create() call (torn down later in Reset()).
  ClientProtocolSession::ClientCredentials credentials;
  if (secured) {
    credentials.certificate = std::move(client_certificate_der);
    credentials.nonce = std::move(client_nonce);
    credentials.expected_server_certificate =
        std::move(expected_server_certificate);
    credentials.discovered_endpoints = std::move(discovered_endpoints);
    credentials.chosen_endpoint = std::move(chosen_endpoint);
    credentials.signer = [channel = stack->secure_channel.get()](
                             const ByteString& server_certificate,
                             const ByteString& server_nonce)
        -> StatusOr<ClientProtocolSession::ClientSignatureData> {
      std::vector<std::uint8_t> data;
      data.reserve(server_certificate.size() + server_nonce.size());
      const auto append = [&data](const ByteString& bytes) {
        data.insert(
            data.end(), reinterpret_cast<const std::uint8_t*>(bytes.data()),
            reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size());
      };
      append(server_certificate);
      append(server_nonce);
      auto signature = channel->SignClientData(data);
      if (!signature.ok()) {
        return StatusOr<ClientProtocolSession::ClientSignatureData>{
            signature.status()};
      }
      return StatusOr<ClientProtocolSession::ClientSignatureData>{
          ClientProtocolSession::ClientSignatureData{
              .algorithm = std::move(signature->algorithm),
              .signature = std::move(signature->signature)}};
    };
  }

  const auto status = co_await stack->session->Create(
      Duration::FromMinutes(10), std::move(identity), std::move(credentials));
  if (status.bad()) {
    Reset();
    NotifyStateChanged(false, status);
    co_return status;
  }
  is_connected_ = true;
  // Best-effort: learn the server's namespace layout before reporting success.
  co_await ReadNamespaceArray();
  NotifyStateChanged(true, Status{StatusCode::Good});
  co_return StatusCode::Good;
}

Awaitable<void> ClientSession::ReadNamespaceArray() {
  std::vector<ReadValueId> inputs = {
      {.node_id = NodeId{id::Server_NamespaceArray},
       .attribute_id = AttributeId::Value}};
  const std::shared_ptr<Stack> stack = stack_;
  auto result = co_await stack->session->Read(std::move(inputs));
  if (!result.ok() || result->empty()) {
    const Status status =
        result.ok() ? Status{StatusCode::Bad} : result.status();
    LOG_INFO(logger_) << "OPC UA NamespaceArray read failed"
                      << LOG_TAG("Status", ToString(status));
    co_return;
  }
  namespace_table_ = NamespaceTable::FromVariant(result->front().value);
  LOG_INFO(logger_) << "OPC UA NamespaceArray read"
                    << LOG_TAG("NamespaceCount", namespace_table_.size());
  co_return;
}

CoStatusOr<ClientSession::DiscoveredEndpoint>
ClientSession::DiscoverAndSelectEndpoint(
    const std::string& endpoint_url,
    const SessionSecuritySettings& settings) {
  using Result = StatusOr<DiscoveredEndpoint>;
  DiscoveryClient discovery{executor_, transport_factory_};
  auto endpoints = co_await discovery.GetEndpoints(endpoint_url);
  if (!endpoints.ok()) {
    co_return Result{endpoints.status()};
  }
  auto chosen = SelectEndpoint(*endpoints, ToSecurityPreference(settings),
                               CapabilitiesFor(settings));
  if (!chosen.ok()) {
    co_return Result{chosen.status()};
  }
  co_return Result{DiscoveredEndpoint{.chosen = std::move(*chosen),
                                      .offered = std::move(*endpoints)}};
}

Awaitable<void> ClientSession::DisconnectAsync() {
  last_connect_params_.reset();
  if (!stack_) {
    co_return;
  }
  const std::shared_ptr<Stack> stack = stack_;
  co_await stack->session->Close();
  Reset();
  NotifyStateChanged(false, Status{StatusCode::Good});
}

Awaitable<void> ClientSession::ReconnectAsync() {
  // Nothing to repeat before the first Connect, or after a Disconnect; and a
  // session that is up needs no reconnecting.
  if (!last_connect_params_ || is_connected_)
    co_return;

  // The old stack is dead -- its channel reported the stream lost, or its
  // connect failed -- so drop it without a CloseSession round trip that could
  // only time out. The server expires the abandoned session on its own
  // timeout (OPC UA Part 4 §5.7.2 CreateSession, revisedSessionTimeout,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2).
  if (stack_)
    Reset();

  // ConnectAsync reports the outcome through the state-change signal either
  // way, so a failed attempt re-arms the owner's reconnect loop by itself.
  SessionConnectParams params = *last_connect_params_;
  (void)co_await ConnectAsync(std::move(params));
}

void ClientSession::OnStreamFailed(std::uint64_t generation) {
  if (generation != stack_generation_ || !is_connected_)
    return;
  is_connected_ = false;
  NotifyStateChanged(false, Status{StatusCode::Bad_NoCommunication});
}

void ClientSession::DropSubscription(Status status) {
  if (!default_subscription_)
    return;
  default_subscription_->CloseAllViews(std::move(status));
  default_subscription_.reset();
}

bool ClientSession::IsConnected(Duration* ping_delay) const {
  if (ping_delay) {
    *ping_delay = {};
  }
  return is_connected_;
}

std::uint32_t ClientSession::GetAccessRights() const {
  // TODO: Carry the ActivateSession UserRights back from the server. Until
  // then the adapter reports full rights, matching the pre-existing behaviour.
  return ~std::uint32_t{0};
}

NodeId ClientSession::GetUserId() const {
  return {};
}

std::string ClientSession::GetHostName() const {
  // "host:port" of the endpoint the last connect named, as the gRPC backend's
  // SessionProxy answers with the host it signed in to: the client's status
  // bar, About dialog and connection events show it. Empty before a connect.
  const auto parsed = ParseEndpointUrl(endpoint_url_);
  if (!parsed.valid)
    return {};
  return parsed.host + ":" + std::to_string(parsed.port);
}

boost::signals2::scoped_connection ClientSession::SubscribeSessionStateChanged(
    const SessionStateChangedCallback& callback) {
  return boost::signals2::scoped_connection{
      session_state_changed_.connect(callback)};
}

SessionDebugger* ClientSession::GetSessionDebugger() {
  return nullptr;
}

StatusOr<std::unique_ptr<MonitoredItemSubscription>>
ClientSession::CreateSubscription(
    ServiceContext context,
    MonitoredItemSubscriptionOptions /*options*/) {
  // Like every other service here, a subscription needs a live session. One
  // created while disconnected used to be handed out anyway, and its first
  // AddItems built the protocol subscription on the null channel and crashed
  // the process -- an aggregating proxy re-routing items to a downstream that
  // was still reconnecting did exactly that (2026-10-26).
  if (!is_connected_ || !stack_)
    return Status{StatusCode::Bad_NoCommunication};
  if (!default_subscription_)
    default_subscription_ = ClientSubscription::Create(*this);
  // Stamp this caller's traceparent on the subscription's wire requests, so the
  // server's subscription spans continue the caller's trace. The session shares
  // one subscription across callers, so this is last-writer-wins; with tracing
  // off the traceparent is empty and nothing changes.
  default_subscription_->SetTraceParent(TraceParentFrom(context));
  // One server-side subscription, but a private view per caller: callers are
  // independent consumers and must not drain each other's notifications.
  return default_subscription_->CreateView();
}

CoStatusOr<std::vector<BrowseResult>> ClientSession::Browse(
    ServiceContext context,
    std::vector<BrowseDescription> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result =
      co_await session->Browse(std::move(inputs), TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<BrowsePathResult>> ClientSession::TranslateBrowsePaths(
    std::vector<BrowsePath> inputs,
    std::string trace_parent) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result = co_await session->TranslateBrowsePathsToNodeIds(
      std::move(inputs), std::move(trace_parent));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<DataValue>> ClientSession::Read(
    ServiceContext context,
    std::shared_ptr<const std::vector<ReadValueId>> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto copy = *inputs;
  auto result =
      co_await session->Read(std::move(copy), TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<StatusCode>> ClientSession::Write(
    ServiceContext context,
    std::shared_ptr<const std::vector<WriteValue>> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto copy = *inputs;
  auto result = co_await session->Write(
      std::move(copy), TraceParentFrom(context), OnBehalfOfFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<CallResult> ClientSession::Call(ServiceContext context,
                                           NodeId node_id,
                                           NodeId method_id,
                                           std::vector<Variant> arguments) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result = co_await session->Call(
      std::move(node_id), std::move(method_id), std::move(arguments),
      TraceParentFrom(context), OnBehalfOfFrom(context));
  if (!result.ok()) {
    co_return result.status();
  }
  // The protocol session's richer CallResult narrows to the public one here:
  // the operation status becomes the StatusOr's, and input_argument_results is
  // dropped (see opcua::CallResult).
  if (result->status.bad()) {
    co_return result->status;
  }
  co_return CallResult{std::move(result->output_arguments)};
}

CoStatusOr<std::vector<AddNodesResult>> ClientSession::AddNodes(
    ServiceContext context,
    std::vector<AddNodesItem> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result =
      co_await session->AddNodes(std::move(inputs), TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<StatusCode>> ClientSession::DeleteNodes(
    ServiceContext context,
    std::vector<DeleteNodesItem> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result = co_await session->DeleteNodes(std::move(inputs),
                                              TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<StatusCode>> ClientSession::AddReferences(
    ServiceContext context,
    std::vector<AddReferencesItem> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result = co_await session->AddReferences(std::move(inputs),
                                                TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<std::vector<StatusCode>> ClientSession::DeleteReferences(
    ServiceContext context,
    std::vector<DeleteReferencesItem> inputs) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  auto* session = stack->session.get();
  auto result = co_await session->DeleteReferences(std::move(inputs),
                                                   TraceParentFrom(context));
  if (result.ok()) {
    co_return std::move(*result);
  }
  co_return result.status();
}

CoStatusOr<HistoryReadRawResult> ClientSession::HistoryReadRaw(
    HistoryReadRawDetails details,
    std::string trace_parent) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  co_return co_await stack->session->HistoryReadRaw(std::move(details),
                                                    std::move(trace_parent));
}

CoStatusOr<HistoryReadEventsResult> ClientSession::HistoryReadEvents(
    HistoryReadEventsDetails details,
    std::string trace_parent) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  co_return co_await stack->session->HistoryReadEvents(std::move(details),
                                                       std::move(trace_parent));
}

CoStatusOr<std::vector<StatusCode>> ClientSession::HistoryUpdateData(
    UpdateDataDetails details,
    std::string trace_parent) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  co_return co_await stack->session->HistoryUpdateData(std::move(details),
                                                       std::move(trace_parent));
}

CoStatusOr<std::vector<StatusCode>> ClientSession::HistoryUpdateEvent(
    UpdateEventDetails details,
    std::string trace_parent) {
  if (!is_connected_) {
    co_return Status{StatusCode::Bad_NoCommunication};
  }
  assert(stack_);
  const std::shared_ptr<Stack> stack = stack_;
  co_return co_await stack->session->HistoryUpdateEvent(
      std::move(details), std::move(trace_parent));
}

void ClientSession::Reset() {
  // Views outlive this session object (each consumer holds its own), so tell
  // them the subscription is gone. Otherwise a consumer waiting in ReadNext
  // waits forever instead of seeing the drop and re-arming on reconnect.
  DropSubscription(StatusCode::Bad_NoCommunication);
  // Abort, then let go: the coroutines still parked on this stack resume
  // with Bad_NoCommunication and free it as the last of them unwinds. See
  // `Stack` in the header for why this must not free it here.
  if (stack_) {
    stack_->transport->Abort();
    stack_.reset();
  }
  is_connected_ = false;
  ++stack_generation_;
}

void ClientSession::NotifyStateChanged(bool connected, Status status) {
  session_state_changed_(connected, status);
}

}  // namespace opcua
