#include "opcua/session/server_runtime.h"

#include "opcua/base/any_executor.h"
#include "opcua/base/async_completion.h"
#include "opcua/base/boost_log.h"
#include "opcua/events/event.h"
#include "opcua/types/standard_node_ids.h"
#include "opcua/ua/ua_extension_object_any.h"

#include <boost/asio/post.hpp>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace opcua {

namespace {

BoostLogger logger_{LOG_NAME("ServerRuntime")};

// True when `parameters` ask for a PercentDeadband, which needs the node's
// EURange (OPC UA Part 8 §7.2 PercentDeadband,
// https://reference.opcfoundation.org/Core/Part8/v105/docs/7.2).
bool AsksForPercentDeadband(const MonitoringParameters& parameters) {
  const auto* filter = parameters.filter
                           ? std::get_if<DataChangeFilter>(&*parameters.filter)
                           : nullptr;
  return filter && filter->deadband_type == DeadbandType::Percent;
}

template <typename Response>
Response SessionMissingResponse() {
  return {.status = StatusCode::Bad_SessionIdInvalid};
}

template <>
ResponseBody SessionMissingResponse<ResponseBody>() {
  return ServiceFault{StatusCode::Bad_SessionIdInvalid};
}

// Generated response types carry the service result in the embedded
// ResponseHeader rather than a top-level `status` field. request_handle is left
// 0 — the codec injects the envelope's handle at encode time.
template <>
ua::DeleteSubscriptionsResponse
SessionMissingResponse<ua::DeleteSubscriptionsResponse>() {
  ua::DeleteSubscriptionsResponse response;
  response.response_header.service_result =
      Status{StatusCode::Bad_SessionIdInvalid};
  return response;
}

template <>
ua::SetPublishingModeResponse
SessionMissingResponse<ua::SetPublishingModeResponse>() {
  ua::SetPublishingModeResponse response;
  response.response_header.service_result =
      Status{StatusCode::Bad_SessionIdInvalid};
  return response;
}

template <>
ua::DeleteMonitoredItemsResponse
SessionMissingResponse<ua::DeleteMonitoredItemsResponse>() {
  ua::DeleteMonitoredItemsResponse response;
  response.response_header.service_result =
      Status{StatusCode::Bad_SessionIdInvalid};
  return response;
}

template <>
ua::SetMonitoringModeResponse
SessionMissingResponse<ua::SetMonitoringModeResponse>() {
  ua::SetMonitoringModeResponse response;
  response.response_header.service_result =
      Status{StatusCode::Bad_SessionIdInvalid};
  return response;
}

template <>
ua::TransferSubscriptionsResponse
SessionMissingResponse<ua::TransferSubscriptionsResponse>() {
  ua::TransferSubscriptionsResponse response;
  response.response_header.service_result =
      Status{StatusCode::Bad_SessionIdInvalid};
  return response;
}

bool MatchesStringFilter(std::string_view value,
                         std::span<const std::string> filter) {
  return filter.empty() || std::ranges::find(filter, value) != filter.end();
}

// Scheme prefix of an OPC UA URL (e.g. "opc.tcp" from "opc.tcp://host:4840").
std::string_view UrlScheme(std::string_view url) {
  const auto pos = url.find("://");
  return pos == std::string_view::npos ? std::string_view{}
                                       : url.substr(0, pos);
}

// Authority ("host[:port]") of an OPC UA URL, i.e. everything between "://"
// and the path. Empty when the URL carries no authority.
std::string_view UrlAuthority(std::string_view url) {
  const auto scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos)
    return {};
  const auto authority_start = scheme_end + 3;
  const auto path = url.find('/', authority_start);
  return path == std::string_view::npos
             ? url.substr(authority_start)
             : url.substr(authority_start, path - authority_start);
}

// Host part of an authority, with the port stripped. IPv6 literals keep their
// brackets ("[::1]"); an unbracketed authority holding more than one colon is
// taken to be a bare IPv6 literal with no port ("::").
std::string_view AuthorityHost(std::string_view authority) {
  if (authority.starts_with('[')) {
    const auto closing = authority.find(']');
    return closing == std::string_view::npos ? authority
                                             : authority.substr(0, closing + 1);
  }
  const auto colon = authority.find(':');
  if (colon == std::string_view::npos)
    return authority;
  if (authority.find(':', colon + 1) != std::string_view::npos)
    return authority;  // Bare IPv6 literal, no port.
  return authority.substr(0, colon);
}

// True for the wildcard addresses a listener binds to in order to accept on
// every interface. They are bind-only: no client can dial them, so they must
// never leave the server inside an advertised EndpointUrl.
bool IsWildcardHost(std::string_view host) {
  return host.empty() || host == "0.0.0.0" || host == "::" || host == "[::]" ||
         host == "[::0]" || host == "0:0:0:0:0:0:0:0";
}

// Replaces the host of `url` with `host`, keeping scheme, port and path. A URL
// with no "://" has no host to replace and is returned unchanged.
std::string WithHost(std::string_view url, std::string_view host) {
  const std::string_view authority = UrlAuthority(url);
  if (authority.data() == nullptr)
    return std::string{url};
  const std::string_view old_host = AuthorityHost(authority);
  const auto offset = static_cast<std::size_t>(old_host.data() - url.data());
  std::string result{url};
  result.replace(offset, old_host.size(), host);
  return result;
}

// A wildcard *bind* address is not an address a client can dial: it names every
// local interface rather than a reachable host. OPC UA Part 4 §5.5.4
// GetEndpoints, https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.4
// gives the request an endpointUrl parameter precisely so the server can return
// EndpointDescriptions the caller is able to connect to, and Part 6 §7.1.1
// (https://reference.opcfoundation.org/Core/Part6/v105/docs/7.1.1) requires the
// endpointUrl to carry a resolvable network address. A client that honours the
// returned endpointUrl — rather than reusing the URL it dialled — cannot
// connect to a wildcard, so one must never leave the server.
//
// So: when a URL is bound to a wildcard, keep its scheme, port and path but
// rebase the host onto the one the client reached us on. This is a best-effort
// repair of an under-specified configuration, not a substitute for one — a
// transport published on a different host or port (behind a TLS terminator,
// say) still has to be configured with its externally reachable URL. A URL
// already carrying a real host is authoritative and left alone.
std::string RebaseWildcardHost(std::string url,
                               std::string_view requested_host) {
  if (requested_host.empty() || IsWildcardHost(requested_host))
    return url;  // Nothing routable to rebase onto.
  if (!IsWildcardHost(AuthorityHost(UrlAuthority(url))))
    return url;
  return WithHost(url, requested_host);
}

// Maps one of *this server's own* advertised endpoint URLs onto one the
// requesting client can dial, given the URL it used to reach us.
//
// On a matching transport scheme the client's own URL is echoed verbatim: it
// reached this endpoint through it, so it is reachable by construction, and
// echoing preserves virtual hosts and NAT/forwarded names that no
// configured host would capture. The scheme has to match, or a TCP
// GetEndpoints would clobber the advertised WS URLs (and vice versa) — those
// live on another port. Everything else falls back to wildcard rebasing.
//
// Only valid for this server's endpoints. A URL naming *another* server (a
// RegisterServer registrant's discoveryUrls) shares neither port nor path with
// what the client dialled, so it only ever gets its wildcard host rebased.
std::string ReachableEndpointUrl(std::string endpoint_url,
                                 std::string_view requested_url) {
  const std::string_view requested_host =
      AuthorityHost(UrlAuthority(requested_url));
  if (requested_url.empty() || IsWildcardHost(requested_host))
    return endpoint_url;
  if (UrlScheme(endpoint_url) == UrlScheme(requested_url))
    return std::string{requested_url};
  return RebaseWildcardHost(std::move(endpoint_url), requested_host);
}

// The discovery URLs of *this server's own* ApplicationDescription, made
// dialable for the requesting client.
//
// A configured host is not necessarily a reachable one. A wildcard is the
// blatant case and is rebased above, but a bind address like
// "opc.tcp://proxy:4840" — a container-network service name, a NAT-internal
// hostname, a name from a split-horizon DNS zone — is just as unreachable from
// outside and the server cannot tell the two apart: both are syntactically
// fine hostnames that simply do not resolve where the client stands. Only the
// client's own URL is known-good, because it arrived over it.
//
// So put the dialled URL first among the URLs of its scheme. The client asked
// this server where to find it, and the answer it can act on is the address it
// already used; the configured entries stay behind it, because they may name
// interfaces or ports this client never saw and are the right answer for
// clients on other networks. Ordering rather than replacement — the list is
// plural precisely so a server reachable several ways can say so.
//
// This matters beyond cosmetics: a client that reconnects through a discovery
// URL (OPC UA Part 4 §5.5.2 FindServers,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.2 — the
// discoveryUrls returned are what it dials next) will abandon the address that
// works for the first one advertised. Echoing back what the caller sent is safe
// here in a way it would not be if the value were stored: the reflection is
// scoped to this one response, to the client that supplied it, so a forged
// Host reaches nobody else.
//
// Only valid for this server's own description — a registrant's discovery URLs
// name another server, whose reachability this one cannot vouch for.
std::vector<std::string> ReachableDiscoveryUrls(
    std::vector<std::string> discovery_urls,
    std::string_view requested_url) {
  const std::string_view requested_host =
      AuthorityHost(UrlAuthority(requested_url));
  for (auto& discovery_url : discovery_urls)
    discovery_url =
        RebaseWildcardHost(std::move(discovery_url), requested_host);

  if (requested_url.empty() || IsWildcardHost(requested_host))
    return discovery_urls;  // Nothing routable to offer.
  const bool serves_scheme =
      std::ranges::any_of(discovery_urls, [&](const std::string& url) {
        return UrlScheme(url) == UrlScheme(requested_url);
      });
  if (!serves_scheme)
    return discovery_urls;  // Not this description's transport.

  std::erase(discovery_urls, requested_url);
  discovery_urls.insert(discovery_urls.begin(), std::string{requested_url});
  return discovery_urls;
}

// This server's endpoints as the requesting client should see them: every URL
// that escapes in an EndpointDescription — the endpoint's own, and those of the
// ApplicationDescription it embeds — mapped onto something that client can
// dial. Shared by GetEndpoints and by the `serverEndpoints` CreateSession
// returns (OPC UA Part 4 §5.7.2), which is the copy a client keeps and
// reconnects through, so the two must not disagree.
std::vector<EndpointDescription> ReachableEndpoints(
    std::span<const EndpointDescription> endpoints,
    std::string_view requested_url,
    std::span<const std::string> profile_uris = {}) {
  std::vector<EndpointDescription> result;
  result.reserve(endpoints.size());
  for (auto endpoint : endpoints) {
    if (!MatchesStringFilter(endpoint.transport_profile_uri, profile_uris))
      continue;
    endpoint.endpoint_url =
        ReachableEndpointUrl(std::move(endpoint.endpoint_url), requested_url);
    endpoint.server.discovery_urls = ReachableDiscoveryUrls(
        std::move(endpoint.server.discovery_urls), requested_url);
    result.push_back(std::move(endpoint));
  }
  return result;
}

}  // namespace

ServerRuntime::ServerRuntime(ServerRuntimeContext&& context)
    : executor_{std::move(context.executor)},
      session_manager_{context.session_manager},
      callbacks_{std::move(context.callbacks)},
      endpoints_{std::move(context.endpoints)},
      operation_limits_{context.operation_limits},
      require_secure_channel_for_sessions_{
          context.require_secure_channel_for_sessions},
      subscription_limits_{context.subscription_limits},
      now_{std::move(context.now)},
      post_delayed_task_{std::move(context.post_delayed_task)},
      register_server_{std::move(context.register_server)},
      registered_servers_{std::move(context.registered_servers)} {
  // The manager owns session identity and lifetime; this runtime owns what
  // hangs off a session (ServerSession, its subscriptions, the
  // subscription-owner index). Those two must die together, and the manager
  // drops a session for reasons this runtime never sees — expiry, and the
  // single-session eviction that happens inside ActivateSession — so hear
  // about every removal rather than only the CloseSession this runtime routes.
  session_manager_.SetSessionRemovedCallback(
      [this](const NodeId& authentication_token) {
        ForgetSession(authentication_token);
      });
  if (callbacks_.condition_refresh) {
    // The source may call from any thread; the sessions are this executor's.
    refresh_required_subscription_ =
        callbacks_.condition_refresh->SubscribeRefreshRequired(
            [this, executor = executor_, alive = std::weak_ptr<bool>{alive_}] {
              boost::asio::post(executor, [this, alive] {
                if (alive.lock())
                  QueueRefreshRequired();
              });
            });
  }
}

ServerRuntime::~ServerRuntime() {
  refresh_required_subscription_.reset();
  alive_.reset();
  // The manager outlives this runtime (it is constructed first and destroyed
  // last), so the callback above must not survive it.
  session_manager_.SetSessionRemovedCallback(nullptr);
}

Awaitable<ServiceResponse> ServerRuntime::HandleServiceRequest(
    const ServerSession& session,
    ServiceRequest request,
    const std::string& trace_parent,
    const NodeId& on_behalf_of) const {
  // A traceparent from the request header overrides the session context's
  // trace id for this one request, continuing the caller's trace.
  ServiceContext service_context = session.GetServiceContext();
  if (!trace_parent.empty()) {
    service_context = service_context.with_trace_id(trace_parent);
  }
  if (!on_behalf_of.is_null()) {
    service_context = service_context.with_on_behalf_of(on_behalf_of);
  }
  ServiceHandler handler{
      ServiceHandlerContext{.callbacks = callbacks_,
                            .service_context = std::move(service_context),
                            .operation_limits = operation_limits_}};
  co_return co_await handler.Handle(std::move(request));
}

namespace {

// Whether `method` is one of ConditionType's refresh Methods.
bool IsConditionRefreshMethod(const NodeId& method_id) {
  return method_id == NodeId{id::ConditionType_ConditionRefresh} ||
         method_id == NodeId{id::ConditionType_ConditionRefresh2};
}

// An IntegerId argument (OPC UA Part 4 §7.19 IntegerId, a UInt32,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.19); nullopt for
// any other type.
std::optional<UInt32> IntegerIdArgument(const Variant& argument) {
  if (const auto* value = argument.get_if<UInt32>())
    return *value;
  return std::nullopt;
}

ua::CallMethodResult CallMethodStatus(StatusCode status) {
  return ua::CallMethodResult{.status_code = Status{status}};
}

}  // namespace

Event ServerRuntime::MakeRefreshEvent(NumericId event_type_id,
                                      std::u16string message) {
  const DateTime now = now_();
  Event event;
  event.event_type_id = NodeId{event_type_id};
  // Never zero (OPC UA Part 5 §6.4.2 BaseEventType,
  // https://reference.opcfoundation.org/Core/Part5/v105/docs/6.4.2), and far
  // above the small serials an application's event-id generator issues.
  event.event_id = (static_cast<UInt64>(now.ToInternalValue()) << 12) |
                   (++refresh_event_serial_ & 0xfff);
  event.time = now;
  event.receive_time = now;
  event.severity = kSeverityMin;
  event.source_node_id = NodeId{id::Server};
  event.source_name = "Server";
  event.message = LocalizedText{std::move(message)};
  return event;
}

void ServerRuntime::QueueRefreshRequired() {
  if (sessions_.empty())
    return;
  // One event for all, like the brackets of one ConditionRefresh.
  const Event event = MakeRefreshEvent(
      id::RefreshRequiredEventType,
      u"Condition state may be out of date; a ConditionRefresh is required");
  for (auto& [_, session] : sessions_)
    session->QueueToEveryEventItem(event);
}

Awaitable<ResponseBody> ServerRuntime::HandleCall(
    const ConnectionState& connection,
    ua::CallRequest request,
    const std::string& trace_parent,
    const NodeId& on_behalf_of) {
  auto* session = FindAttachedSession(connection);
  if (!session)
    co_return SessionMissingResponse<ResponseBody>();
  const bool answers_refresh =
      callbacks_.condition_refresh &&
      callbacks_.condition_refresh->IsEnabled() &&
      std::ranges::any_of(request.methods_to_call,
                          [](const ua::CallMethodRequest& method) {
                            return IsConditionRefreshMethod(method.method_id);
                          });
  if (!answers_refresh) {
    auto response = co_await HandleServiceRequest(
        *session, ServiceRequest{std::move(request)}, trace_parent,
        on_behalf_of);
    co_return std::visit(
        [](auto&& typed_response) -> ResponseBody {
          return ResponseBody{std::move(typed_response)};
        },
        std::move(response));
  }

  // The operation count is the whole request's, as ServiceHandler counts it.
  const std::size_t count = request.methods_to_call.size();
  if (count > operation_limits_.max_nodes_per_method_call) {
    co_return ResponseBody{ua::CallResponse{
        .response_header = {.service_result =
                                Status{StatusCode::Bad_TooManyOperations}}}};
  }

  std::vector<std::optional<ua::CallMethodResult>> results(count);
  ua::CallRequest forwarded{.request_header = request.request_header};
  std::vector<std::size_t> forwarded_index;
  for (std::size_t i = 0; i < count; ++i) {
    ua::CallMethodRequest& method = request.methods_to_call[i];
    if (IsConditionRefreshMethod(method.method_id)) {
      results[i] =
          co_await HandleConditionRefresh(connection, std::move(method));
    } else {
      forwarded_index.push_back(i);
      forwarded.methods_to_call.push_back(std::move(method));
    }
  }

  if (!forwarded_index.empty()) {
    // The session may have gone while a refresh awaited its Conditions.
    session = FindAttachedSession(connection);
    if (!session)
      co_return SessionMissingResponse<ResponseBody>();
    auto response = co_await HandleServiceRequest(
        *session, ServiceRequest{std::move(forwarded)}, trace_parent,
        on_behalf_of);
    const auto* call_response = std::get_if<ua::CallResponse>(&response);
    for (std::size_t j = 0; j < forwarded_index.size(); ++j) {
      if (call_response && j < call_response->results.size()) {
        results[forwarded_index[j]] = call_response->results[j];
      } else {
        results[forwarded_index[j]] = ua::CallMethodResult{
            .status_code = call_response
                               ? call_response->response_header.service_result
                               : Status{StatusCode::Bad_InternalError}};
      }
    }
  }

  ua::CallResponse response;
  response.results.reserve(count);
  for (auto& result : results)
    response.results.push_back(std::move(*result));
  co_return ResponseBody{std::move(response)};
}

Awaitable<ua::CallMethodResult> ServerRuntime::HandleConditionRefresh(
    const ConnectionState& connection,
    ua::CallMethodRequest method) {
  // "the ObjectId shall be the well-known NodeId of the ConditionType
  // ObjectType" (Part 9 §5.5.7). Any other object has no such Method, which
  // is what Bad_MethodInvalid says: "The method id does not refer to a Method
  // for the specified Object" (OPC UA Part 4 §5.12.2.4 StatusCodes, Table 61,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.12.2.4), as are
  // the argument-count and argument-type codes below.
  if (method.object_id != NodeId{id::ConditionType})
    co_return CallMethodStatus(StatusCode::Bad_MethodInvalid);

  const bool per_item =
      method.method_id == NodeId{id::ConditionType_ConditionRefresh2};
  const std::size_t expected_arguments = per_item ? 2 : 1;
  if (method.input_arguments.size() < expected_arguments)
    co_return CallMethodStatus(StatusCode::Bad_ArgumentsMissing);
  if (method.input_arguments.size() > expected_arguments)
    co_return CallMethodStatus(StatusCode::Bad_TooManyArguments);
  std::vector<std::optional<UInt32>> ids;
  for (const Variant& argument : method.input_arguments)
    ids.push_back(IntegerIdArgument(argument));
  if (std::ranges::any_of(ids, [](const auto& id) { return !id; })) {
    ua::CallMethodResult result =
        CallMethodStatus(StatusCode::Bad_InvalidArgument);
    for (const auto& id : ids) {
      result.input_argument_results.push_back(
          Status{id ? StatusCode::Good : StatusCode::Bad_TypeMismatch});
    }
    co_return result;
  }
  const SubscriptionId subscription_id = *ids[0];

  // "The Server shall verify that the SubscriptionId provided is part of the
  // Session that is invoking the Method": an unknown id is
  // Bad_SubscriptionIdInvalid, another session's Bad_UserAccessDenied ("The
  // Method was not called in the context of the Session that owns the
  // Subscription", Part 9 §5.5.7 Table 19 and §5.5.8 Table 22).
  const auto owner = subscription_owners_.find(subscription_id);
  if (owner == subscription_owners_.end())
    co_return CallMethodStatus(StatusCode::Bad_SubscriptionIdInvalid);
  if (!connection.authentication_token.has_value() ||
      owner->second != *connection.authentication_token) {
    co_return CallMethodStatus(StatusCode::Bad_UserAccessDenied);
  }
  ServerSession* session = FindAttachedSession(connection);
  ServerSubscription* subscription =
      session ? session->UseSubscriptionForCall(subscription_id) : nullptr;
  if (!subscription)
    co_return CallMethodStatus(StatusCode::Bad_SubscriptionIdInvalid);

  std::vector<MonitoredItemId> item_ids;
  if (per_item) {
    // "The MonitoredItemId shall be in the provided Subscription" (§5.5.8);
    // a data item has no event stream to refresh.
    if (!subscription->FindEventItem(*ids[1]))
      co_return CallMethodStatus(StatusCode::Bad_MonitoredItemIdInvalid);
    item_ids.push_back(*ids[1]);
  } else {
    item_ids = subscription->EventItemIds();
    // "called on a SubscriptionId that has no event MonitoredItems" (§5.5.7
    // Table 19).
    if (item_ids.empty())
      co_return CallMethodStatus(StatusCode::Bad_NothingToDo);
  }

  // Ask for every item's Conditions first, then queue the whole refresh at
  // once: nothing else is queued between one item's brackets that way, apart
  // from what the backing subscription delivers, which §5.5.7 allows ("The
  // Server may intersperse new Event Notifications").
  const ServiceContext context = session->GetServiceContext();
  std::vector<std::pair<MonitoredItemId, std::vector<Event>>> refreshed;
  for (const MonitoredItemId item_id : item_ids) {
    auto item = subscription->FindEventItem(item_id);
    if (!item)
      continue;
    auto conditions =
        co_await callbacks_.condition_refresh->GetRetainedConditions(
            context, std::move(item->item_to_monitor), std::move(item->filter));
    refreshed.emplace_back(item_id, std::move(conditions));
    // The awaits above may have outlived the subscription.
    session = FindAttachedSession(connection);
    subscription =
        session ? session->UseSubscriptionForCall(subscription_id) : nullptr;
    if (!subscription)
      co_return CallMethodStatus(StatusCode::Bad_SubscriptionIdInvalid);
  }

  // Every copy of one refresh's brackets carries the same EventId (§5.5.7).
  const Event start =
      MakeRefreshEvent(id::RefreshStartEventType, u"Condition refresh started");
  const Event end =
      MakeRefreshEvent(id::RefreshEndEventType, u"Condition refresh ended");
  for (const auto& [item_id, conditions] : refreshed)
    subscription->QueueConditionRefresh(item_id, start, conditions, end);
  LOG_INFO(logger_) << "OPC UA ConditionRefresh queued"
                    << LOG_TAG("SubscriptionId", subscription_id)
                    << LOG_TAG("Items", refreshed.size())
                    << LOG_TAG("Conditions",
                               refreshed.empty()
                                   ? std::size_t{0}
                                   : refreshed.front().second.size());
  co_return CallMethodStatus(StatusCode::Good);
}

Awaitable<std::vector<std::optional<ua::Range>>> ServerRuntime::ReadEuRanges(
    const ServerSession& session,
    std::vector<std::optional<NodeId>> nodes,
    const std::string& trace_parent,
    const NodeId& on_behalf_of) const {
  std::vector<std::optional<ua::Range>> ranges(nodes.size());
  ua::TranslateBrowsePathsToNodeIdsRequest translate;
  std::vector<std::size_t> asked;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    if (!nodes[i])
      continue;
    asked.push_back(i);
    translate.browse_paths.push_back(
        {.starting_node = *nodes[i],
         .relative_path = {
             .elements = {{.reference_type_id = NodeId{id::HasProperty},
                           .is_inverse = false,
                           .include_subtypes = true,
                           .target_name = QualifiedName{"EURange", 0}}}}});
  }
  if (asked.empty())
    co_return ranges;

  auto translated = co_await HandleServiceRequest(
      session, ServiceRequest{std::move(translate)}, trace_parent,
      on_behalf_of);
  const auto* paths =
      std::get_if<ua::TranslateBrowsePathsToNodeIdsResponse>(&translated);
  if (!paths)
    co_return ranges;

  ua::ReadRequest read;
  std::vector<std::size_t> found;
  for (std::size_t j = 0; j < asked.size() && j < paths->results.size(); ++j) {
    const auto& result = paths->results[j];
    if (!result.status_code.good() || result.targets.empty())
      continue;
    found.push_back(asked[j]);
    read.nodes_to_read.push_back(
        {.node_id = result.targets.front().target_id.node_id(),
         .attribute_id = static_cast<UInt32>(AttributeId::Value)});
  }
  if (found.empty())
    co_return ranges;

  auto read_response = co_await HandleServiceRequest(
      session, ServiceRequest{std::move(read)}, trace_parent, on_behalf_of);
  const auto* values = std::get_if<ua::ReadResponse>(&read_response);
  if (!values)
    co_return ranges;
  for (std::size_t k = 0; k < found.size() && k < values->results.size(); ++k) {
    const auto& value = values->results[k];
    const auto* body = value.value.get_if<ExtensionObject>();
    ua::Range range;
    if (!IsBad(value.status_code) && body &&
        ua::FromAnyExtensionObject(*body, range)) {
      ranges[found[k]] = range;
    }
  }
  co_return ranges;
}

void ServerRuntime::Detach(ConnectionState& connection) {
  // Wake whatever this connection has parked in DelayWhileAttached(): each
  // then sees the connection gone and finishes, rather than outliving it.
  const auto [first, last] = connection_waits_.equal_range(&connection);
  for (auto it = first; it != last; ++it)
    it->second->TryComplete();
  connection_waits_.erase(first, last);

  if (!connection.authentication_token.has_value())
    return;

  LOG_INFO(logger_) << "OPC UA runtime detaching connection session"
                    << LOG_TAG("AuthenticationToken",
                               connection.authentication_token->ToString())
                    << LOG_TAG("Peer", connection.peer);
  session_manager_.DetachSession(*connection.authentication_token);
  connection.authentication_token.reset();
}

ServerSession* ServerRuntime::FindSession(
    const NodeId& authentication_token) const {
  const auto it = sessions_.find(authentication_token);
  return it != sessions_.end() ? it->second.get() : nullptr;
}

ServerSession* ServerRuntime::FindAttachedSession(
    const ConnectionState& connection) const {
  if (!connection.authentication_token.has_value())
    return nullptr;
  return FindSession(*connection.authentication_token);
}

void ServerRuntime::ForgetSession(const NodeId& authentication_token) {
  LOG_INFO(logger_) << "OPC UA runtime forgetting session state"
                    << LOG_TAG("AuthenticationToken",
                               authentication_token.ToString());
  RemoveSessionSubscriptions(authentication_token);
  sessions_.erase(authentication_token);
}

std::shared_ptr<ServerRuntime::PendingPublish> ServerRuntime::AdmitPublish(
    const NodeId& authentication_token,
    const ConnectionState& connection) {
  auto& queue = pending_publishes_[authentication_token];
  const auto limit = subscription_limits_.max_publish_requests_per_session;
  // OPC UA Part 4 §5.14.5.1: "When a Server receives a new Publish request
  // that exceeds its limit it shall de-queue the oldest Publish request and
  // return a response with the result set to Bad_TooManyPublishRequests."
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.5.1
  while (limit != 0 && queue.size() >= limit) {
    auto oldest = std::move(queue.front());
    queue.pop_front();
    oldest->evicted = true;
    // Wake its wait so it answers now rather than at its next poll.
    const auto [first, last] =
        connection_waits_.equal_range(oldest->connection);
    for (auto it = first; it != last; ++it)
      it->second->TryComplete();
    // The next one is the oldest now, and the only one that may answer.
    if (!queue.empty() && queue.front()->wake)
      queue.front()->wake->TryComplete();
  }
  auto pending = std::make_shared<PendingPublish>(
      PendingPublish{.connection = &connection});
  queue.push_back(pending);
  return pending;
}

void ServerRuntime::ReleasePublish(
    const NodeId& authentication_token,
    const std::shared_ptr<PendingPublish>& pending) {
  auto it = pending_publishes_.find(authentication_token);
  if (it == pending_publishes_.end())
    return;
  const bool was_oldest = !it->second.empty() && it->second.front() == pending;
  std::erase(it->second, pending);
  if (it->second.empty()) {
    pending_publishes_.erase(it);
    return;
  }
  // The next request is the oldest now: wake it to take what is due rather
  // than leave it until its own wait ends.
  if (was_oldest) {
    if (const auto& wake = it->second.front()->wake)
      wake->TryComplete();
  }
}

bool ServerRuntime::IsOldestPublish(
    const NodeId& authentication_token,
    const std::shared_ptr<PendingPublish>& pending) const {
  auto it = pending_publishes_.find(authentication_token);
  return it != pending_publishes_.end() && !it->second.empty() &&
         it->second.front() == pending;
}

void ServerRuntime::RemoveSessionSubscriptions(
    const NodeId& authentication_token) {
  std::erase_if(subscription_owners_, [&](const auto& entry) {
    return entry.second == authentication_token;
  });
}

Awaitable<void> ServerRuntime::ParkWhileAttached(
    const ConnectionState& connection,
    std::shared_ptr<PendingPublish> pending) {
  auto wake = std::make_shared<base::AsyncCompletion>(executor_);
  connection_waits_.emplace(&connection, wake);
  pending->wake = wake;
  co_await wake->Wait();
  if (pending->wake == wake)
    pending->wake.reset();

  // Detach() erases what it wakes; any other waker leaves the entry.
  const auto [first, last] = connection_waits_.equal_range(&connection);
  for (auto it = first; it != last; ++it) {
    if (it->second == wake) {
      connection_waits_.erase(it);
      break;
    }
  }
}

Awaitable<void> ServerRuntime::DelayWhileAttached(
    const ConnectionState& connection,
    Duration delay,
    std::shared_ptr<PendingPublish> pending) {
  if (delay <= Duration{})
    co_return;

  auto wake = std::make_shared<base::AsyncCompletion>(executor_);
  connection_waits_.emplace(&connection, wake);
  if (pending)
    pending->wake = wake;
  // TryComplete: Detach() may already have completed it.
  auto callback = [wake] { wake->TryComplete(); };
  if (post_delayed_task_) {
    post_delayed_task_(delay, std::move(callback));
  } else {
    PostDelayedTask(executor_,
                    std::chrono::milliseconds{delay.InMilliseconds()},
                    std::move(callback));
  }
  co_await wake->Wait();
  if (pending && pending->wake == wake)
    pending->wake.reset();

  // Detach() erases what it wakes; a timer that fired first leaves the entry.
  const auto [first, last] = connection_waits_.equal_range(&connection);
  for (auto it = first; it != last; ++it) {
    if (it->second == wake) {
      connection_waits_.erase(it);
      break;
    }
  }
}

Awaitable<ResponseBody> ServerRuntime::Handle(ConnectionState& connection,
                                              RequestBody request,
                                              std::string trace_parent,
                                              NodeId on_behalf_of) {
  // Any request arriving on a connection bound to a session is a Service
  // request on that session, and restarts its timeout (OPC UA Part 4 §5.7.2
  // CreateSession,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2). Once per
  // request, here, and deliberately not in FindAttachedSession: a parked
  // Publish re-looks its session up on every wait, and that is the server
  // polling, not the client being alive.
  //
  // The timeout used to run from the last Create/ActivateSession alone, so a
  // client that did nothing but Read and Publish expired after its negotiated
  // timeout, and was deleted the next time ANY other session was created.
  // Measured on the demo 2026-09-27: a web session requesting 60 s, publishing
  // continuously, died at the next health-probe connect; every later request
  // failed Bad_SessionIdInvalid while the page still showed "Connected".
  if (connection.authentication_token.has_value())
    session_manager_.TouchSession(*connection.authentication_token);
  // OPC UA Part 4 §5.5.1: an unsecured channel is a DiscoveryEndpoint and
  // nothing more when sessions require security.
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.1
  if (require_secure_channel_for_sessions_ && !connection.secure_channel &&
      !std::holds_alternative<FindServersRequest>(request) &&
      !std::holds_alternative<GetEndpointsRequest>(request)) {
    LOG_WARNING(logger_) << "OPC UA request refused on an unsecured channel"
                         << LOG_TAG("Peer", connection.peer);
    co_return ResponseBody{
        ServiceFault{StatusCode::Bad_SecurityModeInsufficient}};
  }
  auto body = co_await std::visit(
      [this, &connection, &trace_parent,
       &on_behalf_of](auto&& typed_request) -> Awaitable<ResponseBody> {
        using T = std::decay_t<decltype(typed_request)>;
        if constexpr (std::is_same_v<T, FindServersRequest>) {
          co_return HandleFindServers(typed_request);
        } else if constexpr (std::is_same_v<T, GetEndpointsRequest>) {
          co_return HandleGetEndpoints(typed_request);
        } else if constexpr (std::is_same_v<T, RegisterServerRequest>) {
          co_return HandleRegisterServer(connection, typed_request);
        } else if constexpr (std::is_same_v<T, RegisterServer2Request>) {
          co_return HandleRegisterServer2(connection, typed_request);
        } else if constexpr (std::is_same_v<T, CreateSessionRequest>) {
          typed_request.channel_secure = connection.secure_channel;
          typed_request.channel_certificate = connection.client_certificate;
          typed_request.peer = connection.peer;
          const std::string requested_url = typed_request.endpoint_url;
          auto response =
              co_await session_manager_.CreateSession(std::move(typed_request));
          // The endpoint set belongs to the runtime, not the session manager.
          // CreateSession returns it so the client can detect a tampered
          // GetEndpoints response and re-establish the session later (OPC UA
          // Part 4 §5.7.2 CreateSession,
          // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.7.2),
          // which only works if these are URLs *this* client can dial — the
          // same mapping GetEndpoints applies, against the endpointUrl carried
          // in the request body.
          response.server_endpoints =
              ReachableEndpoints(endpoints_, requested_url);
          co_return ResponseBody{std::move(response)};
        } else if constexpr (std::is_same_v<T, ActivateSessionRequest>) {
          co_return co_await HandleActivateSession(connection,
                                                   std::move(typed_request));
        } else if constexpr (std::is_same_v<T, CloseSessionRequest>) {
          // ForgetSession runs off the manager's session-removed sink (wired
          // in the constructor), which covers this close along with the
          // expiries and evictions the manager decides on its own.
          const auto response = session_manager_.CloseSession(typed_request);
          if (connection.authentication_token ==
              typed_request.authentication_token)
            connection.authentication_token.reset();
          co_return ResponseBody{response};
        } else if constexpr (std::is_same_v<T, CreateSubscriptionRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<CreateSubscriptionResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          const auto response = session->CreateSubscriptionWithId(
              next_subscription_id_++, typed_request, trace_parent);
          subscription_owners_[response.subscription_id] =
              *connection.authentication_token;
          co_return ResponseBody{response};
        } else if constexpr (std::is_same_v<T, ModifySubscriptionRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ModifySubscriptionResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->ModifySubscription(typed_request)};
        } else if constexpr (std::is_same_v<T, ua::SetPublishingModeRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ua::SetPublishingModeResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->SetPublishingMode(typed_request)};
        } else if constexpr (std::is_same_v<T,
                                            ua::DeleteSubscriptionsRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ua::DeleteSubscriptionsResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          const auto response = session->DeleteSubscriptions(typed_request);
          for (size_t i = 0; i < typed_request.subscription_ids.size(); ++i) {
            if (response.results[i].good())
              subscription_owners_.erase(typed_request.subscription_ids[i]);
          }
          co_return ResponseBody{response};
        } else if constexpr (std::is_same_v<T, PublishRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{SessionMissingResponse<PublishResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          auto ack_results = session->AcknowledgePublishRequest(typed_request);
          const NodeId token = *connection.authentication_token;
          const auto pending = AdmitPublish(token, connection);
          const PublishReleaseGuard release{*this, token, pending};
          for (;;) {
            if (connection.closed) {
              co_return ResponseBody{SessionMissingResponse<PublishResponse>()};
            }
            if (pending->evicted) {
              co_return ResponseBody{PublishResponse{
                  .status = StatusCode::Bad_TooManyPublishRequests,
                  .results = std::move(ack_results)}};
            }

            session = FindAttachedSession(connection);
            if (!session) {
              co_return ResponseBody{SessionMissingResponse<PublishResponse>()};
            }

            // Queued Publish requests are used oldest first (OPC UA Part 4
            // §5.14.1.4 Functions, DequeuePublishReq(): "De-queue a
            // publishing request in first-in first-out order",
            // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.1.4).
            // Each parked request waits on a delay of its own, and they used
            // to poll in whichever order those fired, so a younger one could
            // take the notification while an older one waited out its
            // keep-alive -- and a client that reads its oldest outstanding
            // Publish first then never saw it (backlog 1191). A younger one
            // parks, with no timer, until it is the oldest: ReleasePublish()
            // and an eviction in AdmitPublish() wake it then, and Detach()
            // wakes it when its connection goes.
            if (!IsOldestPublish(token, pending)) {
              co_await ParkWhileAttached(connection, pending);
              continue;
            }

            // cppcheck-suppress nullPointerRedundantCheck
            auto poll = session->PollPublish();
            if (poll.response.has_value()) {
              poll.response->results = std::move(ack_results);
              co_return ResponseBody{std::move(*poll.response)};
            }
            if (!poll.wait_for.has_value()) {
              co_return ResponseBody{
                  PublishResponse{.status = StatusCode::Good,
                                  .results = std::move(ack_results)}};
            }
            co_await DelayWhileAttached(connection, *poll.wait_for, pending);
          }
        } else if constexpr (std::is_same_v<T, RepublishRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{SessionMissingResponse<RepublishResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->Republish(typed_request)};
        } else if constexpr (std::is_same_v<T,
                                            ua::TransferSubscriptionsRequest>) {
          auto* target_session = FindAttachedSession(connection);
          if (!target_session || !connection.authentication_token.has_value()) {
            co_return ResponseBody{
                SessionMissingResponse<ua::TransferSubscriptionsResponse>()};
          }

          ua::TransferSubscriptionsResponse response;
          response.results.assign(
              typed_request.subscription_ids.size(),
              ua::TransferResult{.status_code = Status{
                                     StatusCode::Bad_SubscriptionIdInvalid}});
          std::unordered_map<NodeId,
                             std::vector<std::pair<size_t, SubscriptionId>>>
              groups;

          for (size_t i = 0; i < typed_request.subscription_ids.size(); ++i) {
            const auto subscription_id = typed_request.subscription_ids[i];
            const auto owner_it = subscription_owners_.find(subscription_id);
            if (owner_it == subscription_owners_.end()) {
              response.results[i].status_code =
                  Status{StatusCode::Bad_SubscriptionIdInvalid};
              continue;
            }
            if (owner_it->second == *connection.authentication_token) {
              response.results[i].status_code = Status{StatusCode::Good};
              continue;
            }
            groups[owner_it->second].push_back({i, subscription_id});
          }

          for (const auto& [source_token, group] : groups) {
            auto* source_session = FindSession(source_token);
            if (!source_session) {
              for (const auto& [index, subscription_id] : group)
                response.results[index].status_code =
                    Status{StatusCode::Bad_SessionIdInvalid};
              continue;
            }

            ua::TransferSubscriptionsRequest grouped_request;
            grouped_request.send_initial_values =
                typed_request.send_initial_values;
            for (const auto& [index, subscription_id] : group)
              grouped_request.subscription_ids.push_back(subscription_id);

            const auto grouped_response =
                target_session->TransferSubscriptionsFrom(*source_session,
                                                          grouped_request);
            for (size_t i = 0; i < group.size(); ++i) {
              response.results[group[i].first] = grouped_response.results[i];
              if (grouped_response.results[i].status_code.good())
                subscription_owners_[group[i].second] =
                    *connection.authentication_token;
            }
          }

          co_return ResponseBody{response};
        } else if constexpr (std::is_same_v<T, CreateMonitoredItemsRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<CreateMonitoredItemsResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          std::vector<std::optional<NodeId>> percent_nodes;
          for (const auto& item : typed_request.items_to_create) {
            percent_nodes.push_back(
                AsksForPercentDeadband(item.requested_parameters)
                    ? std::optional{item.item_to_monitor.node_id}
                    : std::nullopt);
          }
          auto eu_ranges = co_await ReadEuRanges(
              *session, std::move(percent_nodes), trace_parent, on_behalf_of);
          // The session may have gone while its EURanges were read.
          session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<CreateMonitoredItemsResponse>()};
          co_return ResponseBody{
              session->CreateMonitoredItems(typed_request, eu_ranges)};
        } else if constexpr (std::is_same_v<T, ModifyMonitoredItemsRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ModifyMonitoredItemsResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          std::vector<std::optional<NodeId>> percent_nodes;
          for (const auto& item : typed_request.items_to_modify) {
            const auto node = session->FindMonitoredNode(
                typed_request.subscription_id, item.monitored_item_id);
            percent_nodes.push_back(
                node && AsksForPercentDeadband(item.requested_parameters)
                    ? std::optional{node->node_id}
                    : std::nullopt);
          }
          auto eu_ranges = co_await ReadEuRanges(
              *session, std::move(percent_nodes), trace_parent, on_behalf_of);
          session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ModifyMonitoredItemsResponse>()};
          co_return ResponseBody{
              session->ModifyMonitoredItems(typed_request, eu_ranges)};
        } else if constexpr (std::is_same_v<T,
                                            ua::DeleteMonitoredItemsRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ua::DeleteMonitoredItemsResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->DeleteMonitoredItems(typed_request)};
        } else if constexpr (std::is_same_v<T, ua::SetMonitoringModeRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return ResponseBody{
                SessionMissingResponse<ua::SetMonitoringModeResponse>()};
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->SetMonitoringMode(typed_request)};
        } else if constexpr (std::is_same_v<T, ua::BrowseRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return SessionMissingResponse<ResponseBody>();
          // cppcheck-suppress nullPointerRedundantCheck
          auto& attached_session = *session;
          const auto requested_max_references_per_node =
              typed_request.requested_max_references_per_node;
          auto response = co_await HandleServiceRequest(
              attached_session, ServiceRequest{std::move(typed_request)},
              trace_parent, on_behalf_of);
          if (!std::holds_alternative<ua::BrowseResponse>(response))
            co_return SessionMissingResponse<ResponseBody>();
          auto browse = std::get<ua::BrowseResponse>(std::move(response));
          auto paged_response = session->StoreBrowseResults(
              std::move(browse), requested_max_references_per_node);
          co_return ResponseBody{std::move(paged_response)};
        } else if constexpr (std::is_same_v<T, ua::BrowseNextRequest>) {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return SessionMissingResponse<ResponseBody>();
          // cppcheck-suppress nullPointerRedundantCheck
          co_return ResponseBody{session->BrowseNext(typed_request)};
        } else if constexpr (std::is_same_v<T, ua::CallRequest>) {
          co_return co_await HandleCall(connection, std::move(typed_request),
                                        trace_parent, on_behalf_of);
        } else if constexpr (std::is_same_v<T, ua::RegisterNodesRequest>) {
          // OPC UA Part 4 §5.3.2: registration is an optional optimization;
          // with no registered-node handles maintained, echo the requested
          // NodeIds.
          if (!FindAttachedSession(connection))
            co_return SessionMissingResponse<ResponseBody>();
          co_return ResponseBody{ua::RegisterNodesResponse{
              .registered_node_ids =
                  std::move(typed_request.nodes_to_register)}};
        } else if constexpr (std::is_same_v<T, ua::UnregisterNodesRequest>) {
          // OPC UA Part 4 §5.3.3: nothing to release, so this is a no-op.
          if (!FindAttachedSession(connection))
            co_return SessionMissingResponse<ResponseBody>();
          co_return ResponseBody{ua::UnregisterNodesResponse{}};
        } else {
          auto* session = FindAttachedSession(connection);
          if (!session)
            co_return SessionMissingResponse<ResponseBody>();
          assert(session != nullptr);
          auto service_response = co_await HandleServiceRequest(
              *session, ServiceRequest{std::move(typed_request)}, trace_parent,
              on_behalf_of);
          co_return std::visit(
              [](auto&& typed_response) -> ResponseBody {
                return ResponseBody{std::move(typed_response)};
              },
              std::move(service_response));
        }
      },
      std::move(request));
  co_return body;
}

ResponseBody ServerRuntime::HandleFindServers(
    const FindServersRequest& request) const {
  FindServersResponse response;
  const std::string_view requested_host =
      AuthorityHost(UrlAuthority(request.endpoint_url));
  const auto append = [&](ApplicationDescription server) {
    if (!MatchesStringFilter(server.application_uri, request.server_uris) &&
        !MatchesStringFilter(server.product_uri, request.server_uris)) {
      return;
    }
    const auto duplicate =
        std::ranges::find_if(response.servers, [&](const auto& existing) {
          return existing.application_uri == server.application_uri;
        }) != response.servers.end();
    if (!duplicate)
      response.servers.push_back(std::move(server));
  };

  // The server's own endpoints first, so they win the application_uri dedup.
  // Same reachability contract as GetEndpoints: Part 4 §5.5.2 FindServers,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.2 takes an
  // endpointUrl for exactly this reason, and the discoveryUrls a client gets
  // back are what it dials next.
  for (const auto& endpoint : endpoints_) {
    ApplicationDescription server = endpoint.server;
    server.discovery_urls = ReachableDiscoveryUrls(
        std::move(server.discovery_urls), request.endpoint_url);
    append(std::move(server));
  }

  // Servers registered via RegisterServer (OPC UA Part 4 §5.5.2 FindServers,
  // discovery-server role): synthesized ApplicationDescriptions carrying the
  // registrant's identity and discovery URLs. These name *another* server, on
  // its own port and path, so only a wildcard host — never a routable one, and
  // never the whole dialled URL — is rebased: this server cannot vouch for how
  // a peer is reached from where the caller stands.
  if (registered_servers_) {
    for (const auto& registration : registered_servers_()) {
      std::vector<std::string> discovery_urls = registration.discovery_urls;
      for (auto& discovery_url : discovery_urls) {
        discovery_url =
            RebaseWildcardHost(std::move(discovery_url), requested_host);
      }
      append(ApplicationDescription{
          .application_uri = registration.server_uri,
          .product_uri = registration.product_uri,
          .application_name = registration.server_names.empty()
                                  ? LocalizedText{}
                                  : registration.server_names.front(),
          .application_type = registration.server_type,
          .discovery_urls = std::move(discovery_urls)});
    }
  }
  return ResponseBody{std::move(response)};
}

ResponseBody ServerRuntime::HandleGetEndpoints(
    const GetEndpointsRequest& request) const {
  GetEndpointsResponse response;
  response.endpoints = ReachableEndpoints(endpoints_, request.endpoint_url,
                                          request.profile_uris);
  return ResponseBody{std::move(response)};
}

ResponseBody ServerRuntime::HandleRegisterServer(
    const ConnectionState& connection,
    const RegisterServerRequest& request) const {
  // OPC UA Part 4 §5.5.5 RegisterServer. Delegated to the configured handler
  // (the aggregating proxy); a server with no handler is not a discovery
  // target. The handler receives the channel's security context so it can
  // reject registrations from untrusted callers.
  RegisterServerResponse response;
  response.status =
      register_server_
          ? register_server_(
                request.server,
                RegisterServerContext{
                    .channel_secure = connection.secure_channel,
                    .client_certificate = connection.client_certificate})
          : Status{StatusCode::Bad};
  return ResponseBody{std::move(response)};
}

ResponseBody ServerRuntime::HandleRegisterServer2(
    const ConnectionState& connection,
    const RegisterServer2Request& request) const {
  // OPC UA Part 4 §5.5.6 RegisterServer2,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.5.6 — same
  // delegation as RegisterServer, plus the discoveryConfiguration whose
  // ServerCapabilityIdentifiers reach the handler through the context. Per
  // §5.4.6.2, configurationResults carries one status per
  // discoveryConfiguration entry: Good for the MdnsDiscoveryConfiguration
  // entries this stack decodes, Bad_NotSupported for unknown extension types.
  RegisterServer2Response response;
  if (!register_server_) {
    response.status = Status{StatusCode::Bad};
    return ResponseBody{std::move(response)};
  }
  RegisterServerContext context{
      .channel_secure = connection.secure_channel,
      .client_certificate = connection.client_certificate};
  response.configuration_results.reserve(
      request.discovery_configuration.size());
  for (const auto& configuration : request.discovery_configuration) {
    if (configuration.has_value()) {
      context.server_capabilities.insert(
          context.server_capabilities.end(),
          configuration->server_capabilities.begin(),
          configuration->server_capabilities.end());
      response.configuration_results.push_back(StatusCode::Good);
    } else {
      response.configuration_results.push_back(StatusCode::Bad_NotSupported);
    }
  }
  response.status = register_server_(request.server, std::move(context));
  return ResponseBody{std::move(response)};
}

Awaitable<ResponseBody> ServerRuntime::HandleActivateSession(
    ConnectionState& connection,
    ActivateSessionRequest request) {
  request.channel_secure = connection.secure_channel;
  request.peer = connection.peer;
  const auto response = co_await session_manager_.ActivateSession(request);
  if (!response.status)
    co_return ResponseBody{response};

  std::shared_ptr<ServerSession> session;
  if (response.resumed) {
    auto* attached_session = FindSession(request.authentication_token);
    session =
        attached_session ? sessions_.at(request.authentication_token) : nullptr;
    if (!session) {
      co_return ResponseBody{
          ActivateSessionResponse{.status = StatusCode::Bad_SessionIdInvalid}};
    }
    // The resumed session may now be served over a different connection; adopt
    // the refreshed context (same identity, current peer) for request logs.
    session->SetServiceContext(response.service_context);
  } else {
    session = std::make_shared<ServerSession>(ServerSessionContext{
        .session_id = request.session_id,
        .authentication_token = request.authentication_token,
        .service_context = response.service_context,
        .executor = executor_,
        .create_subscription = callbacks_.create_subscription,
        .operation_limits = operation_limits_,
        .subscription_limits = subscription_limits_,
        .now = now_,
    });
    sessions_[request.authentication_token] = session;
  }

  connection.authentication_token = request.authentication_token;
  co_return ResponseBody{response};
}

}  // namespace opcua
