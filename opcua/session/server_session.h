#pragma once

#include "opcua/base/any_executor.h"
#include "opcua/message.h"
#include "opcua/services/operation_limits.h"
#include "opcua/services/service_callbacks.h"
#include "opcua/services/service_message.h"
#include "opcua/session/server_subscription.h"
#include "opcua/types/date_time.h"

#include "opcua/services/service_context.h"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace opcua {

struct ServerSessionContext {
  NodeId session_id;
  NodeId authentication_token;
  ServiceContext service_context;
  // Executor backing the LegacyMonitoredItemAdapter that each subscription
  // uses to create monitored items from the subscription-based service.
  AnyExecutor executor;
  ServiceCallbacks::CreateSubscriptionCallback create_subscription;
  OperationLimits operation_limits;
  // Quotas on what this session may hold; all unlimited by default.
  SubscriptionLimits subscription_limits;
  std::function<DateTime()> now = &DateTime::Now;
};

class ServerSession : private ServerSessionContext {
 public:
  struct PublishPollResult {
    std::optional<PublishResponse> response;
    std::optional<Duration> wait_for;
  };

  explicit ServerSession(ServerSessionContext&& context);

  const ServiceContext& GetServiceContext() const {
    return this->service_context;
  }

  // Replaces the session's service context. Used when the session resumes on
  // another connection: same identity, refreshed connection info (peer).
  void SetServiceContext(ServiceContext context) {
    this->service_context = std::move(context);
  }

  // `trace_parent` is the request's W3C traceparent, forwarded to the created
  // subscription so its backing subscription's spans continue the client's
  // trace (see ServerSubscription).
  CreateSubscriptionResponse CreateSubscription(
      const CreateSubscriptionRequest& request,
      std::string trace_parent = {});
  CreateSubscriptionResponse CreateSubscriptionWithId(
      SubscriptionId subscription_id,
      const CreateSubscriptionRequest& request,
      std::string trace_parent = {});
  ModifySubscriptionResponse ModifySubscription(
      const ModifySubscriptionRequest& request);
  ua::SetPublishingModeResponse SetPublishingMode(
      const ua::SetPublishingModeRequest& request);
  ua::DeleteSubscriptionsResponse DeleteSubscriptions(
      const ua::DeleteSubscriptionsRequest& request);
  ua::TransferSubscriptionsResponse TransferSubscriptionsFrom(
      ServerSession& source,
      const ua::TransferSubscriptionsRequest& request);

  // `eu_ranges`: see ServerSubscription::CreateMonitoredItems.
  CreateMonitoredItemsResponse CreateMonitoredItems(
      const CreateMonitoredItemsRequest& request,
      std::span<const std::optional<ua::Range>> eu_ranges = {});
  ModifyMonitoredItemsResponse ModifyMonitoredItems(
      const ModifyMonitoredItemsRequest& request,
      std::span<const std::optional<ua::Range>> eu_ranges = {});
  // The node a monitored item samples, if the subscription and item exist.
  // Does not count as naming the subscription.
  [[nodiscard]] std::optional<ReadValueId> FindMonitoredNode(
      SubscriptionId subscription_id,
      MonitoredItemId monitored_item_id) const;
  ua::DeleteMonitoredItemsResponse DeleteMonitoredItems(
      const ua::DeleteMonitoredItemsRequest& request);
  ua::SetMonitoringModeResponse SetMonitoringMode(
      const ua::SetMonitoringModeRequest& request);

  std::vector<StatusCode> AcknowledgePublishRequest(
      const PublishRequest& request);
  PublishPollResult PollPublish();
  PublishResponse Publish(const PublishRequest& request);
  // Not const: naming the subscription restarts its lifetime counter.
  RepublishResponse Republish(const RepublishRequest& request);
  ua::BrowseResponse StoreBrowseResults(
      ua::BrowseResponse response,
      size_t requested_max_references_per_node);
  ua::BrowseNextResponse BrowseNext(const ua::BrowseNextRequest& request);
  std::vector<SubscriptionId> GetSubscriptionIds() const;
  bool HasSubscription(SubscriptionId subscription_id) const;
  // This session's subscription `subscription_id`, for a method that names it
  // (ConditionRefresh, OPC UA Part 9 §5.5.7,
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.7): like any
  // service call naming it, the call restarts its lifetime. Null when the
  // session holds no such subscription.
  ServerSubscription* UseSubscriptionForCall(SubscriptionId subscription_id) {
    return UseSubscription(subscription_id);
  }
  // Queues `event` into every event item of every subscription of this
  // session, ignoring their content filters; for a RefreshRequiredEvent (OPC
  // UA Part 9 §4.5 Condition state synchronization,
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/4.5). Does not
  // restart any subscription's lifetime: the client did not name it.
  void QueueToEveryEventItem(const Event& event);

 private:
  struct ByteStringHash {
    size_t operator()(const ByteString& value) const;
  };

  struct BrowseContinuationState {
    std::vector<ua::ReferenceDescription> remaining_references;
  };

  using SubscriptionMap =
      std::unordered_map<SubscriptionId, std::unique_ptr<ServerSubscription>>;
  using BrowseContinuationMap =
      std::unordered_map<ByteString, BrowseContinuationState, ByteStringHash>;

  DateTime Now() const { return this->now(); }
  ServerSubscription* FindSubscription(SubscriptionId subscription_id);
  const ServerSubscription* FindSubscription(
      SubscriptionId subscription_id) const;
  void EraseSubscription(SubscriptionId subscription_id);
  // FindSubscription for a service call that names the subscription: closes
  // lapsed subscriptions first, then restarts the found one's lifetime.
  ServerSubscription* UseSubscription(SubscriptionId subscription_id);
  // Closes every subscription whose lifetime count of publishing intervals has
  // passed with no Publish request available and no service call naming it,
  // queueing its Bad_Timeout StatusChangeNotification for the next Publish.
  // OPC UA Part 4 §5.14.1.1 Description, item 8,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.1.1
  void ExpireLapsedSubscriptions(DateTime now);
  void AdvancePublishCursorAfter(size_t index);
  size_t FindNextReadySubscription(DateTime now, bool require_pending) const;
  void RefreshNextSubscriptionId();
  // Applies `subscription_limits`' revision rules to requested parameters.
  [[nodiscard]] SubscriptionParameters ReviseSubscriptionParameters(
      SubscriptionParameters parameters) const;
  [[nodiscard]] MonitoringParameters ReviseMonitoringParameters(
      MonitoringParameters parameters) const;
  // Monitored items held across every subscription of this session.
  [[nodiscard]] std::size_t MonitoredItemCount() const;
  ByteString MakeBrowseContinuationPoint();
  ua::BrowseResult PageBrowseResult(ua::BrowseResult result,
                                    size_t requested_max_references_per_node);
  ua::BrowseResult ResumeBrowseResult(const ByteString& continuation_point);

  SubscriptionMap subscriptions_;
  // Expiry reports not yet handed to a Publish request, oldest first.
  std::deque<PublishResponse> timeout_notifications_;
  BrowseContinuationMap browse_continuations_;
  std::vector<SubscriptionId> publish_order_;
  SubscriptionId next_subscription_id_ = 1;
  size_t next_publish_index_ = 0;
  UInt32 next_browse_continuation_id_ = 1;
};

}  // namespace opcua
