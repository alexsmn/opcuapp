#pragma once

#include "opcua/base/awaitable.h"
#include "opcua/events/event.h"
#include "opcua/message.h"
#include "opcua/services/service_context.h"

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace opcua {

// What a server that holds Condition state answers ConditionType's
// ConditionRefresh and ConditionRefresh2 from (OPC UA Part 9 §5.5.7
// ConditionRefresh Method,
// https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.7, and §5.5.8
// ConditionRefresh2 Method,
// https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.8).
//
// Both methods refresh the CALLER's own Subscription, so only the session
// runtime can carry them out: it owns the subscriptions, knows which session
// owns each, and queues into one monitored item's event stream. What it cannot
// know is which Conditions are retained. That is this interface.
//
// The runtime handles a Call of either method itself only while `IsEnabled()`;
// otherwise the Call goes to `ServiceCallbacks::call` like any other, so a
// server that installs a source it does not use answers as before.
class ConditionRefreshSource {
 public:
  virtual ~ConditionRefreshSource() = default;

  // Whether the runtime answers the two refresh methods from this source.
  [[nodiscard]] virtual bool IsEnabled() const = 0;

  // The latest notification of every retained Condition that the event item
  // monitoring `item_to_monitor` with `filter` would receive, as `context`'s
  // session sees it (its locale, its rights). The EventIds are the original
  // notifications' (§5.5.7: "the EventId for such a refreshed Notification
  // shall be identical to the one for the original Notification"). The select
  // clauses are the runtime's to apply; the content filter is the source's,
  // since only the application knows the type hierarchy and the notifier tree
  // it is evaluated against.
  [[nodiscard]] virtual Awaitable<std::vector<Event>> GetRetainedConditions(
      ServiceContext context,
      ReadValueId item_to_monitor,
      std::optional<MonitoringFilter> filter) = 0;

  // Calls `handler`, on any thread, while the returned handle lives, whenever
  // the retained state a client may hold can no longer be trusted. A runtime
  // answers by queueing a RefreshRequiredEvent into every event item it serves
  // (OPC UA Part 9 §4.5 Condition state synchronization: "if the underlying
  // system represented by the Server is reset or communications are lost for
  // some period of time ... the Server sends an Event of the
  // RefreshRequiredEventType",
  // https://reference.opcfoundation.org/Core/Part9/v105/docs/4.5). Every
  // runtime sharing these callbacks (one per listener) subscribes.
  [[nodiscard]] virtual std::shared_ptr<void> SubscribeRefreshRequired(
      std::function<void()> handler) = 0;
};

}  // namespace opcua
