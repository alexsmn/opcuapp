#pragma once

#include "opcua/base/any_executor.h"

#include "opcua/base/async_completion.h"
#include "opcua/base/awaitable.h"
#include "opcua/message.h"
#include "opcua/server/service_handler.h"
#include "opcua/services/operation_limits.h"
#include "opcua/services/service_callbacks.h"
#include "opcua/session/server_session.h"
#include "opcua/session/server_session_manager.h"
#include "opcua/types/date_time.h"

#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>

namespace opcua {

struct ConnectionState {
  std::optional<NodeId> authentication_token;
  bool closed = false;
  // SecureChannel binding for this connection. Set by the binary transport
  // when the channel negotiated a secure policy: `secure_channel` is true and
  // `client_certificate` holds the client application instance certificate
  // (DER) presented during OpenSecureChannel. Both stay default under
  // SecurityPolicy=None and for the WS/TLS transport.
  bool secure_channel = false;
  ByteString client_certificate;
  // Remote network peer of this connection ("address:port"), captured by the
  // transport at accept time. Empty when the transport has no network peer.
  // Carried into session and per-request logs (the OTel `client.address`
  // equivalent) so records can be correlated to the originating client.
  std::string peer;
};

// Context of a RegisterServer/RegisterServer2 request. The security part lets
// the handler enforce that only trusted callers register discovery entries
// (OPC UA Part 4 §5.5.5; Part 2 §4 security objectives): `channel_secure` is
// true when the request arrived on a Sign/SignAndEncrypt SecureChannel;
// `client_certificate` holds the caller's application instance certificate
// (DER), if presented. `server_capabilities` carries the union of the
// ServerCapabilityIdentifiers from a RegisterServer2 request's
// discoveryConfiguration (OPC UA Part 4 §5.5.6, Part 12 Annex D; empty for
// plain RegisterServer).
struct RegisterServerContext {
  bool channel_secure = false;
  ByteString client_certificate;
  std::vector<std::string> server_capabilities;
};

struct ServerRuntimeContext {
  AnyExecutor executor;
  ServerSessionManager& session_manager;
  ServiceCallbacks callbacks;
  std::vector<EndpointDescription> endpoints;
  OperationLimits operation_limits;
  // When set, a connection whose SecureChannel is not secured is served the
  // discovery services only -- FindServers and GetEndpoints -- and every other
  // request answers Bad_SecurityModeInsufficient. That is a DiscoveryEndpoint
  // with no message security beside session endpoints that require it (OPC UA
  // Part 4 §5.5.1 Overview,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.1). Only for
  // a transport that sets ConnectionState::secure_channel: the WebSocket
  // transport never does.
  bool require_secure_channel_for_sessions = false;
  // Per-session subscription quotas (see SubscriptionLimits); unlimited by
  // default.
  SubscriptionLimits subscription_limits;
  std::function<DateTime()> now = &DateTime::Now;
  // Optional override for delayed task scheduling. Defaults to
  // boost::asio::steady_timer-based posting when null.
  std::function<void(Duration, std::function<void()>)> post_delayed_task;
  // Optional RegisterServer handler (the aggregating proxy registers
  // downstreams here). When null the server rejects RegisterServer (it is not a
  // discovery server). OPC UA Part 4 §5.5.5 RegisterServer.
  std::function<Status(const RegisteredServer&, const RegisterServerContext&)>
      register_server;
  // Optional snapshot of the servers currently registered via RegisterServer.
  // When set, FindServers also returns these registrations (synthesized
  // ApplicationDescriptions), so clients can discover other site tiers
  // through this server — the discovery-server role of OPC UA Part 4 §5.5.2
  // FindServers. The server's own endpoints win on application_uri collision.
  std::function<std::vector<RegisteredServer>()> registered_servers;
};

class ServerRuntime {
 public:
  explicit ServerRuntime(ServerRuntimeContext&& context);
  ~ServerRuntime();

  // `trace_parent` is the W3C traceparent extracted from the request header
  // (RequestHeader.additionalHeader); when non-empty it overrides the session
  // context's trace id for this request, so service callbacks see the
  // caller's trace. Empty (the default, and what transports without header
  // propagation pass) keeps the session context untouched.
  // `on_behalf_of` is the header's onBehalfOf entry (null = absent); it is
  // copied into the service context unexamined (ServiceContext::on_behalf_of).
  [[nodiscard]] Awaitable<ResponseBody> Handle(ConnectionState& connection,
                                               RequestBody request,
                                               std::string trace_parent = {},
                                               NodeId on_behalf_of = {});
  void Detach(ConnectionState& connection);

 private:
  using SessionMap = std::unordered_map<NodeId, std::shared_ptr<ServerSession>>;

  [[nodiscard]] ServerSession* FindSession(
      const NodeId& authentication_token) const;
  [[nodiscard]] ServerSession* FindAttachedSession(
      const ConnectionState& connection) const;
  void ForgetSession(const NodeId& authentication_token);

  // A Publish request parked by Handle(). `evicted` is set when a newer
  // request pushed this one past SubscriptionLimits::
  // max_publish_requests_per_session; the parked request then answers
  // Bad_TooManyPublishRequests. `wake` is the wait it is parked on, if any,
  // so ReleasePublish() can wake the request that becomes the oldest.
  struct PendingPublish {
    const ConnectionState* connection = nullptr;
    bool evicted = false;
    std::shared_ptr<base::AsyncCompletion> wake;
  };
  // Queues a Publish for `authentication_token`, evicting the oldest queued one
  // when the session is at its limit. The caller must Release() it.
  std::shared_ptr<PendingPublish> AdmitPublish(
      const NodeId& authentication_token,
      const ConnectionState& connection);
  // Dequeues `pending` and wakes the request that is then the oldest, which
  // is now the one allowed to take a response.
  void ReleasePublish(const NodeId& authentication_token,
                      const std::shared_ptr<PendingPublish>& pending);
  // Whether `pending` is the oldest Publish queued for the session: only that
  // one may take a response (OPC UA Part 4 §5.14.1.4 Functions,
  // DequeuePublishReq(): "first-in first-out order",
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.1.4).
  [[nodiscard]] bool IsOldestPublish(
      const NodeId& authentication_token,
      const std::shared_ptr<PendingPublish>& pending) const;
  // Releases an admitted Publish when the coroutine handling it ends, by
  // whichever co_return. A nested class rather than one local to Handle():
  // GCC denies a local class the enclosing member function's access to
  // private members, which Clang grants.
  struct PublishReleaseGuard {
    ServerRuntime& runtime;
    const NodeId& token;
    const std::shared_ptr<PendingPublish>& pending;
    ~PublishReleaseGuard() { runtime.ReleasePublish(token, pending); }
  };
  void RemoveSessionSubscriptions(const NodeId& authentication_token);
  [[nodiscard]] Awaitable<ResponseBody> HandleActivateSession(
      ConnectionState& connection,
      ActivateSessionRequest request);
  [[nodiscard]] ResponseBody HandleFindServers(
      const FindServersRequest& request) const;
  [[nodiscard]] ResponseBody HandleGetEndpoints(
      const GetEndpointsRequest& request) const;
  [[nodiscard]] ResponseBody HandleRegisterServer(
      const ConnectionState& connection,
      const RegisterServerRequest& request) const;
  [[nodiscard]] ResponseBody HandleRegisterServer2(
      const ConnectionState& connection,
      const RegisterServer2Request& request) const;
  // A Call. ConditionType's ConditionRefresh and ConditionRefresh2 are
  // answered here when `callbacks_.condition_refresh` is enabled, since they
  // act on the caller's own subscriptions; every other method goes to the
  // Call callback as before, in one request, and the results keep the
  // request's order.
  [[nodiscard]] Awaitable<ResponseBody> HandleCall(
      const ConnectionState& connection,
      ua::CallRequest request,
      const std::string& trace_parent,
      const NodeId& on_behalf_of);
  // One ConditionRefresh (`method.method_id` i=3875) or ConditionRefresh2
  // (i=12912) for the session attached to `connection`: OPC UA Part 9 §5.5.7
  // ConditionRefresh Method,
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.7, and §5.5.8
  // ConditionRefresh2 Method,
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.8.
  [[nodiscard]] Awaitable<ua::CallMethodResult> HandleConditionRefresh(
      const ConnectionState& connection,
      ua::CallMethodRequest method);
  // Queues a RefreshRequiredEvent into every event item of every session (OPC
  // UA Part 9 §4.5 Condition state synchronization,
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/4.5).
  void QueueRefreshRequired();
  // A refresh bracket or RefreshRequired event of type `event_type_id`, raised
  // by the Server object, with an EventId of its own.
  [[nodiscard]] Event MakeRefreshEvent(NumericId event_type_id,
                                       std::u16string message);
  [[nodiscard]] Awaitable<ServiceResponse> HandleServiceRequest(
      const ServerSession& session,
      ServiceRequest request,
      const std::string& trace_parent,
      const NodeId& on_behalf_of) const;
  // Reads the EURange Property of each node in `nodes` that is set, as the
  // session's user: a TranslateBrowsePathsToNodeIds for "0:EURange" under
  // HasProperty, then a Read of its Value. An entry is nullopt where the node
  // is unset or has no readable Range. Used by a PercentDeadband, which is
  // "the percentage of the EURange" (OPC UA Part 8 §7.2 PercentDeadband,
  // https://reference.opcfoundation.org/Core/Part8/v105/docs/7.2; EURange is
  // the AnalogItemType Property of §5.3.2,
  // https://reference.opcfoundation.org/Core/Part8/v105/docs/5.3.2).
  [[nodiscard]] Awaitable<std::vector<std::optional<ua::Range>>> ReadEuRanges(
      const ServerSession& session,
      std::vector<std::optional<NodeId>> nodes,
      const std::string& trace_parent,
      const NodeId& on_behalf_of) const;
  // Waits `delay`, or less: Detach(connection) ends the wait at once. A
  // Publish parks here between polls, and one parked when its connection
  // closed used to sleep out its whole keep-alive -- and, because the frame
  // and its completion reference each other, never finish at all once the
  // timer was torn down. On Windows an io_context waits for every such
  // coroutine at destruction, so the server's shutdown hung
  // (WebSocketServerTest.PublishDoesNotBlockCreateMonitoredItemsOnSameSocket,
  // opcuapp runs 36305338396 through 36328711074).
  // A parked Publish passes itself as `pending`, which ReleasePublish() can
  // then wake as soon as it becomes the oldest.
  [[nodiscard]] Awaitable<void> DelayWhileAttached(
      const ConnectionState& connection,
      Duration delay,
      std::shared_ptr<PendingPublish> pending = nullptr);
  // Parks `pending`, a Publish that is not the oldest queued for its session,
  // until something wakes it: ReleasePublish() or an eviction in AdmitPublish()
  // when it becomes the oldest, or Detach() when its connection goes. No timer:
  // nothing else can make it the oldest.
  [[nodiscard]] Awaitable<void> ParkWhileAttached(
      const ConnectionState& connection,
      std::shared_ptr<PendingPublish> pending);

  SessionMap sessions_;
  std::unordered_map<SubscriptionId, NodeId> subscription_owners_;
  // The waits DelayWhileAttached() has parked, by connection, for Detach().
  std::unordered_multimap<const ConnectionState*,
                          std::shared_ptr<base::AsyncCompletion>>
      connection_waits_;
  std::unordered_map<NodeId, std::deque<std::shared_ptr<PendingPublish>>>
      pending_publishes_;
  SubscriptionId next_subscription_id_ = 1;

  AnyExecutor executor_;
  ServerSessionManager& session_manager_;
  ServiceCallbacks callbacks_;
  std::vector<EndpointDescription> endpoints_;
  OperationLimits operation_limits_;
  bool require_secure_channel_for_sessions_;
  SubscriptionLimits subscription_limits_;
  std::function<DateTime()> now_;
  std::function<void(Duration, std::function<void()>)> post_delayed_task_;
  std::function<Status(const RegisteredServer&, const RegisterServerContext&)>
      register_server_;
  std::function<std::vector<RegisteredServer>()> registered_servers_;
  // Counter mixed into the EventIds MakeRefreshEvent issues.
  UInt64 refresh_event_serial_ = 0;
  // Expires with this runtime, so a RefreshRequired posted to the executor
  // before destruction does not run after it.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  // Keeps `callbacks_.condition_refresh`'s RefreshRequired handler installed.
  std::shared_ptr<void> refresh_required_subscription_;
};

}  // namespace opcua
