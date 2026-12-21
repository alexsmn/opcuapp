#include "opcua/session/server_subscription.h"

#include "opcua/events/event_filter.h"
#include "opcua/services/service_context.h"

#include <algorithm>
#include <cmath>
#include <variant>

namespace opcua {
namespace {

constexpr UInt32 kDefaultKeepAliveCount = 3;

bool IsAttributeEventNotifier(AttributeId attribute_id) {
  return attribute_id == AttributeId::EventNotifier;
}

bool IsSupportedMonitoredAttribute(AttributeId attribute_id) {
  return attribute_id == AttributeId::Value ||
         IsAttributeEventNotifier(attribute_id);
}

// The EURange given for item `index`, if any.
std::optional<ua::Range> EuRangeAt(
    std::span<const std::optional<ua::Range>> eu_ranges,
    std::size_t index) {
  return index < eu_ranges.size() ? eu_ranges[index] : std::nullopt;
}

// For two arrays of the number type `T`: whether their sizes differ or any
// element moved by more than `threshold`. nullopt when they are not both
// arrays of `T`.
template <class T>
std::optional<bool> NumericArrayExceeds(const Variant& previous,
                                        const Variant& current,
                                        double threshold) {
  const auto* previous_array = previous.get_if<std::vector<T>>();
  const auto* current_array = current.get_if<std::vector<T>>();
  if (!previous_array || !current_array)
    return std::nullopt;
  if (previous_array->size() != current_array->size())
    return true;
  for (std::size_t i = 0; i < current_array->size(); ++i) {
    if (std::abs(static_cast<double>((*current_array)[i]) -
                 static_cast<double>((*previous_array)[i])) > threshold) {
      return true;
    }
  }
  return false;
}

template <class... T>
std::optional<bool> AnyNumericArrayExceeds(const Variant& previous,
                                           const Variant& current,
                                           double threshold) {
  std::optional<bool> result;
  // Stops at the first number type both values hold.
  static_cast<void>(
      ((result = NumericArrayExceeds<T>(previous, current, threshold))
           .has_value() ||
       ...));
  return result;
}

// True when `current` differs from `previous` by more than `threshold`:
// "Generate a Notification if (absolute value of (last cached value - current
// value) > AbsoluteDeadband)", and for arrays "the entire array is returned if
// any array element exceeds the AbsoluteDeadband, or the size or dimension of
// the array changes" (OPC UA Part 4 §7.22.2 DataChangeFilter,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/7.22.2). A value
// that is not a number, or an array of them, is always reported.
bool ExceedsDeadband(const Variant& previous,
                     const Variant& current,
                     double threshold) {
  if (previous.is_scalar() && current.is_scalar()) {
    double previous_number = 0.0;
    double current_number = 0.0;
    if (previous.get(previous_number) && current.get(current_number))
      return std::abs(current_number - previous_number) > threshold;
    return true;
  }
  return AnyNumericArrayExceeds<Int8, UInt8, Int16, UInt16, Int32, UInt32,
                                Int64, UInt64, Float, Double>(previous, current,
                                                              threshold)
      .value_or(true);
}

}  // namespace

SubscriptionParameters ServerSubscription::ReviseParameters(
    SubscriptionParameters parameters) {
  if (parameters.max_keep_alive_count == 0) {
    parameters.max_keep_alive_count = kDefaultKeepAliveCount;
  }
  const UInt32 min_lifetime_count = 3 * parameters.max_keep_alive_count;
  if (parameters.lifetime_count < min_lifetime_count) {
    parameters.lifetime_count = min_lifetime_count;
  }
  return parameters;
}

ServerSubscription::ServerSubscription(
    SubscriptionId subscription_id,
    SubscriptionParameters parameters,
    AnyExecutor executor,
    ServiceCallbacks::CreateSubscriptionCallback create_subscription,
    DateTime publish_cycle_start_time,
    std::string trace_parent,
    ServiceContext session_context)
    : subscription_id_{subscription_id},
      parameters_{ReviseParameters(std::move(parameters))},
      executor_{std::move(executor)},
      create_subscription_{std::move(create_subscription)},
      trace_parent_{std::move(trace_parent)},
      session_context_{std::move(session_context)},
      last_publish_time_{publish_cycle_start_time},
      lifetime_reset_time_{publish_cycle_start_time} {}

ServerSubscription::~ServerSubscription() {
  CloseBackingSubscription(StatusCode::Bad_NoCommunication);
}

ModifySubscriptionResponse ServerSubscription::Modify(
    const ModifySubscriptionRequest& request) {
  if (request.subscription_id != subscription_id_) {
    return {.status = StatusCode::Bad_SubscriptionIdInvalid};
  }

  parameters_ = ReviseParameters(request.parameters);
  return {.status = StatusCode::Good,
          .revised_publishing_interval_ms = parameters_.publishing_interval_ms,
          .revised_lifetime_count = parameters_.lifetime_count,
          .revised_max_keep_alive_count = parameters_.max_keep_alive_count};
}

void ServerSubscription::SetPublishingEnabled(bool publishing_enabled) {
  parameters_.publishing_enabled = publishing_enabled;
}

bool ServerSubscription::IsPublishReady(DateTime now) const {
  if (!last_publish_time_.has_value())
    return false;

  const auto elapsed = now - *last_publish_time_;
  if (initial_message_sent_ && parameters_.publishing_enabled &&
      !pending_notifications_.empty()) {
    return elapsed >= PublishingInterval();
  }

  if (!initial_message_sent_) {
    return elapsed >= PublishingInterval();
  }

  if (!parameters_.publishing_enabled || pending_notifications_.empty()) {
    return elapsed >= KeepAliveInterval();
  }

  if (!pending_notifications_.empty()) {
    return now - *last_publish_time_ >= PublishingInterval();
  }
  return elapsed >= KeepAliveInterval();
}

void ServerSubscription::PrimePublishCycle(DateTime now) {
  if (!parameters_.publishing_enabled || last_publish_time_.has_value())
    return;
  last_publish_time_ = now;
}

std::optional<DateTime> ServerSubscription::NextPublishDeadline() const {
  if (!last_publish_time_.has_value()) {
    return std::nullopt;
  }

  if (!initial_message_sent_) {
    return *last_publish_time_ + PublishingInterval();
  }

  return *last_publish_time_ +
         ((parameters_.publishing_enabled && !pending_notifications_.empty())
              ? PublishingInterval()
              : KeepAliveInterval());
}

CreateMonitoredItemsResponse ServerSubscription::CreateMonitoredItems(
    const CreateMonitoredItemsRequest& request,
    std::span<const std::optional<ua::Range>> eu_ranges) {
  if (request.subscription_id != subscription_id_) {
    return {.status = StatusCode::Bad_SubscriptionIdInvalid};
  }

  CreateMonitoredItemsResponse response{.status = StatusCode::Good};
  response.results.reserve(request.items_to_create.size());

  for (std::size_t index = 0; index < request.items_to_create.size(); ++index) {
    const auto& source_item = request.items_to_create[index];
    // A malformed indexRange is refused here (OPC UA Part 4 §5.13.2.4
    // StatusCodes,
    // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.13.2.4). A
    // range with no data in it is reported in the notifications instead, since
    // a SCADA value's length is not fixed.
    std::optional<NumericRange> numeric_range;
    if (source_item.index_range && !source_item.index_range->empty()) {
      auto parsed = ParseNumericRange(*source_item.index_range);
      if (!parsed) {
        response.results.push_back({.status = parsed.error()});
        continue;
      }
      numeric_range = std::move(*parsed);
    }
    auto eu_range = EuRangeAt(eu_ranges, index);
    if (auto status =
            ValidateFilter(source_item.item_to_monitor,
                           source_item.requested_parameters, eu_range);
        !status) {
      response.results.push_back({.status = status});
      continue;
    }

    auto item = std::make_shared<Item>();
    item->monitored_item_id = next_monitored_item_id_++;
    item->item_to_monitor = source_item.item_to_monitor;
    item->index_range = source_item.index_range;
    item->numeric_range = std::move(numeric_range);
    item->eu_range = std::move(eu_range);
    item->monitoring_mode = source_item.monitoring_mode;
    item->parameters = source_item.requested_parameters;

    items_.emplace(item->monitored_item_id, item);
    RebindItem(*item);

    response.results.push_back(
        {.status = item->monitored_item_status,
         .monitored_item_id = item->monitored_item_status == StatusCode::Good
                                  ? item->monitored_item_id
                                  : 0,
         .revised_sampling_interval_ms = item->parameters.sampling_interval_ms,
         .revised_queue_size =
             std::max<UInt32>(1, item->parameters.queue_size)});
    if (item->monitored_item_status != StatusCode::Good)
      items_.erase(item->monitored_item_id);
  }

  return response;
}

ModifyMonitoredItemsResponse ServerSubscription::ModifyMonitoredItems(
    const ModifyMonitoredItemsRequest& request,
    std::span<const std::optional<ua::Range>> eu_ranges) {
  if (request.subscription_id != subscription_id_) {
    return {.status = StatusCode::Bad_SubscriptionIdInvalid};
  }

  ModifyMonitoredItemsResponse response{.status = StatusCode::Good};
  response.results.reserve(request.items_to_modify.size());

  for (std::size_t index = 0; index < request.items_to_modify.size(); ++index) {
    const auto& source_item = request.items_to_modify[index];
    const auto item_it = items_.find(source_item.monitored_item_id);
    if (item_it == items_.end()) {
      response.results.push_back(
          {.status = StatusCode::Bad_MonitoredItemIdInvalid});
      continue;
    }

    auto& item = *item_it->second;
    auto eu_range = EuRangeAt(eu_ranges, index);
    if (auto status = ValidateFilter(
            item.item_to_monitor, source_item.requested_parameters, eu_range);
        !status) {
      response.results.push_back({.status = status});
      continue;
    }
    item.parameters = source_item.requested_parameters;
    item.eu_range = std::move(eu_range);
    // A changed filter starts from the next value.
    item.last_reported_value.reset();
    RebindItem(item);

    response.results.push_back(
        {.status = item.monitored_item_status,
         .revised_sampling_interval_ms = item.parameters.sampling_interval_ms,
         .revised_queue_size =
             std::max<UInt32>(1, item.parameters.queue_size)});
  }

  return response;
}

ua::DeleteMonitoredItemsResponse ServerSubscription::DeleteMonitoredItems(
    const ua::DeleteMonitoredItemsRequest& request) {
  ua::DeleteMonitoredItemsResponse response;
  if (request.subscription_id != subscription_id_) {
    response.response_header.service_result =
        Status{StatusCode::Bad_SubscriptionIdInvalid};
    return response;
  }

  response.results.reserve(request.monitored_item_ids.size());

  for (auto monitored_item_id : request.monitored_item_ids) {
    const auto item_it = items_.find(monitored_item_id);
    if (item_it == items_.end()) {
      response.results.push_back(
          Status{StatusCode::Bad_MonitoredItemIdInvalid});
      continue;
    }
    // Forgetting the item here is not enough: the binding it holds on the
    // backing subscription outlives it and is never reclaimed, because the
    // backing subscription is only torn down wholesale when this subscription
    // closes.
    RemoveBackingItem(item_it->second->backing_item_id);
    items_.erase(item_it);
    response.results.push_back(Status{StatusCode::Good});
  }

  pending_notifications_.erase(
      std::remove_if(pending_notifications_.begin(),
                     pending_notifications_.end(),
                     [&](const auto& queued) {
                       return std::find(request.monitored_item_ids.begin(),
                                        request.monitored_item_ids.end(),
                                        queued.source_item_id) !=
                              request.monitored_item_ids.end();
                     }),
      pending_notifications_.end());

  return response;
}

ua::SetMonitoringModeResponse ServerSubscription::SetMonitoringMode(
    const ua::SetMonitoringModeRequest& request) {
  ua::SetMonitoringModeResponse response;
  if (request.subscription_id != subscription_id_) {
    response.response_header.service_result =
        Status{StatusCode::Bad_SubscriptionIdInvalid};
    return response;
  }

  response.results.reserve(request.monitored_item_ids.size());

  // The generated request carries ua::MonitoringMode; the stored item uses the
  // hand-written MonitoringMode. The two enumerations share their values.
  const auto monitoring_mode =
      static_cast<MonitoringMode>(request.monitoring_mode);

  for (auto monitored_item_id : request.monitored_item_ids) {
    const auto item_it = items_.find(monitored_item_id);
    if (item_it == items_.end()) {
      response.results.push_back(
          Status{StatusCode::Bad_MonitoredItemIdInvalid});
      continue;
    }

    item_it->second->monitoring_mode = monitoring_mode;
    response.results.push_back(Status{StatusCode::Good});
  }

  return response;
}

std::vector<StatusCode> ServerSubscription::Acknowledge(
    const std::vector<UInt32>& sequence_numbers) {
  std::vector<StatusCode> results;
  results.reserve(sequence_numbers.size());
  for (const auto sequence_number : sequence_numbers)
    results.push_back(Acknowledge(sequence_number));
  return results;
}

std::optional<PublishResponse> ServerSubscription::TryPublish(DateTime now) {
  PrimePublishCycle(now);
  const bool has_publishable_notifications =
      parameters_.publishing_enabled && !pending_notifications_.empty();
  if (!has_publishable_notifications) {
    if (!IsPublishReady(now))
      return std::nullopt;

    last_publish_time_ = now;
    initial_message_sent_ = true;
    return PublishResponse{
        .status = StatusCode::Good,
        .subscription_id = subscription_id_,
        .results = {},
        .more_notifications = false,
        .notification_message = {.sequence_number = next_sequence_number_,
                                 .publish_time = now},
        .available_sequence_numbers = AvailableSequenceNumbers()};
  }

  if (!IsPublishReady(now))
    return std::nullopt;

  // Drain as many queued notifications as this publish is allowed to carry.
  //
  // This used to take exactly ONE, which capped an entire subscription at one
  // notification per publishing interval no matter how many monitored items it
  // carried — roughly 2/s at the common 500 ms interval, shared between every
  // item. Worse than slow: `pending_notifications_` is one deque for the whole
  // subscription, and with EnforceQueueLimit trimming it per item, a subset of
  // items held the front while the rest surfaced never. Eighteen items on one
  // subscription with queue_size 1 left twelve of them receiving NOTHING for
  // as long as the subscription lived, with no error anywhere — a SCADA
  // historian silently archiving half its configured tags.
  //
  // OPC UA Part 4 §5.14.2 CreateSubscription defines
  // maxNotificationsPerPublish as "the maximum number of notifications that
  // the Client wishes to receive in a single Publish response", with **0
  // meaning no limit** — so sending one was also refusing what every client
  // asked for.
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.2
  //
  // Each queued entry carries exactly one monitored-item notification (see
  // QueueDataChange / QueueEventFields), so entries drained IS the notification
  // count the limit governs.
  // 0 means the CLIENT set no limit, not that the server must send everything:
  // kMaxNotificationsPerPublishResponse bounds one response either way, and
  // whatever is left is reported through moreNotifications below.
  const UInt32 limit = parameters_.max_notifications_per_publish;
  const std::size_t requested =
      limit == 0 ? pending_notifications_.size() : limit;
  const std::size_t max_entries =
      std::min({requested, kMaxNotificationsPerPublishResponse,
                pending_notifications_.size()});

  std::vector<NotificationData> notification_data;
  notification_data.reserve(max_entries);
  for (std::size_t i = 0; i < max_entries; ++i) {
    notification_data.push_back(
        std::move(pending_notifications_.front().notification));
    pending_notifications_.pop_front();
  }

  NotificationMessage notification_message{
      .sequence_number = next_sequence_number_++,
      .publish_time = now,
      .notification_data = std::move(notification_data)};
  retransmit_queue_.push_back(notification_message);
  retained_notifications_ += retransmit_queue_.back().notification_data.size();
  // Bounded by notifications retained, not messages held — see the constant.
  //
  // The size guard keeps the message just published Republishable. Note it is
  // UNREACHABLE at the current constants and deliberately kept anyway: a
  // response holds at most kMaxNotificationsPerPublishResponse (1000), which is
  // below kMaxRetransmitQueueNotifications (1024), so once eviction reaches the
  // newest message the retained total is already under the bound and the loop
  // stops there. Only a single message larger than the whole bound could reach
  // this guard, which needs the cap raised above the bound. That relationship
  // is pinned by a static_assert in server_subscription_unittest.cpp
  // (RetransmissionQueueNeverEvictsToEmpty); if you raise the cap past the
  // bound the build stops, and that is the signal to cover the
  // oversized-message case rather than to delete this.
  while (retransmit_queue_.size() > 1 &&
         retained_notifications_ > kMaxRetransmitQueueNotifications) {
    retained_notifications_ -=
        retransmit_queue_.front().notification_data.size();
    retransmit_queue_.pop_front();
  }
  last_publish_time_ = now;
  initial_message_sent_ = true;

  return PublishResponse{
      .status = StatusCode::Good,
      .subscription_id = subscription_id_,
      .results = {},
      .more_notifications = !pending_notifications_.empty(),
      .notification_message = std::move(notification_message),
      .available_sequence_numbers = AvailableSequenceNumbers()};
}

bool ServerSubscription::IsLifetimeExpired(DateTime now) const {
  // OPC UA Part 4 §5.14.1.1 Description, item 8: the lifetime counter "counts
  // the number of consecutive publishing cycles in which there have been no
  // Publish requests available", and the Subscription is closed when it
  // reaches the lifetime count,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.1.1.
  // Counted in time rather than ticks: nothing here runs a per-subscription
  // timer, and the elapsed span since the last reset is the same count.
  // Doubles, because lifetime count × interval overflows int64 milliseconds
  // well inside the UInt32 range a client may ask for.
  if (parameters_.lifetime_count == 0)
    return false;
  const double lifetime_ms =
      static_cast<double>(PublishingInterval().InMilliseconds()) *
      static_cast<double>(parameters_.lifetime_count);
  const double elapsed_ms =
      static_cast<double>((now - lifetime_reset_time_).InMilliseconds());
  return elapsed_ms >= lifetime_ms;
}

PublishResponse ServerSubscription::MakeTimeoutNotification(DateTime now) {
  // "Closing the Subscription causes its MonitoredItems to be deleted. In
  // addition the Server shall issue a StatusChangeNotification
  // notificationMessage with the status code Bad_Timeout" (§5.14.1.1 item 8;
  // the type is §7.25.4 StatusChangeNotification parameter,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.25.4). It takes
  // the next sequence number like any NotificationMessage, and nothing is left
  // to acknowledge or republish once the subscription is gone.
  return PublishResponse{
      .status = StatusCode::Good,
      .subscription_id = subscription_id_,
      .results = {},
      .more_notifications = false,
      .notification_message = {.sequence_number = next_sequence_number_++,
                               .publish_time = now,
                               .notification_data = {StatusChangeNotification{
                                   .status = StatusCode::Bad_Timeout}}},
      .available_sequence_numbers = {}};
}

RepublishResponse ServerSubscription::Republish(UInt32 sequence_number) const {
  const auto it = std::find_if(
      retransmit_queue_.begin(), retransmit_queue_.end(),
      [&](const auto& notification_message) {
        return notification_message.sequence_number == sequence_number;
      });
  if (it == retransmit_queue_.end()) {
    return {.status = StatusCode::Bad_MessageNotAvailable};
  }
  return {.status = StatusCode::Good, .notification_message = *it};
}

StatusCode ServerSubscription::Acknowledge(UInt32 sequence_number) {
  const auto it = std::find_if(
      retransmit_queue_.begin(), retransmit_queue_.end(),
      [&](const auto& notification_message) {
        return notification_message.sequence_number == sequence_number;
      });
  // Acknowledging a sequence number the server does not hold (unknown or
  // already acknowledged) is Bad_SequenceNumberUnknown. OPC UA Part 4 §5.14.5
  // Publish, https://reference.opcfoundation.org/Core/Part4/v105/docs/5.14.5
  if (it == retransmit_queue_.end())
    return StatusCode::Bad_SequenceNumberUnknown;
  // Acknowledging erases from the middle, so the retained total has to follow
  // it or the bound drifts and starts evicting messages that are still wanted.
  retained_notifications_ -= it->notification_data.size();
  retransmit_queue_.erase(it);
  return StatusCode::Good;
}

std::vector<UInt32> ServerSubscription::AvailableSequenceNumbers() const {
  std::vector<UInt32> result;
  result.reserve(retransmit_queue_.size());
  for (const auto& notification_message : retransmit_queue_)
    result.push_back(notification_message.sequence_number);
  return result;
}

Duration ServerSubscription::PublishingInterval() const {
  const auto interval_ms =
      static_cast<int64_t>(parameters_.publishing_interval_ms);
  return Duration::FromMilliseconds(std::max<int64_t>(1, interval_ms));
}

Duration ServerSubscription::KeepAliveInterval() const {
  const auto interval_ms =
      static_cast<int64_t>(PublishingInterval().InMilliseconds()) *
      static_cast<int64_t>(
          std::max<UInt32>(1, parameters_.max_keep_alive_count));
  return Duration::FromMilliseconds(interval_ms);
}

Status ServerSubscription::StartBackingSubscription() {
  if (backing_subscription_state_) {
    return StatusCode::Good;
  }

  MonitoredItemSubscriptionOptions options;
  // The session's caller, so the server delivers only what it may receive.
  // Until 2026-11-22 this ran with a default (anonymous) context carrying only
  // the trace and locale ids. That made every OPC UA subscriber anonymous to
  // the server's per-caller checks: a per-namespace policy hid a tenant's own
  // namespace from its members, and a per-EventType ReceiveEvents gate (OPC UA
  // Part 3 §8.55 bit 11, which keeps the security audit trail to SecurityAdmin)
  // would have withheld it from the administrator too.
  //
  // The locale ids matter as much. An event's Message is a
  // LocalizedText the server may hold in several languages at once, and it is
  // the backing subscription that picks the session's one (OPC UA Part 4 §5.4,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.4). Handed an
  // empty list it has nothing to pick with, and every live event reached every
  // client in the server's internal multi-language form: measured on the demo
  // 2026-09-27, an "en" web session was sent a Message with locale "mul" and
  // the packed JSON as its text, while HistoryRead of the same events answered
  // "Value > 45".
  StatusOr<std::unique_ptr<MonitoredItemSubscription>> subscription_result =
      create_subscription_(session_context_.with_trace_id(trace_parent_),
                           options);
  if (!subscription_result.ok()) {
    return subscription_result.status();
  }

  backing_subscription_state_ = std::make_shared<BackingSubscriptionState>();
  backing_subscription_state_->options = options;
  backing_subscription_state_->notification_handler =
      [this](std::vector<ItemNotification> notifications) {
        OnNotifications(std::move(notifications));
      };
  backing_subscription_state_->error_handler = [this](Status status) {
    OnSubscriptionError(std::move(status));
  };
  backing_subscription_state_->subscription = std::move(*subscription_result);

  CoSpawn(executor_, [state = backing_subscription_state_] {
    return ReadBackingSubscriptionLoop(std::move(state));
  });

  return StatusCode::Good;
}

Awaitable<std::vector<MonitoredItemCreateResult>>
ServerSubscription::AddBackingItems(
    std::vector<MonitoredItemCreateRequest> requests) {
  std::shared_ptr<BackingSubscriptionState> state = backing_subscription_state_;
  if (!state) {
    co_return std::vector<MonitoredItemCreateResult>(
        requests.size(),
        MonitoredItemCreateResult{.status = StatusCode::Bad_NoCommunication});
  }

  std::unique_ptr<MonitoredItemSubscription>* subscription = nullptr;
  {
    std::lock_guard lock{state->mutex};
    if (state->closed || !state->subscription) {
      co_return std::vector<MonitoredItemCreateResult>(
          requests.size(),
          MonitoredItemCreateResult{.status = StatusCode::Bad_NoCommunication});
    }
    subscription = &state->subscription;
  }

  co_return co_await (*subscription)->AddItems(std::move(requests));
}

void ServerSubscription::RemoveBackingItem(MonitoredItemId backing_item_id) {
  if (backing_item_id == 0 || !backing_subscription_state_) {
    return;
  }

  // Fire-and-forget, mirroring BindItem: the services that call us
  // (DeleteMonitoredItems, ModifyMonitoredItems) answer synchronously, and the
  // response does not depend on the backing release having completed. The
  // state is captured by shared_ptr so the coroutine does not outlive it.
  CoSpawn(executor_,
          [state = backing_subscription_state_,
           backing_item_id]() -> Awaitable<void> {
            MonitoredItemSubscription* subscription = nullptr;
            {
              std::lock_guard lock{state->mutex};
              if (state->closed || !state->subscription) {
                co_return;
              }
              subscription = state->subscription.get();
            }
            const MonitoredItemId item_ids[] = {backing_item_id};
            co_await subscription->RemoveItems(item_ids);
          });
}

void ServerSubscription::CloseBackingSubscription(Status status) {
  if (!backing_subscription_state_) {
    return;
  }

  std::lock_guard lock{backing_subscription_state_->mutex};
  if (backing_subscription_state_->closed) {
    return;
  }

  backing_subscription_state_->closed = true;
  if (backing_subscription_state_->subscription) {
    backing_subscription_state_->subscription->Close(std::move(status));
  }
}

Awaitable<void> ServerSubscription::ReadBackingSubscriptionLoop(
    std::shared_ptr<BackingSubscriptionState> state) {
  for (;;) {
    std::unique_ptr<MonitoredItemSubscription>* subscription = nullptr;
    {
      std::lock_guard lock{state->mutex};
      if (state->closed || !state->subscription) {
        co_return;
      }
      subscription = &state->subscription;
    }

    StatusOr<std::vector<ItemNotification>> notifications =
        co_await (*subscription)->ReadNext(state->options.max_batch_size);

    {
      std::lock_guard lock{state->mutex};
      if (state->closed) {
        co_return;
      }
    }

    if (!notifications.ok()) {
      state->error_handler(notifications.status());
      co_return;
    }

    state->notification_handler(std::move(*notifications));
  }
}

void ServerSubscription::RebindItem(Item& item) {
  if (!IsSupportedMonitoredAttribute(item.item_to_monitor.attribute_id)) {
    item.monitored_item_status = StatusCode::Bad_AttributeIdInvalid;
    return;
  }

  const Status start_status = StartBackingSubscription();
  if (!start_status) {
    item.monitored_item_status = start_status.code();
    return;
  }

  item.binding_requested = true;
  // A rebind (ModifyMonitoredItems) replaces the binding, so release the one
  // being abandoned before the id is overwritten.
  RemoveBackingItem(item.backing_item_id);
  item.backing_item_id = 0;
  item.monitored_item_status = StatusCode::Good;
  item.backing_client_handle = next_backing_client_handle_++;

  MonitoringParameters parameters = item.parameters;
  parameters.client_handle = item.backing_client_handle;
  // The backing subscription samples the whole value: this subscription
  // applies the indexRange itself (QueueDataChange), so it must not be applied
  // twice.
  MonitoredItemCreateRequest request{
      .item_to_monitor = item.item_to_monitor,
      .monitoring_mode = item.monitoring_mode,
      .requested_parameters = std::move(parameters)};

  const auto item_it = items_.find(item.monitored_item_id);
  const std::weak_ptr<Item> weak_item =
      item_it != items_.end() ? item_it->second : std::weak_ptr<Item>{};
  BindItem(std::move(weak_item), item.backing_client_handle,
           std::move(request));
}

void ServerSubscription::BindItem(std::weak_ptr<Item> weak_item,
                                  UInt32 backing_client_handle,
                                  MonitoredItemCreateRequest request) {
  CoSpawn(executor_,
          [this, weak_item = std::move(weak_item), backing_client_handle,
           request = std::move(request)]() mutable -> Awaitable<void> {
            std::vector<MonitoredItemCreateRequest> requests;
            requests.push_back(std::move(request));
            auto results = co_await AddBackingItems(std::move(requests));
            OnBindResult(
                std::move(weak_item), backing_client_handle,
                results.empty()
                    ? MonitoredItemCreateResult{.status = StatusCode::Bad}
                    : std::move(results.front()));
          });
}

void ServerSubscription::OnBindResult(std::weak_ptr<Item> weak_item,
                                      UInt32 backing_client_handle,
                                      MonitoredItemCreateResult result) {
  auto item = weak_item.lock();
  if (!item || item->backing_client_handle != backing_client_handle) {
    // The item was deleted, or rebound, while this create was in flight. Its
    // id was still 0 when that happened, so nothing has released the binding
    // the backend just handed us; undo it here rather than strand it.
    if (result.status)
      RemoveBackingItem(result.monitored_item_id);
    return;
  }

  item->monitored_item_status = result.status.code();
  if (!result.status) {
    QueueItemStatus(*item, result.status);
    return;
  }

  item->backing_item_id = result.monitored_item_id;
}

void ServerSubscription::OnNotifications(
    std::vector<ItemNotification> notifications) {
  for (auto& notification : notifications) {
    const UInt32 client_handle = std::visit(
        [](const auto& value) { return value.client_handle; }, notification);
    const auto item_it = std::find_if(
        items_.begin(), items_.end(), [client_handle](const auto& entry) {
          return entry.second->backing_client_handle == client_handle;
        });
    if (item_it == items_.end())
      continue;

    Item& item = *item_it->second;
    if (auto* data_change =
            std::get_if<MonitoredItemNotification>(&notification)) {
      QueueDataChange(item, data_change->value);
    } else if (auto* event = std::get_if<EventFieldList>(&notification)) {
      QueueEventFields(item, std::move(event->event_fields));
    }
  }
}

void ServerSubscription::OnSubscriptionError(Status status) {
  for (auto& [_, item] : items_) {
    QueueItemStatus(*item, status);
  }
}

bool ServerSubscription::PassesDeadband(const Item& item,
                                        const DataValue& data_value) {
  // OPC UA Part 4 §7.22.2 DataChangeFilter: a deadband reports a value only
  // when it differs from the last reported value by more than the deadband.
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.22.2
  const auto* filter =
      item.parameters.filter
          ? std::get_if<DataChangeFilter>(&*item.parameters.filter)
          : nullptr;
  if (!filter || filter->deadband_value <= 0)
    return true;
  double threshold = 0.0;
  if (filter->deadband_type == DeadbandType::Absolute) {
    threshold = filter->deadband_value;
  } else if (filter->deadband_type == DeadbandType::Percent && item.eu_range) {
    // OPC UA Part 8 §7.2 PercentDeadband: the deadband is "the percentage of
    // the EURange",
    // https://reference.opcfoundation.org/Core/Part8/v105/docs/7.2
    threshold = filter->deadband_value / 100.0 *
                std::abs(item.eu_range->high - item.eu_range->low);
  } else {
    return true;
  }
  if (!item.last_reported_value.has_value()) {
    return true;  // The first value is always reported.
  }
  // "Deadband is ignored if the status of the data item changes."
  if (item.last_reported_value->status_code != data_value.status_code) {
    return true;
  }
  return ExceedsDeadband(item.last_reported_value->value, data_value.value,
                         threshold);
}

Status ServerSubscription::ValidateFilter(
    const ReadValueId& item_to_monitor,
    const MonitoringParameters& parameters,
    const std::optional<ua::Range>& eu_range) {
  const auto* filter = parameters.filter
                           ? std::get_if<DataChangeFilter>(&*parameters.filter)
                           : nullptr;
  if (!filter)
    return StatusCode::Good;
  // Attributes other than Value "are only monitored for a change in value.
  // The filter is not used for these Attributes" (OPC UA Part 4 §5.13.1.1
  // Overview,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.13.1.1), so a
  // DataChangeFilter on one is Bad_FilterNotAllowed, "a monitoring filter
  // cannot be used in combination with the attribute specified" (§7.38.2
  // Common StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38.2).
  if (item_to_monitor.attribute_id != AttributeId::Value)
    return StatusCode::Bad_FilterNotAllowed;
  switch (filter->deadband_type) {
    case DeadbandType::None:
      return StatusCode::Good;
    case DeadbandType::Absolute:
      return filter->deadband_value >= 0
                 ? Status{StatusCode::Good}
                 : Status{StatusCode::Bad_DeadbandFilterInvalid};
    case DeadbandType::Percent:
      // "Specifying a deadbandValue outside of this range [0..100] will be
      // rejected", and a PercentDeadband "is not supported, since an EURange
      // is not configured" — OPC UA Part 8 §7.2 PercentDeadband,
      // https://reference.opcfoundation.org/Core/Part8/v105/docs/7.2
      return filter->deadband_value >= 0 && filter->deadband_value <= 100 &&
                     eu_range.has_value()
                 ? Status{StatusCode::Good}
                 : Status{StatusCode::Bad_DeadbandFilterInvalid};
  }
  return StatusCode::Bad_DeadbandFilterInvalid;
}

std::optional<ReadValueId> ServerSubscription::FindMonitoredNode(
    MonitoredItemId monitored_item_id) const {
  const auto item_it = items_.find(monitored_item_id);
  if (item_it == items_.end())
    return std::nullopt;
  return item_it->second->item_to_monitor;
}

std::vector<MonitoredItemId> ServerSubscription::EventItemIds() const {
  std::vector<MonitoredItemId> ids;
  for (const auto& [id, item] : items_) {
    if (IsAttributeEventNotifier(item->item_to_monitor.attribute_id))
      ids.push_back(id);
  }
  std::ranges::sort(ids);
  return ids;
}

std::optional<ServerSubscription::EventItemView>
ServerSubscription::FindEventItem(MonitoredItemId monitored_item_id) const {
  const auto item_it = items_.find(monitored_item_id);
  if (item_it == items_.end() ||
      !IsAttributeEventNotifier(item_it->second->item_to_monitor.attribute_id))
    return std::nullopt;
  return EventItemView{.item_to_monitor = item_it->second->item_to_monitor,
                       .filter = item_it->second->parameters.filter};
}

namespace {

// The select clauses of an event item's filter, as field paths; the default
// BaseEventType fields when it names none. The same reading the backing
// subscription's projection makes of the same filter.
std::vector<std::vector<std::string>> EventItemFieldPaths(
    const std::optional<MonitoringFilter>& filter) {
  const auto* raw_filter =
      filter ? std::get_if<boost::json::value>(&*filter) : nullptr;
  if (!raw_filter)
    return NormalizeEventFieldPaths({});
  return ParseEventFilterFieldPaths(*raw_filter);
}

}  // namespace

bool ServerSubscription::QueueConditionRefresh(
    MonitoredItemId monitored_item_id,
    const Event& start,
    std::span<const Event> conditions,
    const Event& end) {
  const auto item_it = items_.find(monitored_item_id);
  if (item_it == items_.end() ||
      !IsAttributeEventNotifier(item_it->second->item_to_monitor.attribute_id))
    return false;
  Item& item = *item_it->second;
  const auto field_paths = EventItemFieldPaths(item.parameters.filter);
  QueueEventFields(item, ProjectEventFields(field_paths, std::any{start}));
  for (const Event& condition : conditions)
    QueueEventFields(item,
                     ProjectEventFields(field_paths, std::any{condition}));
  QueueEventFields(item, ProjectEventFields(field_paths, std::any{end}));
  return true;
}

void ServerSubscription::QueueToEveryEventItem(const Event& event) {
  for (const MonitoredItemId id : EventItemIds()) {
    Item& item = *items_.at(id);
    QueueEventFields(
        item, ProjectEventFields(EventItemFieldPaths(item.parameters.filter),
                                 std::any{event}));
  }
}

void ServerSubscription::QueueDataChange(Item& item,
                                         const DataValue& sampled_value) {
  if (item.monitoring_mode != MonitoringMode::Reporting)
    return;
  const DataValue data_value = ApplyIndexRange(item, sampled_value);
  if (!PassesDeadband(item, data_value))
    return;
  item.last_reported_value = data_value;
  QueueNotification(
      item,
      DataChangeNotification{
          .monitored_items = {{.client_handle = item.parameters.client_handle,
                               .value = data_value}}});
}

DataValue ServerSubscription::ApplyIndexRange(const Item& item,
                                              const DataValue& data_value) {
  if (!item.numeric_range || IsBad(data_value.status_code))
    return data_value;
  // A range with no data is reported in the notification: "if the length of
  // the array is dynamic, the Server shall return this status in a Publish
  // response" (OPC UA Part 4 §5.13.2.4 StatusCodes,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.13.2.4).
  DataValue result = data_value;
  auto selected = ApplyNumericRange(data_value.value, *item.numeric_range);
  if (selected) {
    result.value = std::move(*selected);
  } else {
    result.value = Variant{};
    result.set_status(selected.error());
  }
  return result;
}

void ServerSubscription::QueueEventFields(Item& item,
                                          std::vector<Variant> event_fields) {
  if (item.monitoring_mode != MonitoringMode::Reporting)
    return;
  QueueNotification(
      item, EventNotificationList{
                .events = {{.client_handle = item.parameters.client_handle,
                            .event_fields = std::move(event_fields)}}});
}

void ServerSubscription::QueueItemStatus(Item& item, Status status) {
  if (IsAttributeEventNotifier(item.item_to_monitor.attribute_id)) {
    QueueNotification(item, StatusChangeNotification{.status = status.code()});
    return;
  }
  QueueDataChange(item, DataValue{status.code(), DateTime::Now()});
}

void ServerSubscription::QueueNotification(Item& item,
                                           NotificationData notification) {
  pending_notifications_.push_back({.source_item_id = item.monitored_item_id,
                                    .notification = std::move(notification)});
  EnforceQueueLimit(item);
}

void ServerSubscription::EnforceQueueLimit(const Item& item) {
  const auto queue_size = std::max<UInt32>(1, item.parameters.queue_size);
  std::vector<size_t> indices;
  for (size_t i = 0; i < pending_notifications_.size(); ++i) {
    if (pending_notifications_[i].source_item_id == item.monitored_item_id)
      indices.push_back(i);
  }
  if (indices.size() <= queue_size)
    return;

  // OPC UA Part 4 §5.13.1.5 Queue parameters,
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/5.13.1.5: "If
  // discardOldest is TRUE, the oldest value gets deleted from the queue and
  // the next value in the queue gets the flag set. If discardOldest is FALSE,
  // the last value added to the queue gets replaced with the new value. The
  // new value gets the flag set". The flag is the Overflow InfoBit, set only
  // "if the size of the queue is larger than one" (Table 177 DataValue
  // InfoBits, §7.38.1).
  //
  // discardOldest=FALSE used to drop the NEW value and keep the stale one, so
  // a full queue froze on old data until the client drained it.
  const std::size_t erased = item.parameters.discard_oldest
                                 ? indices.front()
                                 : indices[indices.size() - 2];
  // Erasing shifts every later entry down by one.
  const std::size_t flagged =
      (item.parameters.discard_oldest ? indices[1] : indices.back()) - 1;
  pending_notifications_.erase(pending_notifications_.begin() +
                               static_cast<std::ptrdiff_t>(erased));
  if (queue_size > 1)
    SetOverflowBit(pending_notifications_[flagged].notification);
}

void ServerSubscription::SetOverflowBit(NotificationData& notification) {
  // Only a data change carries a DataValue. An event item's overflow is an
  // EventQueueOverflowEventType event instead (§5.13.1.5), not yet produced.
  auto* data_change = std::get_if<DataChangeNotification>(&notification);
  if (!data_change)
    return;
  for (auto& monitored_item : data_change->monitored_items) {
    monitored_item.value.status_info_bits |=
        kStatusInfoTypeDataValue | kStatusInfoBitOverflow;
  }
}

}  // namespace opcua
