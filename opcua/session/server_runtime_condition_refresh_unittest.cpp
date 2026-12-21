#include "opcua/session/server_runtime.h"

#include "opcua/services/condition_refresh.h"
#include "opcua/session/server_runtime_contract_test.h"
#include "opcua/types/standard_node_ids.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace opcua {
namespace {

using test::NumericNode;

// A ConditionRefreshSource that answers every event item with the same
// scripted Conditions and records what it was asked.
class FakeConditionRefreshSource final : public ConditionRefreshSource {
 public:
  bool IsEnabled() const override { return enabled; }

  Awaitable<std::vector<Event>> GetRetainedConditions(
      ServiceContext,
      ReadValueId item_to_monitor,
      std::optional<MonitoringFilter>) override {
    asked.push_back(item_to_monitor.node_id);
    co_return conditions;
  }

  std::shared_ptr<void> SubscribeRefreshRequired(
      std::function<void()> handler) override {
    refresh_required = std::move(handler);
    return std::make_shared<int>(0);
  }

  bool enabled = true;
  std::vector<Event> conditions;
  std::vector<NodeId> asked;
  std::function<void()> refresh_required;
};

Event RetainedCondition() {
  return Event{.event_type_id = NodeId{id::AlarmConditionType},
               .event_id = 4242,
               .time = test::ParseTime("2026-04-22 08:00:00"),
               .severity = kSeverityCritical,
               .source_node_id = NumericNode(9),
               .message = LocalizedText{u"Over limit"},
               .condition_id = NumericNode(10),
               .active = true};
}

// The EventType and EventId of one EventFieldList projected through the
// default select clauses (EventId first, EventType second).
struct Seen {
  NodeId event_type;
  ByteString event_id;
};

class ConditionRefreshTest : public testing::Test {
 protected:
  ConditionRefreshTest() {
    ServiceCallbacks callbacks =
        services_.MakeCallbacks(AnyExecutor{executor_}, backing_states_);
    callbacks.condition_refresh = source_;
    runtime_ = std::make_unique<ServerRuntime>(ServerRuntimeContext{
        .executor = AnyExecutor{executor_},
        .session_manager = session_manager_,
        .callbacks = std::move(callbacks),
        .now = [this] { return now_; },
        .post_delayed_task =
            [this](Duration, std::function<void()> task) {
              scheduled_tasks_.push_back(std::move(task));
            },
    });
  }

  ~ConditionRefreshTest() override {
    for (ConnectionState* connection : connections_) {
      connection->closed = true;
      runtime_->Detach(*connection);
    }
    Drain(executor_);
  }

  template <typename Response, typename Request>
  Response Handle(ConnectionState& connection, Request request) {
    return std::get<Response>(WaitAwaitable(
        executor_,
        runtime_->Handle(connection, RequestBody{std::move(request)})));
  }

  void Activate(ConnectionState& connection) {
    const auto created =
        Handle<CreateSessionResponse>(connection, CreateSessionRequest{});
    const auto activated = Handle<ActivateSessionResponse>(
        connection, ActivateSessionRequest{
                        .session_id = created.session_id,
                        .authentication_token = created.authentication_token,
                        .user_name = LocalizedText{u"operator"},
                        .password = LocalizedText{u"secret"}});
    ASSERT_EQ(activated.status.code(), StatusCode::Good);
    connections_.push_back(&connection);
  }

  SubscriptionId CreateSubscription(ConnectionState& connection) {
    const auto created = Handle<CreateSubscriptionResponse>(
        connection,
        CreateSubscriptionRequest{.parameters = {.publishing_interval_ms = 100,
                                                 .lifetime_count = 60,
                                                 .max_keep_alive_count = 3,
                                                 .publishing_enabled = true}});
    EXPECT_EQ(created.status.code(), StatusCode::Good);
    return created.subscription_id;
  }

  // An event item on the Server object (`events`) or a data item.
  MonitoredItemId CreateItem(ConnectionState& connection,
                             SubscriptionId subscription_id,
                             UInt32 client_handle,
                             bool events) {
    const auto created = Handle<CreateMonitoredItemsResponse>(
        connection,
        CreateMonitoredItemsRequest{
            .subscription_id = subscription_id,
            .items_to_create = {
                {.item_to_monitor = {.node_id = events ? NodeId{id::Server}
                                                       : NumericNode(5),
                                     .attribute_id =
                                         events ? AttributeId::EventNotifier
                                                : AttributeId::Value},
                 .requested_parameters = {.client_handle = client_handle,
                                          .queue_size = 100,
                                          .discard_oldest = true}}}});
    EXPECT_EQ(created.status.code(), StatusCode::Good);
    Drain(executor_);
    return created.results.at(0).monitored_item_id;
  }

  ua::CallMethodResult Call(ConnectionState& connection,
                            NumericId method,
                            std::vector<Variant> arguments,
                            NumericId object = id::ConditionType) {
    const auto response = Handle<ua::CallResponse>(
        connection,
        ua::CallRequest{
            .methods_to_call = {{.object_id = NodeId{object},
                                 .method_id = NodeId{method},
                                 .input_arguments = std::move(arguments)}}});
    EXPECT_EQ(response.results.size(), 1u);
    return response.results.at(0);
  }

  StatusCode Refresh(ConnectionState& connection,
                     SubscriptionId subscription_id) {
    return Call(connection, id::ConditionType_ConditionRefresh,
                {Variant{UInt32{subscription_id}}})
        .status_code.code();
  }

  StatusCode Refresh2(ConnectionState& connection,
                      SubscriptionId subscription_id,
                      MonitoredItemId item_id) {
    return Call(connection, id::ConditionType_ConditionRefresh2,
                {Variant{UInt32{subscription_id}}, Variant{UInt32{item_id}}})
        .status_code.code();
  }

  // Publishes once and returns every event field list delivered, by client
  // handle.
  std::vector<std::pair<UInt32, Seen>> PublishEvents(
      ConnectionState& connection) {
    now_ = now_ + Duration::FromMilliseconds(100);
    auto publish = StartAwaitable<ResponseBody>(
        executor_, runtime_->Handle(connection, RequestBody{PublishRequest{}}));
    Drain(executor_);
    while (!publish->done && !scheduled_tasks_.empty()) {
      now_ = now_ + Duration::FromMilliseconds(100);
      auto task = std::move(scheduled_tasks_.front());
      scheduled_tasks_.erase(scheduled_tasks_.begin());
      task();
      Drain(executor_);
    }
    EXPECT_TRUE(publish->done);
    std::vector<std::pair<UInt32, Seen>> seen;
    if (!publish->done)
      return seen;
    const auto& response = std::get<PublishResponse>(*publish->value);
    for (const auto& data : response.notification_message.notification_data) {
      const auto* events = std::get_if<EventNotificationList>(&data);
      if (!events)
        continue;
      for (const EventFieldList& fields : events->events) {
        EXPECT_GE(fields.event_fields.size(), 2u);
        if (fields.event_fields.size() < 2)
          continue;
        seen.emplace_back(
            fields.client_handle,
            Seen{.event_type = fields.event_fields[1].get<NodeId>(),
                 .event_id = fields.event_fields[0].get<ByteString>()});
      }
    }
    return seen;
  }

  DateTime now_ = test::ParseTime("2026-04-22 09:00:00");
  TestExecutor executor_;
  test::ScriptedServices services_;
  std::shared_ptr<test::BackingStates> backing_states_ =
      std::make_shared<test::BackingStates>();
  ServerSessionManager session_manager_{{
      .authenticator = MakeCoroutineAuthenticator(
          [](LocalizedText, LocalizedText) -> CoStatusOr<AuthenticationResult> {
            co_return AuthenticationResult{.user_id = NumericNode(700, 5),
                                           .multi_sessions = true};
          }),
      .now = [this] { return now_; },
  }};
  std::shared_ptr<FakeConditionRefreshSource> source_ =
      std::make_shared<FakeConditionRefreshSource>();
  std::vector<std::function<void()>> scheduled_tasks_;
  std::vector<ConnectionState*> connections_;
  std::unique_ptr<ServerRuntime> runtime_;
};

// ConditionRefresh2 queues RefreshStart, the retained Condition with its
// original EventId, and RefreshEnd into the one item named. OPC UA Part 9
// §5.5.8 ConditionRefresh2 Method,
// https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.8
TEST_F(ConditionRefreshTest, Refresh2BracketsTheRetainedConditions) {
  source_->conditions = {RetainedCondition()};
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);
  const MonitoredItemId item_id =
      CreateItem(connection, subscription_id, 7, /*events=*/true);

  ASSERT_EQ(Refresh2(connection, subscription_id, item_id), StatusCode::Good);

  const auto seen = PublishEvents(connection);
  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[0].first, 7u);
  EXPECT_EQ(seen[0].second.event_type, NodeId{id::RefreshStartEventType});
  EXPECT_EQ(seen[1].second.event_type, NodeId{id::AlarmConditionType});
  EXPECT_EQ(seen[1].second.event_id, EncodeEventIdByteString(4242));
  EXPECT_EQ(seen[2].second.event_type, NodeId{id::RefreshEndEventType});
  EXPECT_NE(seen[0].second.event_id, seen[2].second.event_id);
  EXPECT_EQ(source_->asked, std::vector<NodeId>{NodeId{id::Server}});
}

// ConditionRefresh replays into every event item of the subscription and
// leaves its data items alone. OPC UA Part 9 §5.5.7 ConditionRefresh Method,
// https://reference.opcfoundation.org/Core/Part9/v105/docs/5.5.7
TEST_F(ConditionRefreshTest, RefreshReplaysIntoEveryEventItem) {
  source_->conditions = {RetainedCondition()};
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);
  CreateItem(connection, subscription_id, 1, /*events=*/true);
  CreateItem(connection, subscription_id, 2, /*events=*/false);
  CreateItem(connection, subscription_id, 3, /*events=*/true);

  ASSERT_EQ(Refresh(connection, subscription_id), StatusCode::Good);

  const auto seen = PublishEvents(connection);
  ASSERT_EQ(seen.size(), 6u);
  std::vector<UInt32> handles;
  for (const auto& [handle, event] : seen) {
    EXPECT_NE(handle, 2u);
    handles.push_back(handle);
  }
  EXPECT_EQ(std::ranges::count(handles, 1u), 3);
  EXPECT_EQ(std::ranges::count(handles, 3u), 3);
  // "Each of the Event copies shall contain the same EventId", for the
  // RefreshStart copies and for the RefreshEnd copies (Part 9 §5.5.7).
  ASSERT_EQ(handles, (std::vector<UInt32>{1, 1, 1, 3, 3, 3}));
  EXPECT_EQ(seen[0].second.event_id, seen[3].second.event_id);
  EXPECT_EQ(seen[2].second.event_id, seen[5].second.event_id);
}

// "The Server shall verify that the SubscriptionId provided is part of the
// Session that is invoking the Method" (Part 9 §5.5.7).
TEST_F(ConditionRefreshTest, RefusesAnotherSessionsSubscription) {
  ConnectionState owner;
  Activate(owner);
  const SubscriptionId subscription_id = CreateSubscription(owner);
  const MonitoredItemId item_id =
      CreateItem(owner, subscription_id, 1, /*events=*/true);
  ConnectionState other;
  Activate(other);

  EXPECT_EQ(Refresh(other, subscription_id), StatusCode::Bad_UserAccessDenied);
  EXPECT_EQ(Refresh2(other, subscription_id, item_id),
            StatusCode::Bad_UserAccessDenied);
  EXPECT_TRUE(source_->asked.empty());
}

TEST_F(ConditionRefreshTest, RefusesUnknownIds) {
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);
  const MonitoredItemId data_item =
      CreateItem(connection, subscription_id, 1, /*events=*/false);

  EXPECT_EQ(Refresh(connection, subscription_id + 100),
            StatusCode::Bad_SubscriptionIdInvalid);
  EXPECT_EQ(Refresh2(connection, subscription_id + 100, 1),
            StatusCode::Bad_SubscriptionIdInvalid);
  EXPECT_EQ(Refresh2(connection, subscription_id, data_item + 100),
            StatusCode::Bad_MonitoredItemIdInvalid);
  // A data item has no event stream to refresh.
  EXPECT_EQ(Refresh2(connection, subscription_id, data_item),
            StatusCode::Bad_MonitoredItemIdInvalid);
  // No event items at all (Part 9 §5.5.7 Table 19).
  EXPECT_EQ(Refresh(connection, subscription_id), StatusCode::Bad_NothingToDo);
}

// Argument checks: OPC UA Part 4 §5.12.2.4 StatusCodes, Table 61,
// https://reference.opcfoundation.org/Core/Part4/v105/docs/5.12.2.4
TEST_F(ConditionRefreshTest, ChecksTheObjectAndTheArguments) {
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);
  const MonitoredItemId item_id =
      CreateItem(connection, subscription_id, 1, /*events=*/true);

  EXPECT_EQ(Call(connection, id::ConditionType_ConditionRefresh,
                 {Variant{UInt32{subscription_id}}}, id::Server)
                .status_code.code(),
            StatusCode::Bad_MethodInvalid);
  EXPECT_EQ(Call(connection, id::ConditionType_ConditionRefresh, {})
                .status_code.code(),
            StatusCode::Bad_ArgumentsMissing);
  EXPECT_EQ(Call(connection, id::ConditionType_ConditionRefresh2,
                 {Variant{UInt32{subscription_id}}})
                .status_code.code(),
            StatusCode::Bad_ArgumentsMissing);
  EXPECT_EQ(Call(connection, id::ConditionType_ConditionRefresh,
                 {Variant{UInt32{subscription_id}}, Variant{UInt32{item_id}}})
                .status_code.code(),
            StatusCode::Bad_TooManyArguments);

  const auto mismatch =
      Call(connection, id::ConditionType_ConditionRefresh2,
           {Variant{UInt32{subscription_id}}, Variant{String{"1"}}});
  EXPECT_EQ(mismatch.status_code.code(), StatusCode::Bad_InvalidArgument);
  ASSERT_EQ(mismatch.input_argument_results.size(), 2u);
  EXPECT_EQ(mismatch.input_argument_results[0].code(), StatusCode::Good);
  EXPECT_EQ(mismatch.input_argument_results[1].code(),
            StatusCode::Bad_TypeMismatch);
  EXPECT_EQ(services_.call_count, 0);
}

// A refresh call mixed with an ordinary one: the refresh is answered here,
// the other goes to the application, and the results keep request order.
TEST_F(ConditionRefreshTest, ForwardsTheOtherMethodsOfTheSameCall) {
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);
  CreateItem(connection, subscription_id, 1, /*events=*/true);

  const auto response = Handle<ua::CallResponse>(
      connection,
      ua::CallRequest{
          .methods_to_call = {
              {.object_id = NumericNode(1), .method_id = NumericNode(2)},
              {.object_id = NodeId{id::ConditionType},
               .method_id = NodeId{id::ConditionType_ConditionRefresh},
               .input_arguments = {Variant{UInt32{subscription_id + 100}}}}}});
  ASSERT_EQ(response.results.size(), 2u);
  EXPECT_EQ(response.results[0].status_code.code(), StatusCode::Good);
  EXPECT_EQ(response.results[1].status_code.code(),
            StatusCode::Bad_SubscriptionIdInvalid);
  EXPECT_EQ(services_.call_count, 1);
}

// A source that is installed but disabled leaves the Call to the application,
// as before the runtime knew the methods.
TEST_F(ConditionRefreshTest, ADisabledSourceLeavesTheCallToTheApplication) {
  source_->enabled = false;
  ConnectionState connection;
  Activate(connection);
  const SubscriptionId subscription_id = CreateSubscription(connection);

  EXPECT_EQ(Refresh(connection, subscription_id), StatusCode::Good);
  EXPECT_EQ(services_.call_count, 1);
}

// RefreshRequired reaches every event item of every session, and no data
// item. OPC UA Part 9 §4.5 Condition state synchronization,
// https://reference.opcfoundation.org/Core/Part9/v105/docs/4.5
TEST_F(ConditionRefreshTest, RefreshRequiredReachesEveryEventItem) {
  ConnectionState first;
  Activate(first);
  const SubscriptionId first_subscription = CreateSubscription(first);
  CreateItem(first, first_subscription, 1, /*events=*/true);
  CreateItem(first, first_subscription, 2, /*events=*/false);
  ConnectionState second;
  Activate(second);
  const SubscriptionId second_subscription = CreateSubscription(second);
  CreateItem(second, second_subscription, 3, /*events=*/true);

  ASSERT_TRUE(source_->refresh_required);
  source_->refresh_required();
  Drain(executor_);

  const auto first_seen = PublishEvents(first);
  ASSERT_EQ(first_seen.size(), 1u);
  EXPECT_EQ(first_seen[0].first, 1u);
  EXPECT_EQ(first_seen[0].second.event_type,
            NodeId{id::RefreshRequiredEventType});
  const auto second_seen = PublishEvents(second);
  ASSERT_EQ(second_seen.size(), 1u);
  EXPECT_EQ(second_seen[0].first, 3u);
  EXPECT_EQ(second_seen[0].second.event_type,
            NodeId{id::RefreshRequiredEventType});
}

}  // namespace
}  // namespace opcua
