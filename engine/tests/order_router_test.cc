// Persist before send (ADR-025), and recovery from each status.

#include "vyuha/oms/order_router.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "quill/Logger.h"
#include "test_gate.h"
#include "vyuha/core/clock.h"
#include "vyuha/core/latency_histogram.h"
#include "vyuha/risk/risk_gate.h"
#include "vyuha/risk/rules.h"
#include "vyuha/risk/scope_book.h"
#include "vyuha/util/log.h"

namespace vyuha::oms {
namespace {

// For tests whose rules keep no state.
risk::GateContext& no_state() {
  static risk::GateContext ctx;
  ctx = {};
  return ctx;
}

using enum OrderStatus;
using E = OrderEvent;
using Recovery = OrderRouter::Recovery;
using BrokerState = BrokerOrderView::State;
using risk::Outcome;

class FixedClock final : public IClock {
 public:
  [[nodiscard]] Nanos now() const noexcept override { return 1'000; }
  [[nodiscard]] Nanos monotonic() const noexcept override { return 1'000; }
};

class LaggingSink final : public IOrderEventSink {
 public:
  // NOLINTNEXTLINE(bugprone-exception-escape): a test's allocation failure may terminate
  [[nodiscard]] bool try_push(const OrderEventRecord& event) noexcept override {
    if (full) {
      return false;
    }
    events.push_back(event);
    return true;
  }
  [[nodiscard]] bool healthy() const noexcept override { return is_healthy; }
  [[nodiscard]] std::uint64_t pushed() const noexcept override { return events.size(); }
  [[nodiscard]] std::uint64_t durable() const noexcept override { return durable_count; }
  [[nodiscard]] bool try_pop_refused(Uuid& order_id) noexcept override {
    if (refused.empty()) {
      return false;
    }
    order_id = refused.back();
    refused.pop_back();
    return true;
  }
  // NOLINTNEXTLINE(bugprone-exception-escape): a test sink; reserve would only move the throw
  void note_outage_refusal(OutageRefusal kind) noexcept override { outage_refusals.push_back(kind); }
  std::vector<Uuid> refused;
  std::vector<OutageRefusal> outage_refusals;
  std::vector<OrderEventRecord> events;
  std::uint64_t durable_count{0};
  bool full{false};
  bool is_healthy{true};
};

class FakeBroker final : public IOrderSender, public IBrokerOrderBook {
 public:
  // NOLINTNEXTLINE(bugprone-exception-escape): a test's allocation failure may terminate
  [[nodiscard]] bool send(const risk::ApprovedOrder& order, std::string_view tag) noexcept override {
    if (busy) {
      return false;
    }
    tags.emplace_back(tag);
    sent_qty.push_back(order.order().qty);
    return true;
  }
  // NOLINTNEXTLINE(bugprone-exception-escape): a test's allocation failure may terminate
  [[nodiscard]] bool cancel(const Order& order) noexcept override {
    if (busy) {
      return false;
    }
    cancels.push_back(order.details.id);
    return true;
  }
  // NOLINTNEXTLINE(bugprone-exception-escape): a test's allocation failure may terminate
  [[nodiscard]] bool modify(const risk::ApprovedModify& approved) noexcept override {
    ++modify_attempts;
    if (busy || refuse_modify) {
      return false;
    }
    modifies.push_back(approved.request());
    modify_clients.emplace_back(approved.order().client_order_id.view());
    return true;
  }
  [[nodiscard]] std::expected<std::vector<BrokerOrderView>, Error> find_by_tag(
      std::string_view tag) override {
    if (book_down) {
      return std::unexpected(Error{ErrorCode::kInvalidArgument, "test: book down"});
    }
    std::vector<BrokerOrderView> out;
    for (const auto& t : tags) {
      if (t == tag) {
        out.push_back(view);
      }
    }
    return out;
  }
  std::vector<std::string> tags;
  std::vector<std::int32_t> sent_qty;
  std::vector<Uuid> cancels;
  std::vector<risk::ModifyRequest> modifies;
  std::vector<std::string> modify_clients;
  int modify_attempts{0};  // refused ones too
  bool refuse_modify{false};
  BrokerOrderView view;
  bool busy{false};
  bool book_down{false};
};

constexpr std::size_t kTagLimit = 20;
constexpr std::string_view kClient = "0190a3b4-7c2d-7e11-8f00-aabbccddeeff";
std::string tag_of_client() { return broker_tag(kClient, kTagLimit); }

OrderDetails order_of(std::int32_t qty, std::string_view client = kClient) {
  OrderDetails d{.is_paper = kPaperOrder};
  d.id.bytes.fill(1);
  for (std::size_t i = 0; i < client.size(); ++i) {  // one id per client id: intake refuses a reused id
    d.id.bytes.at(i % d.id.bytes.size()) ^= static_cast<std::uint8_t>(client[i]);
  }
  EXPECT_TRUE(d.client_order_id.assign(client));
  d.qty = qty;
  d.price = Price::from_units(1'000'000);
  return d;
}

struct Rig {
  SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  Oms oms{sink, clock, 8};
  OrderRouter router{
      oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, testing::open_limits()};

  OrderHandle fresh(std::int32_t qty = 10) { return oms.create(order_of(qty)).value(); }
  // Through the gate, as every order is.
  std::expected<void, Error> submit(OrderHandle h) {
    return router.submit(h, testing::approve(oms.order(h).details, clock));
  }
  OrderHandle restored(OrderStatus status, std::int32_t filled = 0, std::int32_t qty = 10) {
    return restored_as(order_of(qty), status, filled);
  }
  OrderHandle restored_as(const OrderDetails& details, OrderStatus status, std::int32_t filled = 0) {
    RecoveredOrder r{.details = details};
    r.status = status;
    r.seq = 3;
    r.filled_qty = filled;
    return oms.restore(r).value();
  }
};

constexpr Price kOurPrice = Price::from_units(1'000'000);  // order_of's limit price

// The broker's book for a working order, as an adapter that says everything reports it.
BrokerOrderView working(std::int32_t qty, std::optional<Price> price = kOurPrice,
                        std::optional<Price> trigger = std::nullopt, std::int32_t filled = 0) {
  return {.state = filled > 0 ? BrokerState::kPartiallyFilled : BrokerState::kOpen,
          .filled_qty = filled,
          .average_price = filled > 0 ? kOurPrice : Price{},
          .broker_order_id = "B1",
          .qty = qty,
          .price = price,
          .trigger_price = trigger};
}

OrderDetails stop_limit_of(std::int32_t qty) {
  OrderDetails d = order_of(qty);
  d.order_type = OrderType::kSl;
  d.trigger_price = Price::from_units(990'000);
  return d;
}

OrderDetails stop_market_of(std::int32_t qty) {
  OrderDetails d = stop_limit_of(qty);
  d.order_type = OrderType::kSlM;
  d.price.reset();
  return d;
}

OrderDetails market_of(std::int32_t qty) {
  OrderDetails d = order_of(qty);
  d.order_type = OrderType::kMarket;
  d.price.reset();
  return d;
}

TEST(BrokerTag, KeepsLettersAndDigitsAndTheTail) {
  EXPECT_EQ(broker_tag("0190a3b4-7c2d-7e11-8f00-aabbccddeeff", 20), "7e118f00aabbccddeeff");
  EXPECT_EQ(broker_tag("abc-1", 20), "abc1");
  EXPECT_EQ(broker_tag("abcdef", 3), "def");
}

TEST(OrderRouter, NothingIsSentUntilApprovedIsDurable) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  EXPECT_EQ(r.sink.events.size(), 2U);  // NEW, APPROVED

  r.sink.durable_count = 1;  // NEW only
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.oms.order(h).status, kApproved);

  r.sink.durable_count = 2;
  EXPECT_EQ(r.router.poll(), 1U);
  ASSERT_EQ(r.broker.tags.size(), 1U);
  EXPECT_EQ(r.broker.tags[0], tag_of_client());
  EXPECT_EQ(r.oms.order(h).status, kSent);
  EXPECT_EQ(r.router.pending(), 0U);

  r.sink.durable_count = 3;
  EXPECT_EQ(r.router.poll(), 0U);  // and only once
  EXPECT_EQ(r.broker.tags.size(), 1U);
}

TEST(OrderRouter, SendsNothingWhileTheWriterIsUnhealthy) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.sink.durable_count = 2;
  r.sink.is_healthy = false;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  r.sink.is_healthy = true;
  EXPECT_EQ(r.router.poll(), 1U);
}

TEST(OrderRouter, ABusyAdapterIsRetried) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.sink.durable_count = 2;
  r.broker.busy = true;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kApproved);
  r.broker.busy = false;
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kSent);
}

TEST(OrderRouter, AFullSinkAfterSendingNeverSendsAgain) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.sink.durable_count = 2;
  r.sink.full = true;
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kApproved);  // the adapter has it; recording waits
  EXPECT_EQ(r.router.pending(), 1U);
  EXPECT_EQ(r.router.poll(), 0U);
  r.sink.full = false;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kSent);
  EXPECT_EQ(r.broker.tags.size(), 1U);
}

TEST(OrderRouter, OrdersGoOutInOrder) {
  Rig r;
  const OrderHandle a = r.fresh();
  const OrderHandle b = r.oms.create(order_of(5, "second-order")).value();
  ASSERT_TRUE(r.submit(a));
  ASSERT_TRUE(r.submit(b));
  r.sink.durable_count = 4;
  EXPECT_EQ(r.router.poll(), 2U);
  ASSERT_EQ(r.broker.tags.size(), 2U);
  EXPECT_EQ(r.broker.tags[1], "secondorder");
}

TEST(OrderRouter, AnOrderThatMovedOnWhileWaitingIsNotSent) {
  Rig r;
  const OrderHandle h = r.oms.create(order_of(1)).value();
  ASSERT_TRUE(r.submit(h));
  EXPECT_FALSE(r.router.submit(99, testing::approve(r.oms.order(h).details, r.clock)).has_value());
  r.sink.durable_count = 2;
  ASSERT_TRUE(r.oms.record_sent(h));  // something else moved it
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(OrderRouter, AnOrderStorageRefusedIsNeverSentThoughItsEventsCountAsDurable) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.sink.refused.push_back(r.oms.order(h).details.id);
  r.sink.durable_count = 2;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.oms.order(h).status, kRiskRejected);
  EXPECT_EQ(r.oms.refused_by_storage(), 1U);
  EXPECT_EQ(r.router.pending(), 0U);
}

// The owner's rule: one bad request never stops a kill-switch cancel.
TEST(OrderRouter, ADuplicateThenCancelAllStillGoesThrough) {
  Rig r;
  const OrderHandle live = r.fresh();
  ASSERT_TRUE(r.submit(live));
  r.sink.durable_count = 2;
  ASSERT_EQ(r.router.poll(), 1U);
  ASSERT_TRUE(r.oms.apply(live, E::kBrokerAck));

  OrderDetails other = order_of(99);  // the same client_order_id, a different body
  other.id.bytes.fill(2);
  EXPECT_EQ(r.oms.intake(other).error().code, ErrorCode::kOrderDup);

  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 1U);
  EXPECT_EQ(out.failed, 0U);
  ASSERT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.broker.cancels[0], r.oms.order(live).details.id);
  EXPECT_EQ(r.oms.order(live).status, kCancelPending);
}

TEST(OrderRouter, CancelAllIgnoresTheStateOfTheOrderLog) {
  Rig r;
  const OrderHandle live = r.fresh();
  ASSERT_TRUE(r.submit(live));
  r.sink.durable_count = 2;
  ASSERT_EQ(r.router.poll(), 1U);
  ASSERT_TRUE(r.oms.apply(live, E::kBrokerAck));
  const OrderHandle queued = r.oms.create(order_of(5, "queued-order")).value();
  ASSERT_TRUE(r.submit(queued));
  const OrderHandle restored = r.restored(kPartiallyFilled, 1);

  r.sink.is_healthy = false;  // Postgres down, the ring full, and durable() far behind
  r.sink.full = true;
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 2U);  // the live order and the restored one, reconciled or not
  EXPECT_EQ(r.broker.cancels.size(), 2U);
  EXPECT_EQ(r.oms.order(restored).status, kPartiallyFilled);  // the ring is full; the broker has been asked

  r.sink.is_healthy = true;
  r.sink.full = false;
  r.sink.durable_count = 1'000;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 1U);  // the queued order never goes out
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(OrderRouter, ABusyAdapterIsReportedSoCancelAllCanBeRepeated) {
  Rig r;
  const OrderHandle h = r.restored(kOpen);
  r.broker.busy = true;
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 1U);
  EXPECT_EQ(out.failed, 1U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  r.broker.busy = false;
  EXPECT_EQ(r.router.cancel_all().failed, 0U);
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);
}

// The restart rule: a stale order surfacing after a crash must never fire.
TEST(OrderRouterRecovery, ApprovedAndNotAtTheBrokerExpiresAndIsNeverSent) {
  Rig r;
  const OrderHandle h = r.restored(kApproved);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.sink.events.back().from, kApproved);
  EXPECT_EQ(r.sink.events.back().to, kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kExpiredOnRestart);

  r.sink.durable_count = r.sink.events.size();
  EXPECT_FALSE(r.oms.can_send(h));
  EXPECT_FALSE(r.submit(h).has_value());  // nor can anyone queue it by hand
  EXPECT_EQ(r.router.pending(), 0U);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(OrderRouterRecovery, ExpiryThatCantBeRecordedLeavesTheOrderBlocked) {
  Rig r;
  const OrderHandle h = r.restored(kApproved);
  r.sink.full = true;
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.order(h).status, kApproved);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
  EXPECT_FALSE(r.oms.can_send(h));
  EXPECT_FALSE(r.submit(h).has_value());

  r.sink.full = false;  // the next pass finishes the job
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(OrderRouterRecovery, AdoptionThatCantBeRecordedLeavesTheOrderBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  const OrderHandle h = r.restored(kApproved);
  r.sink.full = true;
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.order(h).status, kApproved);
  EXPECT_FALSE(r.oms.can_send(h));  // the broker has it: this must not look sendable
  EXPECT_FALSE(r.submit(h).has_value());
  EXPECT_EQ(r.broker.tags.size(), 1U);
}

// The broker's book can lag: a late fill on an expired order is a fact, so it's recorded and raised, not
// lost.
TEST(OrderRouterRecovery, AFillOnAnExpiredOrderIsRecordedAndRaised) {
  Rig r;
  const OrderHandle h = r.restored(kApproved);
  ASSERT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  ASSERT_TRUE(r.oms.apply(h, E::kPartialFill, {.fill_qty = 2, .fill_price = Price::from_units(10'000)}));
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.oms.order(h).filled_qty, 2);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kReconMismatch);
}

// A failed read isn't "not at the broker": expiring on it would disown a live order at every restart.
TEST(OrderRouterRecovery, ABookThatCantBeReadChangesNothing) {
  for (const OrderStatus status : {kApproved, kSent, kUnknown, kOpen}) {
    Rig r;
    r.broker.book_down = true;
    const OrderHandle h = r.restored(status);
    const std::size_t events = r.sink.events.size();
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
    EXPECT_EQ(r.oms.order(h).status, status);
    EXPECT_EQ(r.sink.events.size(), events);
    EXPECT_TRUE(r.oms.order(h).needs_reconcile);
    EXPECT_FALSE(r.oms.can_send(h));
  }
}

// A book that can't be true of this order must never settle it (positions read these events).
TEST(OrderRouterRecovery, ABookThatContradictsTheOrderStaysBlocked) {
  struct Case {
    const char* name;
    BrokerState state;
    std::int32_t filled;
    std::int32_t broker_qty;
  };
  for (const Case& c : {Case{"filled, under our qty", BrokerState::kFilled, 5, 0},
                        Case{"filled, past our qty", BrokerState::kFilled, 15, 0},
                        Case{"another qty", BrokerState::kOpen, 0, 15},
                        Case{"open with all of it filled", BrokerState::kOpen, 10, 0},
                        Case{"rejected, but it traded", BrokerState::kRejected, 2, 0},
                        Case{"partly filled, past our qty", BrokerState::kPartiallyFilled, 12, 0}}) {
    for (const OrderStatus status : {kApproved, kSent, kUnknown}) {
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = {.state = c.state,
                       .filled_qty = c.filled,
                       .average_price = Price::from_units(10'000),
                       .qty = c.broker_qty};
      const OrderHandle h = r.restored(status);
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << c.name;
      EXPECT_EQ(r.oms.order(h).filled_qty, 0) << c.name;
      EXPECT_EQ(r.oms.recon_mismatches(), 1U) << c.name;
      EXPECT_TRUE(r.oms.order(h).needs_reconcile) << c.name;
      EXPECT_EQ(r.oms.order(h).status, kUnknown) << c.name;  // handed over, never sent again
    }
  }
}

TEST(OrderRouterRecovery, OpenWithFillsIsPartlyFilled) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen, .filled_qty = 5, .average_price = Price::from_units(10'000)};
  const OrderHandle h = r.restored(kSent);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kPartiallyFilled);
  EXPECT_EQ(r.oms.order(h).filled_qty, 5);
  EXPECT_EQ(r.sink.events.back().fill_qty, 5);
}

// The kill switch's flatten orders queue behind whatever went before, so nothing here may wedge the queue.
TEST(OrderRouter, NewOrdersStillGoOutAfterCancelAll) {
  Rig r;
  const OrderHandle sent = r.fresh();
  ASSERT_TRUE(r.submit(sent));
  r.sink.durable_count = r.sink.events.size();
  ASSERT_EQ(r.router.poll(), 1U);

  OrderDetails queued_details = order_of(10, "client-queued");
  queued_details.id.bytes.fill(2);
  const OrderHandle queued = r.oms.create(queued_details).value();
  ASSERT_TRUE(r.submit(queued));
  ASSERT_TRUE(r.router.cancel_all().failed == 0U);
  EXPECT_EQ(r.router.pending(), 0U);

  OrderDetails later_details = order_of(10, "client-later");
  later_details.id.bytes.fill(3);
  const OrderHandle later = r.oms.create(later_details).value();
  ASSERT_TRUE(r.submit(later));
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(later).status, kSent);
  EXPECT_EQ(r.oms.order(queued).status, kExpired);  // ended by the cancel, and never went out
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(OrderRouter, CancelAllAsksForAnOrderHandedOverButNotYetRecorded) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.sink.durable_count = r.sink.events.size();
  r.sink.full = true;  // the adapter takes it, and SENT can't be recorded
  ASSERT_EQ(r.router.poll(), 1U);
  ASSERT_EQ(r.oms.order(h).status, kApproved);
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 1U);
  EXPECT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.router.poll(), 0U);  // never sent twice
  EXPECT_EQ(r.broker.tags.size(), 1U);
}

TEST(OrderRouter, CancelAllAsksForARestoredApprovedOrderButNotAQueuedOne) {
  Rig r;
  const OrderHandle restored = r.restored(kApproved);
  OrderDetails queued_details = order_of(10, "client-queued");
  queued_details.id.bytes.fill(2);
  const OrderHandle queued = r.oms.create(queued_details).value();
  ASSERT_TRUE(r.submit(queued));
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 1U);
  ASSERT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.broker.cancels.front(), r.oms.order(restored).details.id);
}

// The confirm was lost in the crash, and the broker's book says what the order now is.
TEST(OrderRouterRecovery, AModifyInFlightTakesTheBrokersValues) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = working(5);
  const OrderHandle h = r.restored(kModifyPending);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.order(h).details.qty, 5);
  EXPECT_EQ(r.oms.order(h).details.price, kOurPrice);
}

// ADR-029, amended again (owner, 2026-11-29): an order caught by the crash with a modify and a cancel both
// out is CANCEL_PENDING, its row holds the higher qty, and restore doesn't know a modify is out. Its qty is
// checked against the broker's as an OPEN order's is, and a broker-FILLED order must come back FILLED, or it
// stays blocked with RECON_MISMATCH. Buy 10, a raise to 14 recorded (row qty 14), then a cancel recorded.
TEST(OrderRouterRecovery, ACancelPendingRaiseTheBrokerRefusedAndFilledStaysBlocked) {
  for (const std::int32_t broker_qty : {10, 0}) {  // 0: the adapter didn't say, so only the backstop sees it
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = {.state = BrokerState::kFilled,
                     .filled_qty = 10,
                     .average_price = Price::from_units(1'000'000),
                     .broker_order_id = "B1",
                     .qty = broker_qty};
    const OrderHandle h = r.restored(kCancelPending, 0, 14);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << "broker qty " << broker_qty;
    EXPECT_GE(r.oms.recon_mismatches(), 1U);
    EXPECT_TRUE(r.oms.order(h).needs_reconcile);  // blocked: never a working, modifiable 10/14
    if (broker_qty == 10) {
      EXPECT_EQ(r.oms.order(h).status, kCancelPending);  // the qty check stops it before anything is applied
    } else {
      // The backstop runs after the catch-up fills, which are facts and stay recorded (ADR-024).
      EXPECT_EQ(r.oms.order(h).filled_qty, 10);
    }
  }
}

TEST(OrderRouterRecovery, ACancelPendingRaiseWhoseCancelTheBrokerRefusedStaysBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = working(10);
  const OrderHandle h = r.restored(kCancelPending, 0, 14);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);  // not OPEN at 14: still reachable by cancel_all
  EXPECT_EQ(r.router.cancel_all().asked, 1U);
}

// The cut variant: the row keeps 10 while a cut to 6 is out. The broker at 6 took the cut: blocked. At 10 it
// refused the cut and the cancel: the order is what the OMS says, so it resolves (this one held before too).
TEST(OrderRouterRecovery, ACancelPendingCutIsCheckedAgainstTheBrokersQty) {
  {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = working(6);
    const OrderHandle h = r.restored(kCancelPending, 0, 10);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
    EXPECT_EQ(r.oms.recon_mismatches(), 1U);
    EXPECT_TRUE(r.oms.order(h).needs_reconcile);
  }
  {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = working(10);
    const OrderHandle h = r.restored(kCancelPending, 0, 10);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, kOpen);
    EXPECT_EQ(r.oms.recon_mismatches(), 0U);
  }
}

TEST(OrderRouterRecovery, ABrokerQtyWeDontKnowAboutStaysBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen, .broker_order_id = "B1", .qty = 20};
  const OrderHandle h = r.restored(kOpen);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
}

TEST(OrderRouterRecovery, ANeverSentOrderAmongOthersExpiresAlone) {
  Rig r;
  const OrderHandle had = r.restored(kApproved);
  RecoveredOrder other{.details = order_of(10, "0190a3b4-7c2d-7e11-8f00-000000000099")};
  other.details.id.bytes.fill(2);
  other.status = kApproved;
  other.seq = 2;
  const OrderHandle lacked = r.oms.restore(other).value();
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen, .broker_order_id = "B1"};
  EXPECT_EQ(r.router.recover(had, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.router.recover(lacked, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(had).status, kOpen);
  EXPECT_EQ(r.oms.order(lacked).status, kExpired);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 1U);
}

TEST(OrderRouterRecovery, ApprovedAndAtTheBrokerIsAdoptedNotSent) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen, .broker_order_id = "B1"};
  const OrderHandle h = r.restored(kApproved);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.order(h).broker_order_id.view(), "B1");
  EXPECT_FALSE(r.oms.order(h).needs_reconcile);
}

TEST(OrderRouterRecovery, SentAndNotAtTheBrokerIsNeverResent) {
  Rig r;
  const OrderHandle h = r.restored(kSent);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.oms.order(h).status, kBrokerRejected);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kReconMismatch);
}

TEST(OrderRouterRecovery, UnknownTakesTheBrokersState) {
  for (const auto& [state, filled, want] :
       {std::tuple{BrokerState::kOpen, 0, kOpen},
        std::tuple{BrokerState::kPartiallyFilled, 4, kPartiallyFilled},
        std::tuple{BrokerState::kFilled, 10, kFilled}, std::tuple{BrokerState::kCancelled, 4, kCancelled},
        std::tuple{BrokerState::kRejected, 0, kBrokerRejected}}) {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = {.state = state, .filled_qty = filled, .average_price = Price::from_units(10'000)};
    const OrderHandle h = r.restored(kUnknown);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, want);
    EXPECT_EQ(r.oms.order(h).filled_qty, filled);
    EXPECT_EQ(r.sink.events.back().fill_qty, filled);  // for the position projector
    EXPECT_EQ(r.router.poll(), 0U);
    EXPECT_EQ(r.broker.tags.size(), 1U);
  }
}

// ---- an UNKNOWN order's price and trigger (M2.5c-recon) ----

constexpr Price kOurTrigger = Price::from_units(990'000);  // stop_limit_of's and stop_market_of's
constexpr Price kOtherPrice = Price::from_units(1'050'000);
constexpr Price kOtherTrigger = Price::from_units(980'000);

// Restored orders that reconcile_unknown settles: APPROVED and SENT ones become UNKNOWN first.
constexpr std::array kReconciledAsUnknown{kApproved, kSent, kUnknown};

// The broker's book differs from ours: held, with nothing changed and nothing sent.
void expect_unknown_is_held(const OrderDetails& ours, const BrokerOrderView& book) {
  for (const OrderStatus status : kReconciledAsUnknown) {
    SCOPED_TRACE(to_string(status));
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = book;
    const OrderHandle h = r.restored_as(ours, status);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
    const Order& order = r.oms.order(h);
    EXPECT_EQ(order.status, kUnknown);
    EXPECT_TRUE(order.needs_reconcile);
    EXPECT_EQ(order.details, ours);
    EXPECT_EQ(order.filled_qty, 0);
    EXPECT_EQ(r.oms.recon_mismatches(), 1U);
    EXPECT_EQ(r.sink.events.back().reason_code.view(), kReconMismatch);
    r.sink.durable_count = r.sink.events.size();
    EXPECT_FALSE(r.oms.can_send(h));
    EXPECT_EQ(r.router.poll(), 0U);
    EXPECT_EQ(r.broker.tags.size(), 1U);  // the one it had
    EXPECT_TRUE(r.broker.modifies.empty());
    EXPECT_TRUE(r.broker.cancels.empty());
    EXPECT_EQ(r.router.cancel_all().asked, 1U);  // still reachable by the kill switch
  }
}

void expect_unknown_resolves(const OrderDetails& ours, const BrokerOrderView& book, OrderStatus want) {
  for (const OrderStatus status : kReconciledAsUnknown) {
    SCOPED_TRACE(to_string(status));
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = book;
    const OrderHandle h = r.restored_as(ours, status);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, want);
    EXPECT_EQ(r.oms.order(h).filled_qty, book.filled_qty);
    EXPECT_FALSE(r.oms.order(h).needs_reconcile);
    EXPECT_EQ(r.oms.order(h).details, ours);  // the broker's values are never taken as ours
    EXPECT_EQ(r.oms.recon_mismatches(), 0U);
  }
}

TEST(OrderRouterRecovery, AnUnknownOrderWorkingAtAnotherPriceIsHeld) {
  expect_unknown_is_held(order_of(10), working(10, kOtherPrice));
  expect_unknown_is_held(order_of(10), working(10, kOtherPrice, std::nullopt, 4));  // partly filled there
  expect_unknown_is_held(order_of(10), working(0, kOtherPrice));                    // and no qty said
  expect_unknown_is_held(stop_limit_of(10), working(10, kOtherPrice, kOurTrigger));
  BrokerOrderView open_with_fills = working(10, kOtherPrice, std::nullopt, 4);
  open_with_fills.state = BrokerState::kOpen;
  expect_unknown_is_held(order_of(10), open_with_fills);
}

TEST(OrderRouterRecovery, AnUnknownOrderWorkingAtAnotherTriggerIsHeld) {
  for (const std::int32_t filled : {0, 4}) {
    expect_unknown_is_held(stop_limit_of(10), working(10, kOurPrice, kOtherTrigger, filled));
    expect_unknown_is_held(stop_market_of(10), working(10, std::nullopt, kOtherTrigger, filled));
    expect_unknown_is_held(stop_market_of(10), working(10, Price{}, kOtherTrigger, filled));
  }
}

TEST(OrderRouterRecovery, AnUnknownOrderWorkingAtOurPriceAndTriggerResolves) {
  for (const std::int32_t filled : {0, 4}) {
    const OrderStatus want = filled > 0 ? kPartiallyFilled : kOpen;
    expect_unknown_resolves(order_of(10), working(10, kOurPrice, std::nullopt, filled), want);
    expect_unknown_resolves(stop_limit_of(10), working(10, kOurPrice, kOurTrigger, filled), want);
    expect_unknown_resolves(stop_market_of(10), working(10, std::nullopt, kOurTrigger, filled), want);
  }
}

// Absent or 0 is "the adapter didn't say", which is no difference. An UNKNOWN order was only ever SENT, so no
// modify can be out for it, and a value the broker didn't give is not asked for.
TEST(OrderRouterRecovery, AnUnknownOrderWhosePriceAndTriggerTheBrokerDidNotSayResolves) {
  for (const std::optional<Price> none : {std::optional<Price>{}, std::optional<Price>{Price{}}}) {
    for (const std::int32_t filled : {0, 4}) {
      const OrderStatus want = filled > 0 ? kPartiallyFilled : kOpen;
      for (const std::int32_t qty : {0, 10}) {
        for (const OrderDetails& ours :
             {order_of(10), stop_limit_of(10), stop_market_of(10), market_of(10)}) {
          expect_unknown_resolves(ours, working(qty, none, none, filled), want);
        }
      }
    }
  }
}

// What the broker has ended can't trade again, so its price no longer matters.
TEST(OrderRouterRecovery, AnUnknownOrderTheBrokerEndedSettlesWhateverPriceItShows) {
  for (const auto& [state, filled, want] :
       {std::tuple{BrokerState::kFilled, 10, kFilled}, std::tuple{BrokerState::kCancelled, 0, kCancelled},
        std::tuple{BrokerState::kCancelled, 4, kCancelled},
        std::tuple{BrokerState::kRejected, 0, kBrokerRejected}}) {
    BrokerOrderView book = working(10, kOtherPrice, kOtherTrigger, filled);
    book.state = state;
    for (const OrderDetails& ours : {order_of(10), stop_limit_of(10), stop_market_of(10), market_of(10)}) {
      expect_unknown_resolves(ours, book, want);
    }
  }
}

// One from this run, not restored: the ack timed out. Held, it stays UNKNOWN, takes no modify and is sent
// nothing; once the book agrees it resolves.
TEST(OrderRouterRecovery, AnOrderWhoseAckTimedOutIsHeldUntilTheBrokersPriceAgrees) {
  Rig r;
  const OrderHandle h = r.fresh();
  risk::ApprovedModify cut = [&] {
    Order acked = r.oms.order(h);
    acked.status = kOpen;
    return testing::approve_modify(acked, {.qty = 5}, r.clock);
  }();
  ASSERT_TRUE(r.submit(h));
  r.sink.durable_count = r.sink.events.size();
  ASSERT_EQ(r.router.poll(), 1U);
  ASSERT_TRUE(r.oms.apply(h, E::kAckTimeout));
  r.broker.view = working(10, kOtherPrice);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.order(h).status, kUnknown);
  EXPECT_EQ(r.oms.order(h).details.price, kOurPrice);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  EXPECT_FALSE(r.router.modify(h, std::move(cut)).has_value());
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 1U);
  EXPECT_TRUE(r.broker.modifies.empty());

  r.broker.view = working(10);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
}

// A broker that shows a price on an order that has none (a MARKET or SL-M one) is saying something we don't
// have, so it is a difference, and the order is held: on this path as on an OPEN order's. An adapter whose
// broker reports such a price must leave it out (M3).
TEST(OrderRouterRecovery, ABrokersPriceOnAnOrderThatHasNoneHoldsItUnknownOrOpen) {
  struct Case {
    OrderDetails ours;
    BrokerOrderView book;
  };
  for (const Case& c : {Case{.ours = market_of(10), .book = working(10, kOtherPrice)},
                        Case{.ours = stop_market_of(10), .book = working(10, kOtherPrice, kOurTrigger)}}) {
    expect_unknown_is_held(c.ours, c.book);
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = c.book;
    const OrderHandle open = r.restored_as(c.ours, kOpen);
    EXPECT_EQ(r.router.recover(open, r.broker), Recovery::kUnresolved);
    EXPECT_TRUE(r.oms.order(open).needs_reconcile);
    EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  }
}

TEST(OrderRouterRecovery, NewNeverReachedTheBrokerAndIsRejected) {
  Rig r;
  const OrderHandle h = r.restored(kNew);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kRiskRejected);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(OrderRouterRecovery, TwoOrdersWithOneTagAreNeverGuessedAt) {
  Rig r;
  r.broker.tags = {tag_of_client(), tag_of_client()};
  const OrderHandle h = r.restored(kApproved);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 2U);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
}

TEST(OrderRouterRecovery, AnOpenOrderCatchesUpOnWhatItMissed) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {
      .state = BrokerState::kCancelled, .filled_qty = 6, .average_price = Price::from_units(10'000)};
  const OrderHandle h = r.restored(kPartiallyFilled, 2);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).filled_qty, 6);
  EXPECT_EQ(r.oms.order(h).status, kCancelled);
  EXPECT_EQ(r.oms.recon_mismatches(), 0U);
}

TEST(OrderRouterRecovery, PendingStatesResolve) {
  {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = working(10);  // a working order needs the broker's values to resolve (ADR-029, third)
    const OrderHandle h = r.restored(kCancelPending);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, kOpen);
  }
  {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = {.state = BrokerState::kCancelled};
    const OrderHandle h = r.restored(kCancelPending);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, kCancelled);
  }
  {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = {.state = BrokerState::kCancelled};
    const OrderHandle h = r.restored(kModifyPending);
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
    EXPECT_EQ(r.oms.order(h).status, kCancelled);
  }
}

// ADR-029, amended a third time (owner, 2026-11-29): BrokerOrderView::qty 0 means the adapter didn't say.
// An order restored mid-change (MODIFY_PENDING, CANCEL_PENDING, or PARTIALLY_FILLED, which a fill during a
// modify leaves with the raised qty in its row) that the broker still has working is held: resolving it
// would take the row's raised qty as the order's, and a later "cut" below it would skip R-KILL and raise it
// at the broker. Buy 10, a raise to 14 recorded (row qty 14), then the crash.
TEST(OrderRouterRecovery, AMidChangeOrderTheBrokerHasWorkingWithoutAQtyStaysBlocked) {
  for (const OrderStatus status : {kModifyPending, kCancelPending, kPartiallyFilled}) {
    for (const std::optional<Price> price : {std::optional<Price>{kOurPrice}, std::optional<Price>{}}) {
      const std::int32_t filled = status == kPartiallyFilled ? 2 : 0;
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = working(0, price, std::nullopt, filled);
      const OrderHandle h = r.restored(status, filled, 14);
      const std::string name = std::string(to_string(status)) + (price ? " priced" : " bare");
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << name;
      EXPECT_EQ(r.oms.order(h).status, status) << name;
      EXPECT_EQ(r.oms.order(h).details.qty, 14) << name;
      EXPECT_TRUE(r.oms.order(h).needs_reconcile) << name;
      EXPECT_EQ(r.oms.recon_mismatches(), 1U) << name;
      EXPECT_EQ(r.router.cancel_all().asked, 1U) << name;  // still reachable by the kill switch
    }
  }
}

// The code reviewer's probe: the cancel was refused and 3 traded, and the broker gave no qty. It must not
// come back PARTIALLY_FILLED 3/14 and working.
TEST(OrderRouterRecovery, ACancelPendingWithFillsAndNoBrokerQtyStaysBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen,
                   .filled_qty = 3,
                   .average_price = kOurPrice,
                   .broker_order_id = "B1",
                   .price = kOurPrice};
  const OrderHandle h = r.restored(kCancelPending, 0, 14);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_NE(r.oms.order(h).status, kPartiallyFilled);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
}

// An OPEN row never holds a pending change (a modify's request is durable before it is sent, ADR-025, and
// puts the row in MODIFY_PENDING), so an adapter that gives no values still settles it. Guard against
// over-blocking: this held before the fix too.
TEST(OrderRouterRecovery, AnOpenOrderWithoutBrokerValuesStillResolves) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kOpen, .broker_order_id = "B1"};
  const OrderHandle h = r.restored(kOpen);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.recon_mismatches(), 0U);
}

// The same for a price or trigger the order has: a mid-change order whose broker didn't say it is held, since
// a price change may have been out (a restored order doesn't know).
TEST(OrderRouterRecovery, AMidChangeOrderWithoutTheBrokersPriceOrTriggerStaysBlocked) {
  for (const OrderStatus status : {kModifyPending, kCancelPending, kPartiallyFilled}) {
    const std::int32_t filled = status == kPartiallyFilled ? 2 : 0;
    {
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = working(10, std::nullopt, std::nullopt, filled);
      const OrderHandle h = r.restored(status, filled);
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << to_string(status) << " no price";
      EXPECT_TRUE(r.oms.order(h).needs_reconcile);
    }
    {
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = working(10, kOurPrice, std::nullopt, filled);
      const OrderHandle h = r.restored_as(stop_limit_of(10), status, filled);
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << to_string(status) << " no trigger";
      EXPECT_TRUE(r.oms.order(h).needs_reconcile);
    }
  }
}

// The code reviewer's probe: a price modify out, a cancel recorded, the crash. The broker applied the modify
// and refused the cancel: the order must not come back OPEN at the old price. The same for a trigger, and for
// every working status (ADR-029, amended a third time).
TEST(OrderRouterRecovery, APriceOrTriggerTheBrokerChangedStaysBlocked) {
  for (const OrderStatus status : {kOpen, kPartiallyFilled, kCancelPending, kModifyPending}) {
    const std::int32_t filled = status == kPartiallyFilled ? 2 : 0;
    {
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = working(10, Price::from_units(1'100'000), std::nullopt, filled);
      const OrderHandle h = r.restored(status, filled);
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << to_string(status) << " price";
      EXPECT_EQ(r.oms.order(h).details.price, kOurPrice);
      EXPECT_TRUE(r.oms.order(h).needs_reconcile);
      EXPECT_EQ(r.oms.recon_mismatches(), 1U);
    }
    {
      Rig r;
      r.broker.tags = {tag_of_client()};
      r.broker.view = working(10, kOurPrice, Price::from_units(980'000), filled);
      const OrderHandle h = r.restored_as(stop_limit_of(10), status, filled);
      EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved) << to_string(status) << " trigger";
      EXPECT_TRUE(r.oms.order(h).needs_reconcile);
      EXPECT_EQ(r.oms.recon_mismatches(), 1U);
    }
  }
}

// No false positive: a MARKET order has no price and a LIMIT order no trigger, and an adapter may report
// either as absent or as 0. Guard against over-blocking: this held before the fix too.
TEST(OrderRouterRecovery, AMarketOrderOrOneWithoutATriggerIsNotAPriceMismatch) {
  OrderDetails market = order_of(10);
  market.order_type = OrderType::kMarket;
  market.price.reset();
  for (const OrderStatus status : {kOpen, kCancelPending}) {
    for (const std::optional<Price> none : {std::optional<Price>{}, std::optional<Price>{Price{}}}) {
      {
        Rig r;
        r.broker.tags = {tag_of_client()};
        r.broker.view = working(10, none, none);
        const OrderHandle h = r.restored_as(market, status);
        EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved) << to_string(status) << " market";
        EXPECT_EQ(r.oms.order(h).status, kOpen);
        EXPECT_EQ(r.oms.recon_mismatches(), 0U);
      }
      {
        Rig r;
        r.broker.tags = {tag_of_client()};
        r.broker.view = working(10, kOurPrice, none);
        const OrderHandle h = r.restored(status);
        EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved) << to_string(status) << " limit";
        EXPECT_EQ(r.oms.order(h).status, kOpen);
        EXPECT_EQ(r.oms.recon_mismatches(), 0U);
      }
    }
  }
}

// A qty above the row's can't be ours: the row holds the higher of the old and new qty while a modify is out.
TEST(OrderRouterRecovery, AModifyPendingAboveItsRowsQtyStaysBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = working(12);
  const OrderHandle h = r.restored(kModifyPending);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.order(h).status, kModifyPending);
  EXPECT_EQ(r.oms.order(h).details.qty, 10);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
}

// The owner (ADR-029, amended a third time): a broker-CANCELLED order restored as MODIFY_PENDING records only
// the broker's cancel. No modify answer nobody sent goes in the log, whether or not the book gives values.
TEST(OrderRouterRecovery, AModifyPendingTheBrokerCancelledRecordsOnlyTheCancel) {
  for (const bool values : {false, true}) {
    Rig r;
    r.broker.tags = {tag_of_client()};
    r.broker.view = {.state = BrokerState::kCancelled, .broker_order_id = "B1"};
    if (values) {
      r.broker.view.qty = 6;
      r.broker.view.price = Price::from_units(1'100'000);
    }
    const OrderHandle h = r.restored(kModifyPending);
    const std::size_t before = r.sink.events.size();
    EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kResolved) << values;
    EXPECT_EQ(r.oms.order(h).status, kCancelled);
    ASSERT_EQ(r.sink.events.size(), before + 1) << values;  // one row: the cancel
    const OrderEventRecord& row = r.sink.events.back();
    EXPECT_EQ(row.from, kModifyPending);
    EXPECT_EQ(row.to, kCancelled);
    EXPECT_FALSE(row.modify.applied);
    EXPECT_EQ(row.modify.qty, 0);
    EXPECT_EQ(row.modify.row_qty, 0);
  }
}

// Pinned: the broker rejected an order we have as CANCEL_PENDING. A post-ack reject isn't a cancel's answer:
// held, never guessed into CANCELLED or OPEN.
TEST(OrderRouterRecovery, ACancelPendingTheBrokerRejectedStaysBlocked) {
  Rig r;
  r.broker.tags = {tag_of_client()};
  r.broker.view = {.state = BrokerState::kRejected, .broker_order_id = "B1", .qty = 10, .price = kOurPrice};
  const OrderHandle h = r.restored(kCancelPending);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
}

TEST(OrderRouterRecovery, AnOpenOrderTheBrokerLacksIsAMismatch) {
  Rig r;
  const OrderHandle h = r.restored(kOpen);
  EXPECT_EQ(r.router.recover(h, r.broker), Recovery::kUnresolved);
  EXPECT_EQ(r.oms.recon_mismatches(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_TRUE(r.oms.order(h).needs_reconcile);
}

// Invariant 1: what reaches the adapter is what the gate passed, and the APPROVED event says which limit set.
TEST(OrderRouter, SendsWhatTheGateApprovedAndRecordsItsStamp) {
  Rig r;
  const OrderHandle h = r.fresh(7);
  ASSERT_TRUE(r.submit(h));
  ASSERT_EQ(r.sink.events.size(), 2U);
  EXPECT_EQ(r.sink.events[1].to, kApproved);
  EXPECT_TRUE(r.sink.events[1].gate.has_value());
  EXPECT_FALSE(r.sink.events[0].gate.has_value());  // NEW isn't the gate's
  r.sink.durable_count = 2;
  ASSERT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.broker.sent_qty, std::vector<std::int32_t>{7});
}

TEST(OrderRouter, AnApprovalForAnotherOrderIsRefused) {
  Rig r;
  const OrderHandle h = r.fresh(10);
  OrderDetails bigger = r.oms.order(h).details;
  bigger.qty = 1'000;  // same id, different body: not what the order is
  EXPECT_EQ(r.router.submit(h, testing::approve(bigger, r.clock)).error().code, ErrorCode::kInvalidArgument);
  OrderDetails other = order_of(10, "other-client");
  other.id.bytes.fill(9);
  EXPECT_EQ(r.router.submit(h, testing::approve(other, r.clock)).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.oms.order(h).status, kNew);
  EXPECT_EQ(r.sink.events.size(), 1U);  // nothing recorded
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(OrderRouter, AFullSinkAtSubmitLeavesTheOrderNew) {
  Rig r;
  const OrderHandle h = r.fresh();
  r.sink.full = true;
  EXPECT_EQ(r.submit(h).error().code, ErrorCode::kCapacityExceeded);
  EXPECT_EQ(r.oms.order(h).status, kNew);
  EXPECT_EQ(r.router.pending(), 0U);
  r.sink.full = false;
  EXPECT_TRUE(r.submit(h).has_value());  // a fresh evaluation goes through
}

// Oms::apply can mark an order APPROVED, but only the router's queue reaches the adapter, and it takes only
// the gate's approval of a NEW order.
TEST(OrderRouter, AnOrderMarkedApprovedWithoutTheGateIsNeverSent) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.oms.apply(h, E::kRiskApprove));
  EXPECT_FALSE(r.submit(h).has_value());
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
}

Outcome pass_rule(const risk::GateContext& /*ctx*/, const OrderDetails& /*order*/,
                  const risk::GateFacts& /*facts*/) noexcept {
  return {};
}
template <std::size_t... I>
constexpr std::array<risk::Rule, risk::kRuleCount> all_pass(std::index_sequence<I...> /*seq*/) {
  return {risk::Rule{.code = static_cast<risk::RuleCode>(I + 1), .eval = &pass_rule}...};
}
constexpr auto kAllPass = all_pass(std::make_index_sequence<risk::kRuleCount>{});

// A paper flag left at its default can't reach a live sender, and a live approval can't go to paper.
TEST(OrderRouter, PaperAndLiveDontMix) {
  Rig r;
  OrderRouter live{
      r.oms, r.sink, r.broker, Venue::kLive, {.tag_limit = kTagLimit, .capacity = 8}, testing::open_limits()};
  const OrderHandle paper = r.fresh();
  EXPECT_EQ(live.submit(paper, testing::approve(r.oms.order(paper).details, r.clock)).error().code,
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.oms.order(paper).status, kNew);

  OrderDetails real = order_of(10, "live-client");
  real.id.bytes.fill(4);
  real.is_paper = kLiveOrder;
  const OrderHandle h = r.oms.create(real).value();
  const auto gate = risk::RiskGate::create(kAllPass, r.clock).value();
  auto decision = gate.evaluate(no_state(), real);
  ASSERT_TRUE(decision.approved.has_value());
  EXPECT_EQ(r.router.submit(h, std::move(decision.approved).value()).error().code,  // NOLINT
            ErrorCode::kInvalidArgument);                                           // the paper router
  auto again = gate.evaluate(no_state(), real);
  ASSERT_TRUE(again.approved.has_value());
  EXPECT_TRUE(live.submit(h, std::move(again.approved).value()).has_value());  // NOLINT
}

// Evaluated and submitted in one pass: an approval held back may predate a kill switch or a limit cut. A
// stale one ends the order (owner, 2026-11-08): RISK_REJECTED with R-APPROVAL-STALE and the stamp, no retry.
TEST(OrderRouter, AStaleApprovalRejectsTheOrderForGood) {
  Rig r;  // the OMS clock reads 1'000
  const OrderHandle h = r.fresh();
  const SimClock too_old(1'000 - kDefaultApprovalMaxAge - 1);
  EXPECT_EQ(r.router.submit(h, testing::approve(r.oms.order(h).details, too_old)).error().code,
            ErrorCode::kApprovalStale);
  EXPECT_EQ(r.oms.order(h).status, kRiskRejected);
  ASSERT_EQ(r.sink.events.size(), 2U);
  EXPECT_EQ(r.sink.events[1].to, kRiskRejected);
  EXPECT_EQ(r.sink.events[1].reason_code.view(), kApprovalStale);
  ASSERT_TRUE(r.sink.events[1].gate.has_value());
  EXPECT_EQ(r.sink.events[1].gate.value_or(risk::GateStamp{}).ts, 1'000 - kDefaultApprovalMaxAge - 1);
  EXPECT_EQ(r.router.stale_approvals(), 1U);
  EXPECT_EQ(r.router.pending(), 0U);

  // A fresh approval can't revive it: it's no longer NEW.
  EXPECT_EQ(r.submit(h).error().code, ErrorCode::kInvalidArgument);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(OrderRouter, AnApprovalFromTheFutureIsStaleToo) {
  Rig r;
  const OrderHandle h = r.fresh();
  const SimClock ahead(2'000);
  EXPECT_EQ(r.router.submit(h, testing::approve(r.oms.order(h).details, ahead)).error().code,
            ErrorCode::kApprovalStale);
  EXPECT_EQ(r.oms.order(h).status, kRiskRejected);
}

TEST(OrderRouter, AnApprovalExactlyAtTheLimitGoes) {
  Rig r;
  const OrderHandle h = r.fresh();
  const SimClock at_limit(1'000 - kDefaultApprovalMaxAge);
  EXPECT_TRUE(r.router.submit(h, testing::approve(r.oms.order(h).details, at_limit)).has_value());
  EXPECT_EQ(r.oms.order(h).status, kApproved);
}

TEST(OrderRouter, AStaleRejectionThatCantBeRecordedLeavesTheOrderNew) {
  Rig r;
  const OrderHandle h = r.fresh();
  r.sink.full = true;
  const SimClock too_old(1'000 - kDefaultApprovalMaxAge - 1);
  EXPECT_EQ(r.router.submit(h, testing::approve(r.oms.order(h).details, too_old)).error().code,
            ErrorCode::kCapacityExceeded);
  EXPECT_EQ(r.oms.order(h).status, kNew);
  EXPECT_EQ(r.router.stale_approvals(), 0U);
}

TEST(OrderRouter, TheApprovalAgeLimitIsConfigurable) {
  Rig r;
  OrderRouter tight{r.oms,
                    r.sink,
                    r.broker,
                    Venue::kPaper,
                    {.tag_limit = kTagLimit, .capacity = 8, .approval_max_age = 500},
                    testing::open_limits()};
  const OrderHandle h = r.fresh();
  const SimClock six_hundred_ns_ago(400);  // well inside the default, outside this router's 500 ns
  EXPECT_EQ(tight.submit(h, testing::approve(r.oms.order(h).details, six_hundred_ns_ago)).error().code,
            ErrorCode::kApprovalStale);
}

TEST(OrderRouter, RecordsApprovalToSendTime) {
  Rig r;
  const OrderHandle h = r.fresh();
  SimClock approved_at(1'000 - 30'000);                 // 30 µs before the OMS clock's 1'000
  approved_at.step_wall(Nanos{-10} * kNanosPerSecond);  // so the stamp's two clocks differ
  r.clock.step_wall(Nanos{-10} * kNanosPerSecond);      // and the OMS clock's wall time agrees: no pause
  ASSERT_TRUE(r.router.submit(h, testing::approve(r.oms.order(h).details, approved_at)));
  EXPECT_EQ(r.router.approval_to_send().count(), 0U);  // not sent yet
  r.clock.step_wall(kNanosPerSecond);                  // measured on the monotonic clock, not this one
  r.sink.durable_count = r.sink.events.size();
  ASSERT_EQ(r.router.poll(), 1U);
  const LatencyHistogram& m = r.router.approval_to_send();
  EXPECT_EQ(m.count(), 1U);
  EXPECT_EQ(m.sum(), 30'000);
  EXPECT_EQ(m.max(), 30'000);
  EXPECT_EQ(m.bucket(1), 1U);  // (10 µs, 50 µs]
}

TEST(ApprovalMaxAge, ParsesWholeMillisecondsInRange) {
  EXPECT_EQ(parse_approval_max_age_ms("").value_or(0), kDefaultApprovalMaxAge);
  EXPECT_EQ(parse_approval_max_age_ms("100").value_or(0), 100'000'000);
  EXPECT_EQ(parse_approval_max_age_ms("1").value_or(0), 1'000'000);
  EXPECT_EQ(parse_approval_max_age_ms("10000").value_or(0), 10'000'000'000);
  for (const std::string_view bad :
       {"0", "-5", "10001", "100ms", " 100", "1.5", "abc", "99999999999999999999"}) {
    EXPECT_FALSE(parse_approval_max_age_ms(bad).has_value()) << bad;
  }
}

TEST(OrderRouter, AMovedFromApprovalApprovesNothing) {
  Rig r;
  const OrderHandle h = r.fresh();
  risk::ApprovedOrder first = testing::approve(r.oms.order(h).details, r.clock);
  risk::ApprovedOrder taken = std::move(first);
  // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved): that's the test
  EXPECT_TRUE(first.spent());
  EXPECT_FALSE(taken.spent());
  // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved): that's the test
  EXPECT_EQ(first.order().qty, 0);  // blanked: nothing sendable left even for a sender that skips spent()
  // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved): that's the test
  EXPECT_TRUE(first.order().client_order_id.view().empty());
  // NOLINTNEXTLINE(bugprone-use-after-move,hicpp-invalid-access-moved): that's the test
  EXPECT_EQ(r.router.submit(h, std::move(first)).error().code, ErrorCode::kInvalidArgument);
  EXPECT_TRUE(r.router.submit(h, std::move(taken)).has_value());
}

// One id is one order (M2.1b review: intake must refuse an id reused with another client id).
TEST(OrderRouter, IntakeRefusesAnOrderIdAlreadyUsed) {
  Rig r;
  const OrderHandle h = r.fresh();
  OrderDetails reused = order_of(10, "another-client");
  reused.id = r.oms.order(h).details.id;
  EXPECT_EQ(r.oms.create(reused).error().code, ErrorCode::kOrderDup);
  EXPECT_EQ(r.oms.size(), 1U);
}

// ---- ADR-027: while the order log isn't durable, nothing that adds risk goes out ----

// An OPEN order: sent and acknowledged.
OrderHandle open_order(Rig& r, std::int32_t qty = 10) {
  const OrderHandle h = r.fresh(qty);
  EXPECT_TRUE(r.submit(h));
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_TRUE(r.oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  return h;
}

TEST(OutageRules, ANewOrderIsRefusedAndNothingIsRecorded) {
  Rig r;
  r.sink.is_healthy = false;
  EXPECT_EQ(r.oms.create(order_of(10)).error().code, ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(r.oms.size(), 0U);
  EXPECT_TRUE(r.sink.events.empty());
  EXPECT_EQ(r.sink.outage_refusals, std::vector{OutageRefusal::kNewOrder});
  EXPECT_EQ(r.oms.outage_refusals(), 1U);
  r.sink.is_healthy = true;
  EXPECT_TRUE(r.oms.create(order_of(10)).has_value());  // back: taken in again
}

TEST(OutageRules, TheSameRequestAgainStillReturnsTheExistingOrder) {
  Rig r;
  const OrderHandle h = r.fresh();
  r.sink.is_healthy = false;
  const auto again = r.oms.intake(order_of(10));  // a retry: nothing new is created
  ASSERT_TRUE(again.has_value());
  EXPECT_TRUE(again.value_or(Intake{}).existing);
  EXPECT_EQ(again.value_or(Intake{}).handle, h);
  EXPECT_TRUE(r.sink.outage_refusals.empty());
}

TEST(OutageRules, AModifyThatRaisesQtyIsRefused) {
  Rig r;
  const OrderHandle h = open_order(r, 10);
  r.sink.is_healthy = false;
  const auto before = r.sink.events.size();
  EXPECT_EQ(r.oms.apply(h, E::kModifyRequest, {.modified_qty = 11}).error().code,
            ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.order(h).details.qty, 10);
  EXPECT_EQ(r.sink.events.size(), before);
  EXPECT_EQ(r.sink.outage_refusals, std::vector{OutageRefusal::kModifyQtyUp});
}

// Until positions exist (M2.6) every price or trigger change counts as opening: fail closed.
TEST(OutageRules, APriceOrTriggerModifyIsRefused) {
  Rig r;
  const OrderHandle h = open_order(r, 10);
  r.sink.is_healthy = false;
  EXPECT_EQ(r.oms.apply(h, E::kModifyRequest, {.modified_price = Price::from_units(990'000)}).error().code,
            ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(r.oms.apply(h, E::kModifyRequest, {.modified_trigger = Price::from_units(990'000)}).error().code,
            ErrorCode::kOrderLogUnavailable);
  // A lower qty with a new price still changes the price: refused.
  EXPECT_EQ(
      r.oms.apply(h, E::kModifyRequest, {.modified_qty = 5, .modified_price = Price::from_units(990'000)})
          .error()
          .code,
      ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.sink.outage_refusals.size(), 3U);
}

TEST(OutageRules, AModifyThatOnlyLowersQtyGoes) {
  Rig r;
  const OrderHandle h = open_order(r, 10);
  r.sink.is_healthy = false;
  EXPECT_EQ(r.oms.apply(h, E::kModifyRequest, {.modified_qty = 4}), kModifyPending);
  EXPECT_TRUE(r.sink.outage_refusals.empty());
}

TEST(OutageRules, ACancelRequestGoes) {
  Rig r;
  const OrderHandle h = open_order(r);
  r.sink.is_healthy = false;
  EXPECT_EQ(r.oms.apply(h, E::kCancelRequest), kCancelPending);
}

TEST(OutageRules, CancelAllGoesAndAsksTheBroker) {
  Rig r;
  const OrderHandle h = open_order(r);
  r.sink.is_healthy = false;
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 1U);
  EXPECT_EQ(out.failed, 0U);
  EXPECT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);
}

// An unhealthy scope book (a table full, a count gone wrong) makes the gate count every order as opening and
// refuse it, naming the positions. Cancels never pass the gate, so they go on: getting out must stay
// possible.
TEST(OutageRules, WithAnUnhealthyScopeBookNewOrdersAreRefusedButCancelsStillGo) {
  Rig r;
  const OrderHandle first = open_order(r);
  const OrderHandle second = r.oms.create(order_of(5, "second-client")).value();
  ASSERT_TRUE(r.submit(second));
  r.sink.durable_count = r.sink.events.size();
  ASSERT_EQ(r.router.poll(), 1U);
  ASSERT_TRUE(r.oms.apply(second, E::kBrokerAck, {.broker_order_id = "B2"}));

  risk::InstrumentTable instruments{4};
  ASSERT_TRUE(instruments.put(1, {.lot_size = 1, .tick_size = Price::from_units(500)}));
  risk::ScopeBook book(instruments, 16);
  book.set_positions_loaded(true);
  ASSERT_FALSE(book.add_working({.account = Uuid{}}, 1, Side::kSell, -1));  // more taken off than was put on
  ASSERT_FALSE(book.healthy());
  risk::GateContext ctx;
  ctx.scopes = &book;
  const risk::RiskGate gate = risk::RiskGate::create(risk::scope_rules(), r.clock).value();
  const risk::GateDecision refused = gate.evaluate(ctx, order_of(1, "third-client"));
  ASSERT_TRUE(refused.rejection.has_value());
  EXPECT_FALSE(refused.approved.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): asserted above
  EXPECT_EQ(risk::reason_text(refused.rejection.value()), "R-DATA-MISSING:positions");

  EXPECT_TRUE(r.router.cancel(first));
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.failed, 0U);
  EXPECT_EQ(r.oms.order(first).status, kCancelPending);
  EXPECT_EQ(r.oms.order(second).status, kCancelPending);
  EXPECT_GE(r.broker.cancels.size(), 2U);  // a repeated cancel is allowed, so the first may be asked twice
  EXPECT_NE(std::ranges::find(r.broker.cancels, r.oms.order(second).details.id), r.broker.cancels.end());
}

TEST(OutageRules, TheBrokersCancelAndItsConfirmAreRecorded) {
  Rig r;
  const OrderHandle a = open_order(r);
  r.sink.is_healthy = false;
  ASSERT_EQ(r.oms.apply(a, E::kCancelRequest), kCancelPending);
  EXPECT_EQ(r.oms.apply(a, E::kCancelConfirm), kCancelled);  // a broker fact, outage or not
}

// ---- ADR-027: a queued order has an age limit, from its gate stamp ----

TEST(QueueAge, AnOrderPastTheLimitIsExpiredNotSent) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));  // stamped at 1'000
  r.clock.advance(kDefaultQueueMaxAge + 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kExpiredInQueue);
  EXPECT_EQ(r.router.expired_in_queue(), 1U);
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(QueueAge, AnOrderExactlyAtTheLimitIsSent) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.advance(kDefaultQueueMaxAge);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kSent);
  EXPECT_EQ(r.router.expired_in_queue(), 0U);
}

// D-26. The wall clock steps before the stamp too, so a stamp from the wrong clock can't go unnoticed.
TEST(QueueAge, AWallClockStepBackOrWithinTheGapLeavesAQueuedOrderAlone) {
  // (A forward step past the gap is a pause, which expires the queue: PauseCheck below. The step is taken
  // twice, so half the gap each time keeps the total at it.)
  for (const Nanos step : {Nanos{-10} * kNanosPerSecond, kPauseGap / 2}) {
    Rig r;
    EXPECT_EQ(r.router.poll(), 0U);  // the first poll only records the clocks
    const OrderHandle h = r.fresh();
    r.clock.step_wall(step);
    ASSERT_TRUE(r.submit(h));
    r.clock.step_wall(step);
    r.sink.durable_count = r.sink.events.size();
    EXPECT_EQ(r.router.poll(), 1U);
    EXPECT_EQ(r.oms.order(h).status, kSent);
    EXPECT_EQ(r.router.expired_in_queue(), 0U);
  }
}

// D-36. The router's first poll only records the clocks, so each test polls once before it steps one.
TEST(PauseCheck, AForwardStepOverTwoSecondsExpiresEveryQueuedOrder) {
  Rig r;
  EXPECT_EQ(r.router.poll(), 0U);
  std::vector<OrderHandle> handles;
  for (std::int32_t i = 0; i < 3; ++i) {
    handles.push_back(r.oms.create(order_of(10, "client-" + std::to_string(i))).value());
    ASSERT_TRUE(r.submit(handles.back()));
  }
  r.clock.step_wall(kPauseGap + 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  for (const OrderHandle h : handles) {
    EXPECT_EQ(r.oms.order(h).status, kExpired);
  }
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kExpiredAfterPause);
  EXPECT_EQ(r.router.expired_after_pause(), 3U);
  EXPECT_EQ(r.router.expired_in_queue(), 0U);
  // What is approved after the pause goes out as usual.
  const OrderHandle later = r.oms.create(order_of(10, "client-later")).value();
  ASSERT_TRUE(r.submit(later));
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(later).status, kSent);
}

// The stateless check needs no earlier look, so it holds when the first poll comes after the pause.
TEST(PauseCheck, AnOrderApprovedBeforeTheFirstPollIsStillExpired) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.step_wall(kPauseGap + 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kExpiredAfterPause);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(PauseCheck, AnApprovalThatPredatesAPauseIsRefusedAtSubmit) {
  Rig r;
  const OrderHandle h = r.fresh();
  auto approved = testing::approve(r.oms.order(h).details, r.clock);
  r.clock.step_wall(kPauseGap + 1);
  EXPECT_EQ(r.router.submit(h, std::move(approved)).error().code, ErrorCode::kApprovalStale);
  EXPECT_EQ(r.oms.order(h).status, kRiskRejected);
}

// The watch flags the queue when it sees the pause, so a step back before the order's turn can't undo it.
TEST(PauseCheck, AStepBackAfterThePauseDoesntSaveAnOrderTheWatchFlagged) {
  Rig r;
  EXPECT_EQ(r.router.poll(), 0U);
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.step_wall(3 * kNanosPerSecond);
  EXPECT_EQ(r.router.poll(),
            0U);  // the event isn't durable yet, so the order waits; the watch sees the pause
  r.clock.step_wall(-3 * kNanosPerSecond);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kExpiredAfterPause);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(PauseCheck, ABackwardStepOrOneAtTheGapLeavesTheQueueAlone) {
  for (const Nanos step : {Nanos{-10} * kNanosPerSecond, kPauseGap}) {
    Rig r;
    EXPECT_EQ(r.router.poll(), 0U);
    const OrderHandle h = r.fresh();
    ASSERT_TRUE(r.submit(h));
    r.clock.step_wall(step);
    r.sink.durable_count = r.sink.events.size();
    EXPECT_EQ(r.router.poll(), 1U);
    EXPECT_EQ(r.oms.order(h).status, kSent);
    EXPECT_EQ(r.router.expired_after_pause(), 0U);
  }
}

TEST(PauseCheck, AClockThatCountedASuspendIsLeftToTheQueueAgeLimit) {
  Rig r;
  EXPECT_EQ(r.router.poll(), 0U);
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.suspend(kDefaultQueueMaxAge + 1);  // both clocks moved: no gap
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.router.expired_after_pause(), 0U);
  EXPECT_EQ(r.router.expired_in_queue(), 1U);
}

TEST(PauseCheck, AnExpiryTheSinkCouldntTakeIsRetriedAndTheOrderIsNeverSent) {
  Rig r;
  EXPECT_EQ(r.router.poll(), 0U);
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.step_wall(kPauseGap + 1);
  r.sink.durable_count = r.sink.events.size();
  r.sink.full = true;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kApproved);  // the expiry couldn't be recorded yet
  EXPECT_TRUE(r.broker.tags.empty());
  r.sink.full = false;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_EQ(r.router.expired_after_pause(), 1U);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(QueueAge, AWallClockStepInEitherDirectionCantSaveAnOldOrder) {
  for (const Nanos step : {Nanos{-10} * kNanosPerSecond, Nanos{10} * kNanosPerSecond}) {
    Rig r;
    const OrderHandle h = r.fresh();
    r.clock.step_wall(step);
    ASSERT_TRUE(r.submit(h));
    r.clock.advance(kDefaultQueueMaxAge + 1);
    r.clock.step_wall(step);
    r.sink.durable_count = r.sink.events.size();
    EXPECT_EQ(r.router.poll(), 0U);
    EXPECT_TRUE(r.broker.tags.empty());
    EXPECT_EQ(r.oms.order(h).status, kExpired);
    // Over the age limit either way; a forward step is also a pause, which gets there first.
    EXPECT_EQ(r.router.expired_in_queue() + r.router.expired_after_pause(), 1U);
  }
}

// D-34: the host was suspended and the monotonic clock counted it. A clock that stops during suspend would
// look like the wall-clock steps above, which change nothing, and let these orders go.
TEST(QueueAge, ASuspendLongerThanTheQueueLimitExpiresEveryQueuedOrder) {
  Rig r;
  std::vector<OrderHandle> handles;
  for (std::int32_t i = 0; i < 3; ++i) {
    handles.push_back(r.oms.create(order_of(10, "client-" + std::to_string(i))).value());
    ASSERT_TRUE(r.submit(handles.back()));
  }
  r.clock.suspend(kDefaultQueueMaxAge + 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  for (const OrderHandle h : handles) {
    EXPECT_EQ(r.oms.order(h).status, kExpired);
  }
  EXPECT_EQ(r.router.expired_in_queue(), 3U);
}

TEST(QueueAge, AShortSuspendLeavesTheQueueAlone) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.suspend(kDefaultQueueMaxAge - 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kSent);
}

TEST(OrderRouter, ASuspendMakesAnApprovalStale) {
  Rig r;
  const OrderHandle h = r.fresh();
  auto approved = testing::approve(r.oms.order(h).details, r.clock);
  r.clock.suspend(kDefaultApprovalMaxAge + 1);
  EXPECT_EQ(r.router.submit(h, std::move(approved)).error().code, ErrorCode::kApprovalStale);
}

TEST(OrderRouter, AWallClockStepBackOrAtTheGapDoesntMakeAnApprovalStale) {
  // (A forward step past the gap between the approval and the submit is a pause: PauseCheck below.)
  for (const Nanos step : {Nanos{-10} * kNanosPerSecond, kPauseGap}) {
    Rig r;
    const OrderHandle h = r.fresh();
    r.clock.step_wall(step);
    auto approved = testing::approve(r.oms.order(h).details, r.clock);
    r.clock.step_wall(step);
    EXPECT_TRUE(r.router.submit(h, std::move(approved)).has_value());
  }
}

TEST(OrderRouter, AWallClockStepInEitherDirectionCantFreshenAnApproval) {
  for (const Nanos step : {Nanos{-10} * kNanosPerSecond, Nanos{10} * kNanosPerSecond}) {
    Rig r;
    const OrderHandle h = r.fresh();
    r.clock.step_wall(step);
    auto approved = testing::approve(r.oms.order(h).details, r.clock);
    r.clock.advance(kDefaultApprovalMaxAge + 1);
    r.clock.step_wall(step);
    EXPECT_EQ(r.router.submit(h, std::move(approved)).error().code, ErrorCode::kApprovalStale);
    EXPECT_EQ(r.sink.events.back().approval_age, kDefaultApprovalMaxAge + 1);  // what the audit row records
  }
}

// The point of the limit: orders queued before an outage don't fire when it ends.
TEST(QueueAge, OrdersQueuedThroughAnOutageExpireWhenItEnds) {
  Rig r;
  const OrderHandle a = r.fresh();
  const OrderDetails second = order_of(5, "second-order");
  const OrderHandle b = r.oms.create(second).value();
  ASSERT_TRUE(r.submit(a));
  ASSERT_TRUE(r.submit(b));
  r.sink.is_healthy = false;
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(r.router.poll(), 0U);  // down: nothing goes
  r.clock.advance(6 * kNanosPerSecond);
  r.sink.is_healthy = true;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_TRUE(r.broker.tags.empty());
  EXPECT_EQ(r.oms.order(a).status, kExpired);
  EXPECT_EQ(r.oms.order(b).status, kExpired);
}

TEST(QueueAge, AnExpiryThatCantBeRecordedHoldsTheQueueAndNeverSends) {
  Rig r;
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(r.submit(h));
  r.clock.advance(kDefaultQueueMaxAge + 1);
  r.sink.durable_count = r.sink.events.size();
  r.sink.full = true;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kApproved);
  EXPECT_EQ(r.router.pending(), 1U);
  r.sink.full = false;
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
  EXPECT_TRUE(r.broker.tags.empty());
}

TEST(QueueAge, TheLimitIsConfigurable) {
  Rig r;
  OrderRouter tight{r.oms,
                    r.sink,
                    r.broker,
                    Venue::kPaper,
                    {.tag_limit = kTagLimit, .capacity = 8, .queue_max_age = kNanosPerSecond},
                    testing::open_limits()};
  const OrderHandle h = r.fresh();
  ASSERT_TRUE(tight.submit(h, testing::approve(r.oms.order(h).details, r.clock)));
  r.clock.advance(kNanosPerSecond + 1);
  r.sink.durable_count = r.sink.events.size();
  EXPECT_EQ(tight.poll(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kExpired);
}

TEST(QueueMaxAge, ParsesWholeMillisecondsInRange) {
  EXPECT_EQ(parse_queue_max_age_ms("").value_or(0), kDefaultQueueMaxAge);
  EXPECT_EQ(parse_queue_max_age_ms("5000").value_or(0), 5 * kNanosPerSecond);
  EXPECT_EQ(parse_queue_max_age_ms("60000").value_or(0), 60 * kNanosPerSecond);
  for (const std::string_view bad : {"0", "60001", "-1", "5s", "1e3"}) {
    EXPECT_FALSE(parse_queue_max_age_ms(bad).has_value()) << bad;
  }
}

}  // namespace
}  // namespace vyuha::oms

namespace vyuha::oms {
namespace {

// ---- The send budget (D-20) ----

// A router with room for a burst, on a cap of 8.
struct PacedRig {
  SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  testing::FixedSendLimits limits{8};
  Oms oms{sink, clock, 256};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 256}, limits};

  OrderHandle add(int n, std::uint8_t account = 7) {
    OrderDetails d = order_of(10, "client-" + std::to_string(n));
    d.account_id.bytes.fill(account);
    return oms.create(d).value();
  }
  void queue(OrderHandle h) { ASSERT_TRUE(router.submit(h, testing::approve(oms.order(h).details, clock))); }
  void mark_durable() { sink.durable_count = sink.events.size(); }
  // An order the broker holds.
  OrderHandle open_order(int n) {
    const OrderHandle h = add(n);
    queue(h);
    mark_durable();
    EXPECT_EQ(router.poll(), 1U);
    EXPECT_TRUE(oms.apply(h, OrderEvent::kBrokerAck).has_value());
    return h;
  }
};

TEST(SendBudget, NoMoreThanTheCapLeaveInASecond) {
  PacedRig r;
  for (int i = 0; i < 20; ++i) {
    r.queue(r.add(i));
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 8U);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.router.pending(), 12U);
  r.clock.advance(kNanosPerSecond - 1);
  EXPECT_EQ(r.router.poll(), 0U);  // a token comes back one full second after it was used
  r.clock.advance(1);
  EXPECT_EQ(r.router.poll(), 8U);
}

TEST(SendBudget, OneAccountsBacklogDoesNotHoldUpAnother) {
  PacedRig r;
  for (int i = 0; i < 12; ++i) {
    r.queue(r.add(i, 7));
  }
  r.queue(r.add(100, 9));
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 9U);  // 8 of the first account's, and the other account's one
}

TEST(SendBudget, AHeldOrderStillExpiresAtTheQueueLimit) {
  PacedRig r;
  std::vector<OrderHandle> all;
  for (int i = 0; i < 9; ++i) {
    all.push_back(r.add(i));
    r.queue(all.back());
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 8U);
  r.clock.advance(kDefaultQueueMaxAge + 1);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.oms.order(all.back()).status, OrderStatus::kExpired);
  EXPECT_EQ(r.router.expired_in_queue(), 1U);
}

TEST(SendBudget, ANewOrderWithNoCapIsHeldAndNeverSent) {
  const SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  const testing::FixedSendLimits none{0};
  Oms oms{sink, clock, 8};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, none};
  const OrderHandle h = oms.create(order_of(10)).value();
  ASSERT_TRUE(router.submit(h, testing::approve(oms.order(h).details, clock)));
  sink.durable_count = sink.events.size();
  EXPECT_EQ(router.poll(), 0U);
  EXPECT_TRUE(broker.tags.empty());
}

TEST(SendBudget, ACancelGoesAheadOfNewOrdersAndUsesAToken) {
  PacedRig r;
  const OrderHandle live = r.open_order(0);  // 1 token used
  r.clock.advance(kNanosPerSecond);
  for (int i = 1; i <= 8; ++i) {
    r.queue(r.add(i));  // these would take all 8 tokens
  }
  r.mark_durable();
  EXPECT_TRUE(r.router.cancel(live));
  ASSERT_EQ(r.broker.cancels.size(), 1U);  // first, though the new orders were queued before it
  EXPECT_EQ(r.router.poll(), 7U);          // the cancel used one of the 8
  EXPECT_EQ(r.router.pending(), 1U);
}

TEST(SendBudget, AKillBurstIsPacedAndEveryOrderIsCancelled) {
  PacedRig r;
  for (int i = 0; i < 20; ++i) {
    r.clock.advance(kNanosPerSecond);
    (void)r.open_order(i);
  }
  r.clock.advance(kNanosPerSecond);
  const auto first = r.router.cancel_all();
  EXPECT_EQ(first.asked, 8U);
  EXPECT_EQ(first.queued, 12U);
  EXPECT_EQ(r.broker.cancels.size(), 8U);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 8U);  // the second has no tokens left
  r.clock.advance(kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 16U);
  r.clock.advance(kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 20U);
  EXPECT_EQ(r.router.cancels_queued(), 0U);
  // Each order was asked once.
  std::vector<Uuid> ids = r.broker.cancels;
  std::ranges::sort(ids);
  EXPECT_EQ(std::ranges::unique(ids).begin(), ids.end());
}

TEST(SendBudget, ACancelTheAdapterRefusedUsesNoTokenAndIsRetried) {
  PacedRig r;
  const OrderHandle live = r.open_order(0);
  r.clock.advance(kNanosPerSecond);
  r.broker.busy = true;
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.failed, 1U);
  EXPECT_EQ(r.router.cancels_queued(), 1U);
  r.broker.busy = false;
  r.router.poll();
  ASSERT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.broker.cancels[0], r.oms.order(live).details.id);
  EXPECT_EQ(r.router.cancels_queued(), 0U);
}

TEST(SendBudget, ACancelStillGoesForAnAccountWithNoCapOnFile) {
  const SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  const testing::FixedSendLimits limits{8};
  Oms oms{sink, clock, 8};
  OrderRouter opening{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, limits};
  const OrderHandle h = oms.create(order_of(10)).value();
  ASSERT_TRUE(opening.submit(h, testing::approve(oms.order(h).details, clock)));
  sink.durable_count = sink.events.size();
  ASSERT_EQ(opening.poll(), 1U);
  ASSERT_TRUE(oms.apply(h, OrderEvent::kBrokerAck).has_value());

  const testing::FixedSendLimits none{0};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, none};
  EXPECT_EQ(router.cancel_all().asked, 1U);
  EXPECT_EQ(broker.cancels.size(), 1U);
}

TEST(SendBudget, ACancelForAnOrderTheBrokerCantHoldIsRefused) {
  PacedRig r;
  EXPECT_FALSE(r.router.cancel(r.add(0)));  // NEW: never approved
  EXPECT_FALSE(r.router.cancel(99));        // no such order
}

// An instrument not in the master could be on either exchange: instrument 99 here.
class VenueLimits final : public ISendLimits {
 public:
  [[nodiscard]] std::uint8_t ops_cap(const Uuid& /*account*/) const noexcept override { return 8; }
  [[nodiscard]] std::uint8_t ops_venue(std::int64_t instrument_id) const noexcept override {
    return instrument_id == 99 ? kOpsVenueUnknown : 0;
  }
};

TEST(SendBudget, ACancelForAnUnknownInstrumentUsesEveryExchangesBudget) {
  const SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  const VenueLimits limits;
  Oms oms{sink, clock, 32};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 32}, limits};
  for (int i = 0; i < 16; ++i) {
    OrderDetails d = order_of(10, "client-" + std::to_string(i));
    d.instrument_id = i < 8 ? 1 : 99;
    RecoveredOrder restored{.details = d};
    restored.status = kOpen;
    restored.seq = 3;
    ASSERT_TRUE(oms.restore(restored).has_value());
  }
  const auto out = router.cancel_all();
  EXPECT_EQ(out.asked, 8U);  // not 16: those 8 could all be on the one exchange
  EXPECT_EQ(out.queued, 8U);
}

TEST(SendBudget, AccountsBeyondTheTableShareABudget) {
  PacedRig r;
  for (int i = 0; i < 140; ++i) {
    r.queue(r.add(i, static_cast<std::uint8_t>(i)));
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 135U);  // 127 accounts with their own bucket, then 8 from the shared last one
}

TEST(SendBudget, RepeatedCancelAllReachesEveryOrderWhenTheBrokerIsSilent) {
  PacedRig r;
  for (int i = 0; i < 20; ++i) {
    r.clock.advance(kNanosPerSecond);
    (void)r.open_order(i);
  }
  for (int second = 0; second < 3; ++second) {
    r.clock.advance(kNanosPerSecond);
    (void)r.router.cancel_all();
  }
  std::vector<Uuid> ids = r.broker.cancels;
  std::ranges::sort(ids);
  const auto [end, last] = std::ranges::unique(ids);
  ids.erase(end, last);
  EXPECT_EQ(ids.size(), 20U);
}

TEST(SendBudget, CancellingAnOrderStillWaitingForATokenMeansItNeverGoes) {
  PacedRig r;
  std::vector<OrderHandle> all;
  for (int i = 0; i < 9; ++i) {
    all.push_back(r.add(i));
    r.queue(all.back());
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 8U);
  EXPECT_TRUE(r.router.cancel(all.back()));
  EXPECT_EQ(r.oms.order(all.back()).status, OrderStatus::kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kCancelledInQueue);
  r.clock.advance(kNanosPerSecond);
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_EQ(r.broker.tags.size(), 8U);
  EXPECT_EQ(r.router.pending(), 0U);
}

TEST(SendBudget, CancelAllEndsTheOrdersItDrops) {
  PacedRig r;
  const OrderHandle h = r.add(0);
  r.queue(h);
  (void)r.router.cancel_all();
  EXPECT_EQ(r.oms.order(h).status, OrderStatus::kExpired);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kCancelledInQueue);
}

TEST(SendBudget, AWallClockStepBackDoesNotHoldCancelsUp) {
  PacedRig r;
  for (int i = 0; i < 12; ++i) {
    r.clock.advance(kNanosPerSecond);
    (void)r.open_order(i);
  }
  r.clock.advance(kNanosPerSecond);
  EXPECT_EQ(r.router.cancel_all().asked, 8U);
  r.clock.set(1'000);  // an hour's step back: the budget doesn't read this clock
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 8U);  // the cap still holds
  r.clock.advance(kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 12U);  // and it doesn't wait for the clock to catch up
}

TEST(SendBudget, ATenSecondForwardClockStepReleasesNoExtraCancels) {
  PacedRig r;
  for (int i = 0; i < 12; ++i) {
    r.clock.advance(kNanosPerSecond);
    (void)r.open_order(i);
  }
  r.clock.advance(kNanosPerSecond);
  EXPECT_EQ(r.router.cancel_all().asked, 8U);
  r.clock.step_wall(10 * kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 8U);  // no time has really passed
  r.clock.advance(kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 12U);
}

TEST(SendBudget, AForwardClockStepReleasesNoExtraNewOrders) {
  PacedRig r;
  for (int i = 0; i < 12; ++i) {
    r.queue(r.add(i));
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 8U);
  r.clock.step_wall(kNanosPerSecond);  // inside the queue age limit, so only a token could hold these back
  EXPECT_EQ(r.router.poll(), 0U);
  r.clock.advance(kNanosPerSecond);
  EXPECT_EQ(r.router.poll(), 4U);
}

TEST(SendBudget, ACancelSeesARefusalStillInTheSink) {
  PacedRig r;
  const OrderHandle h = r.add(0);
  r.queue(h);
  r.sink.refused.push_back(r.oms.order(h).details.id);
  EXPECT_FALSE(r.router.cancel(h));
  EXPECT_EQ(r.oms.order(h).status, OrderStatus::kRiskRejected);
}

TEST(SendBudget, CancelAllSeesARefusalStillInTheSink) {
  PacedRig r;
  const OrderHandle h = r.add(0);
  r.queue(h);
  r.sink.refused.push_back(r.oms.order(h).details.id);
  (void)r.router.cancel_all();
  EXPECT_EQ(r.oms.order(h).status, OrderStatus::kRiskRejected);
}

// The wall clock has stepped before these send, so a token stamped from it would look like the future.
TEST(SendBudget, ASendIsStampedOnTheMonotonicClock) {
  PacedRig r;
  r.clock.step_wall(10 * kNanosPerSecond);
  for (int i = 0; i < 9; ++i) {
    r.queue(r.add(i));
  }
  r.mark_durable();
  EXPECT_EQ(r.router.poll(), 8U);
  r.clock.advance(kNanosPerSecond);
  EXPECT_EQ(r.router.poll(), 1U);
}

TEST(SendBudget, ACancelIsStampedOnTheMonotonicClock) {
  PacedRig r;
  for (int i = 0; i < 12; ++i) {
    r.clock.advance(kNanosPerSecond);
    (void)r.open_order(i);
  }
  r.clock.advance(kNanosPerSecond);
  r.clock.step_wall(10 * kNanosPerSecond);
  EXPECT_EQ(r.router.cancel_all().asked, 8U);
  r.clock.advance(kNanosPerSecond);
  r.router.poll();
  EXPECT_EQ(r.broker.cancels.size(), 12U);
}

TEST(SendBudget, ACancelOnAFullSinkStillDropsTheOrder) {
  PacedRig r;
  const OrderHandle h = r.add(0);
  r.queue(h);
  r.mark_durable();
  r.sink.full = true;
  EXPECT_TRUE(r.router.cancel(h));
  EXPECT_EQ(r.oms.order(h).status, OrderStatus::kApproved);  // the expiry couldn't be recorded
  EXPECT_EQ(r.router.poll(), 0U);
  EXPECT_FALSE(r.router.cancel(h));  // it never reached the broker, so there's nothing to ask
  EXPECT_TRUE(r.broker.cancels.empty());
}

// The clock moves between reads, as a real one does. A frozen clock hides a stamp that looks like the future.
class AdvancingClock final : public IClock {
 public:
  [[nodiscard]] Nanos now() const noexcept override { return now_.fetch_add(1, std::memory_order_relaxed); }
  [[nodiscard]] Nanos monotonic() const noexcept override { return now(); }

 private:
  mutable std::atomic<Nanos> now_{1'000};
};

TEST(SendBudget, ACancelBurstIsPacedOnAClockThatMovesBetweenReads) {
  const AdvancingClock clock;
  LaggingSink sink;
  FakeBroker broker;
  const testing::FixedSendLimits limits{8};
  Oms oms{sink, clock, 64};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, limits};
  for (int i = 0; i < 40; ++i) {
    RecoveredOrder restored{.details = order_of(10, "client-" + std::to_string(i))};
    restored.status = kOpen;
    restored.seq = 3;
    ASSERT_TRUE(oms.restore(restored).has_value());
  }
  const auto out = router.cancel_all();
  EXPECT_EQ(out.asked, 8U);
  EXPECT_EQ(out.queued, 32U);
  router.poll();
  EXPECT_EQ(broker.cancels.size(), 8U);
}

TEST(SendBudget, CancellingAnOrderStorageRefusedRecordsNothingIllegal) {
  PacedRig r;
  const OrderHandle h = r.add(0);
  r.queue(h);
  r.oms.refuse(r.oms.order(h).details.id);
  ASSERT_EQ(r.oms.order(h).status, OrderStatus::kRiskRejected);
  EXPECT_FALSE(r.router.cancel(h));  // nothing was left to cancel
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
  EXPECT_EQ(r.oms.order(h).status, OrderStatus::kRiskRejected);
}

TEST(SendBudget, ATokenIsStampedWhenTheOrderLeavesNotWhenThePollBegan) {
  class SlowBroker final : public IOrderSender {
   public:
    explicit SlowBroker(SimClock& clock) noexcept : clock_(&clock) {}
    [[nodiscard]] bool send(const risk::ApprovedOrder& /*order*/,
                            std::string_view /*tag*/) noexcept override {
      clock_->advance(kNanosPerSecond / 2);
      return true;
    }
    [[nodiscard]] bool cancel(const Order& /*order*/) noexcept override { return true; }
    [[nodiscard]] bool modify(const risk::ApprovedModify& /*approved*/) noexcept override { return false; }

   private:
    SimClock* clock_;
  };
  SimClock clock{1'000};
  LaggingSink sink;
  SlowBroker broker(clock);
  const testing::FixedSendLimits limits{1};
  Oms oms{sink, clock, 8};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, limits};
  const OrderHandle h = oms.create(order_of(10)).value();
  ASSERT_TRUE(router.submit(h, testing::approve(oms.order(h).details, clock)));
  const OrderHandle second = oms.create(order_of(10, "client-2")).value();
  ASSERT_TRUE(router.submit(second, testing::approve(oms.order(second).details, clock)));
  sink.durable_count = sink.events.size();
  EXPECT_EQ(router.poll(), 1U);  // it left at +0.5 s, so its token is back at +1.5 s
  clock.advance(kNanosPerSecond - 1);
  EXPECT_EQ(router.poll(), 0U);
  clock.advance(1);
  EXPECT_EQ(router.poll(), 1U);
}

TEST(OpsWindow, HoldsTheCapInEveryRollingSecond) {
  OpsWindow w;
  Nanos now = 1'000;
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(w.has_token(now, 8));
    w.take(now);
    now += kNanosPerSecond / 10;  // 8 orders in the first 0.7 s
  }
  EXPECT_FALSE(w.has_token(now, 8));
  EXPECT_FALSE(w.has_token(1'000 + kNanosPerSecond - 1, 8));
  EXPECT_TRUE(w.has_token(1'000 + kNanosPerSecond, 8));
}

TEST(OpsWindow, RefusesAZeroOrOverLimitCapAndAClockThatSteppedBack) {
  OpsWindow w;
  EXPECT_FALSE(w.has_token(1, 0));
  EXPECT_FALSE(w.has_token(1, kMaxOpsCap + 1));
  w.take(5'000);
  EXPECT_FALSE(w.has_token(4'000, 1));
}

TEST(OpsWindow, ALowerCapAppliesToOrdersAlreadyInTheWindow) {
  OpsWindow w;
  for (int i = 0; i < 5; ++i) {
    w.take(1'000);
  }
  EXPECT_TRUE(w.has_token(1'000, 6));
  EXPECT_FALSE(w.has_token(1'000, 5));
  EXPECT_FALSE(w.has_token(1'000, 2));
}

// ---- OrderRouter::modify (M2.5c1, D-59) ----

using risk::ModifyRequest;

struct ModRig : Rig {
  // An acked order: OPEN, with everything up to there durable.
  OrderHandle open_order(std::int32_t qty = 10, std::string_view client = kClient) {
    const OrderHandle h = oms.create(order_of(qty, client)).value();
    EXPECT_TRUE(router.submit(h, testing::approve(oms.order(h).details, clock)));
    sink.durable_count = sink.events.size();
    EXPECT_EQ(router.poll(), 1U);
    EXPECT_TRUE(oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
    sink.durable_count = sink.events.size();
    return h;
  }
  OrderHandle sent_order(std::int32_t qty = 10) {
    const OrderHandle h = fresh(qty);
    EXPECT_TRUE(submit(h));
    sink.durable_count = sink.events.size();
    EXPECT_EQ(router.poll(), 1U);
    sink.durable_count = sink.events.size();
    return h;
  }
  [[nodiscard]] risk::ApprovedModify approval(OrderHandle h, const ModifyRequest& request) const {
    return testing::approve_modify(oms.order(h), request, clock);
  }
  std::expected<void, Error> modify(OrderHandle h, const ModifyRequest& request) {
    return router.modify(h, approval(h, request));
  }
  void settle() { sink.durable_count = sink.events.size(); }
};

constexpr ModifyRequest kRepriced{.price = Price::from_units(1'010'000)};
constexpr ModifyRequest kCut{.qty = 6};
constexpr ModifyRequest kRaise{.qty = 20};

TEST(ModifyRouter, TheRequestIsRecordedBeforeSendingAndSentOnlyOnceDurable) {
  ModRig r;
  const OrderHandle h = r.open_order();
  const std::size_t before = r.sink.events.size();
  ASSERT_TRUE(r.modify(h, kRepriced));
  ASSERT_EQ(r.sink.events.size(), before + 1);  // MODIFY_REQUEST, with the gate's stamp
  const OrderEventRecord& e = r.sink.events.back();
  EXPECT_EQ(e.to, kModifyPending);
  EXPECT_EQ(e.modify.price, kRepriced.price);
  EXPECT_TRUE(e.gate.has_value());
  EXPECT_EQ(r.oms.order(h).status, kModifyPending);

  EXPECT_EQ(r.router.poll(), 0U);  // not durable yet
  EXPECT_TRUE(r.broker.modifies.empty());
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.broker.modifies[0], kRepriced);
  EXPECT_EQ(r.router.modifies_sent(), 1U);
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);  // and only once

  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.order(h).details.price, kRepriced.price);
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, OneModifyOutPerOrderAndTheNextWaitsForTheAnswer) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto first = r.approval(h, kRepriced);
  auto second = r.approval(h, ModifyRequest{.price = Price::from_units(1'020'000)});
  ASSERT_TRUE(r.router.modify(h, std::move(first)));
  const auto refused = r.router.modify(h, std::move(second));
  ASSERT_FALSE(refused.has_value());
  EXPECT_EQ(refused.error().code, ErrorCode::kInvalidArgument);
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  // A fresh approval can't be made for it either: the gate refuses a modify while one is out.
  const risk::RiskGate gate = risk::RiskGate::create({}, r.clock).value();
  risk::GateContext ctx;
  EXPECT_FALSE(gate.evaluate_modify(ctx, r.oms.order(h), kRepriced).approved.has_value());
}

TEST(ModifyRouter, ASecondModifyAfterTheAnswerIsAccepted) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_TRUE(r.oms.apply(h, E::kModifyReject, {.reason_code = "X"}));
  EXPECT_EQ(r.oms.order(h).details.price, Price::from_units(1'000'000));  // the reject changed nothing
  r.router.poll();
  ASSERT_TRUE(r.modify(h, kCut));
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 2U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AModifyOfASentOrderIsHeldUntilTheAckThenRecordedThenSent) {
  ModRig r;
  const OrderHandle h = r.sent_order();
  ASSERT_EQ(r.oms.order(h).status, kSent);
  const std::size_t before = r.sink.events.size();
  ASSERT_TRUE(r.modify(h, kRepriced));
  EXPECT_EQ(r.sink.events.size(), before);  // nothing recorded: SENT has no modify transition
  EXPECT_EQ(r.router.modifies_queued(), 1U);
  r.router.poll();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.sink.events.size(), before);

  ASSERT_TRUE(r.oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  r.settle();
  r.router.poll();  // records it
  EXPECT_EQ(r.oms.order(h).status, kModifyPending);
  EXPECT_TRUE(r.broker.modifies.empty());  // and waits for it to be durable
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AHeldModifyIsDroppedIfTheOrderEndsBeforeTheAck) {
  ModRig r;
  const OrderHandle h = r.sent_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  ASSERT_TRUE(r.oms.apply(h, E::kBrokerReject, {.reason_code = "RMS"}));
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.router.modifies_dropped(), 1U);
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AHeldModifyThatWaitsPastTheQueueAgeIsDroppedNotSent) {
  ModRig r;
  const OrderHandle h = r.sent_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.clock.advance(kDefaultQueueMaxAge + 1);
  ASSERT_TRUE(r.oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  r.settle();
  r.router.poll();
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.router.modifies_dropped(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
}

TEST(ModifyRouter, ARecordedModifyThatWaitsPastTheQueueAgeIsRejectedInTheLogAndNeverSent) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.clock.advance(kDefaultQueueMaxAge + 1);  // never durable
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kModifyExpiredInQueue);
  EXPECT_EQ(r.oms.order(h).details.price, Price::from_units(1'000'000));
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AnOutageRefusesAQtyRaiseAndAPriceChangeButTakesACut) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto raise = r.approval(h, kRaise);
  auto price = r.approval(h, kRepriced);
  auto cut = r.approval(h, kCut);
  r.sink.is_healthy = false;
  const auto up = r.router.modify(h, std::move(raise));
  ASSERT_FALSE(up.has_value());
  EXPECT_EQ(up.error().code, ErrorCode::kOrderLogUnavailable);
  const auto moved = r.router.modify(h, std::move(price));
  ASSERT_FALSE(moved.has_value());
  EXPECT_EQ(moved.error().code, ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(r.sink.outage_refusals.size(), 2U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.router.modifies_queued(), 0U);

  ASSERT_TRUE(r.router.modify(h, std::move(cut)));  // a cut only reduces: it goes in, and waits
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());  // persist before send: nothing goes while the log is down
  r.sink.is_healthy = true;
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.broker.modifies[0], kCut);
}

TEST(ModifyRouter, ARequestTheSinkCouldNotTakeIsNeverSent) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.sink.full = true;
  const auto result = r.router.modify(h, std::move(approval));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::kCapacityExceeded);
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  r.sink.full = false;
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
}

TEST(ModifyRouter, AHeldModifyWhoseRecordCantBeWrittenIsNotSentUntilItIs) {
  ModRig r;
  const OrderHandle h = r.sent_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  ASSERT_TRUE(r.oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  r.settle();
  r.sink.full = true;
  for (int i = 0; i < 3; ++i) {
    r.router.poll();
  }
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.router.modifies_queued(), 1U);
  r.sink.full = false;
  r.router.poll();  // recorded
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
}

TEST(ModifyRouter, AHeldModifyTheLogRefusesOnceItsOrderIsAckedIsDropped) {
  ModRig r;
  const OrderHandle h = r.sent_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  ASSERT_TRUE(r.oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  r.settle();
  r.sink.is_healthy = false;  // ADR-027: no price change while the log isn't durable
  const std::size_t before = r.sink.events.size();
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.router.modifies_dropped(), 1U);
  EXPECT_EQ(r.router.changed_modify_approvals(), 0U);
  EXPECT_EQ(r.sink.events.size(), before);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  r.sink.is_healthy = true;
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
}

TEST(ModifyRouter, ARefusedOrUnhealthyLogNeverLetsAModifyOut) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kCut));
  r.sink.is_healthy = false;
  r.settle();
  for (int i = 0; i < 3; ++i) {
    r.router.poll();
  }
  EXPECT_TRUE(r.broker.modifies.empty());
}

TEST(ModifyRouter, NothingIsAcceptedForAnOrderThatHasEndedOrIsEnding) {
  ModRig r;
  const OrderHandle live = r.open_order();
  auto approval = r.approval(live, kRepriced);
  auto approval2 = r.approval(live, kRepriced);
  ASSERT_TRUE(r.router.cancel(live));
  EXPECT_EQ(r.oms.order(live).status, kCancelPending);
  EXPECT_EQ(r.router.modify(live, std::move(approval)).error().code, ErrorCode::kInvalidArgument);
  ASSERT_TRUE(r.oms.apply(live, E::kCancelConfirm));
  EXPECT_EQ(r.router.modify(live, std::move(approval2)).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelWaitingForATokenBlocksAModify) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.broker.busy = true;  // the cancel stays queued in the router
  ASSERT_TRUE(r.router.cancel(h));
  EXPECT_EQ(r.router.cancels_queued(), 1U);
  EXPECT_EQ(r.router.modify(h, std::move(approval)).error().code, ErrorCode::kInvalidArgument);
}

TEST(ModifyRouter, ACancelBeforeTheModifyIsSentWithdrawsItAndGoesAhead) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRaise));
  ASSERT_EQ(r.oms.order(h).status, kModifyPending);
  EXPECT_EQ(r.oms.order(h).details.qty, 20);  // the higher, while the modify is out
  ASSERT_TRUE(r.router.cancel(h));
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);
  EXPECT_EQ(r.oms.order(h).details.qty, 10);  // back to what it was
  EXPECT_FALSE(r.oms.order(h).modify_out);
  ASSERT_EQ(r.broker.cancels.size(), 1U);
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());  // never sent
  EXPECT_EQ(r.router.modifies_dropped(), 1U);
  // The log shows the withdrawal, then the cancel request.
  const auto& ev = r.sink.events;
  ASSERT_GE(ev.size(), 3U);
  EXPECT_EQ(ev[ev.size() - 2].reason_code.view(), kModifyWithdrawn);
  EXPECT_EQ(ev[ev.size() - 2].to, kOpen);
  EXPECT_EQ(ev.back().to, kCancelPending);
  ASSERT_TRUE(r.oms.apply(h, E::kCancelConfirm));
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelAllWithdrawsEveryUnsentModify) {
  ModRig r;
  const OrderHandle a = r.open_order(10, "client-a");
  const OrderHandle b = r.sent_order();
  ASSERT_TRUE(r.modify(a, kRepriced));
  ASSERT_TRUE(r.modify(b, kRepriced));  // held, not recorded
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 2U);
  EXPECT_EQ(r.router.modifies_dropped(), 2U);
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelAfterTheModifyIsSentIsRecordedAsARequestAndTheModifyStaysOut) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  ASSERT_TRUE(r.router.cancel(h));
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);  // ADR-029: recorded from MODIFY_PENDING
  EXPECT_EQ(r.sink.events.back().from, kModifyPending);
  EXPECT_EQ(r.sink.events.back().to, kCancelPending);
  EXPECT_TRUE(r.oms.order(h).modify_out);
  ASSERT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.router.modifies_dropped(), 0U);  // not withdrawn: the broker has it
  // The broker applied the modify, then the cancel.
  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));
  EXPECT_EQ(r.oms.order(h).status, kCancelPending);
  EXPECT_EQ(r.oms.order(h).details.price, kRepriced.price);
  ASSERT_TRUE(r.oms.apply(h, E::kCancelConfirm));
  EXPECT_EQ(r.oms.order(h).status, kCancelled);
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter,
     ACancelRefusedWhileTheModifyIsUnansweredGoesBackToModifyPendingAndTheOrderIsModifiableAfter) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_TRUE(r.router.cancel(h));
  ASSERT_TRUE(r.oms.apply(h, E::kCancelReject));
  EXPECT_EQ(r.oms.order(h).status, kModifyPending);
  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  r.router.poll();
  ASSERT_TRUE(r.modify(h, kCut));  // a refused cancel leaves no mark that blocks it
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelAllRecordsARequestForEveryOrderWithAModifyOut) {
  ModRig r;
  const OrderHandle sent_modify = r.open_order(10, "client-a");    // modify at the broker
  const OrderHandle queued_modify = r.open_order(10, "client-b");  // modify recorded, not sent
  const OrderHandle fresh = r.sent_order();
  ASSERT_TRUE(r.modify(sent_modify, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  ASSERT_TRUE(r.modify(queued_modify, kRepriced));  // not durable: not sent
  ASSERT_TRUE(r.modify(fresh, kCut));               // held for the ack
  const auto out = r.router.cancel_all();
  EXPECT_EQ(out.asked, 3U);
  EXPECT_EQ(r.oms.order(sent_modify).status, kCancelPending);  // the modify stays out
  EXPECT_TRUE(r.oms.order(sent_modify).modify_out);
  EXPECT_EQ(r.oms.order(queued_modify).status, kCancelPending);  // withdrawn first, never sent
  EXPECT_FALSE(r.oms.order(queued_modify).modify_out);
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.order(fresh).status, kSent);
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

// ---- a modify answered before it was sent (M2.5c-recon) ----

TEST(ModifyRouter, AModifyAnsweredBeforeItWasSentIsCountedApartAndNamedInTheLog) {
  log::init();
  for (const OrderEvent answer : {E::kModifyConfirm, E::kModifyReject}) {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kRepriced));
    ASSERT_TRUE(r.oms.apply(h, answer, {.reason_code = "X"}));
    r.settle();
    const std::size_t events = r.sink.events.size();
    ::testing::internal::CaptureStdout();  // both: which one the engine's logger uses isn't the point
    ::testing::internal::CaptureStderr();
    r.router.poll();
    log::engine()->flush_log();
    const std::string logged =
        ::testing::internal::GetCapturedStderr() + ::testing::internal::GetCapturedStdout();
    EXPECT_NE(logged.find("order=" + r.oms.order(h).details.id.to_string()), std::string::npos) << logged;
    EXPECT_EQ(r.router.modifies_answered_unsent(), 1U);
    EXPECT_EQ(r.router.modifies_dropped(), 1U);
    EXPECT_EQ(r.router.modifies_queued(), 0U);
    EXPECT_EQ(r.router.modifies_sent(), 0U);
    EXPECT_TRUE(r.broker.modifies.empty());
    EXPECT_EQ(r.sink.events.size(), events);
    r.router.poll();
    EXPECT_EQ(r.router.modifies_answered_unsent(), 1U);  // once
  }
}

// Dropped for another reason: only modifies_dropped() moves.
TEST(ModifyRouter, ACancelAnExpiryALateFillOrAnEndedOrderIsNotCountedAsAnswered) {
  const auto dropped_only = [](const ModRig& r, std::string_view why) {
    EXPECT_EQ(r.router.modifies_dropped(), 1U) << why;
    EXPECT_EQ(r.router.modifies_answered_unsent(), 0U) << why;
    EXPECT_EQ(r.router.modifies_queued(), 0U) << why;
    EXPECT_TRUE(r.broker.modifies.empty()) << why;
  };
  // Still unanswered when it is dropped.
  {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kRepriced));
    ASSERT_TRUE(r.router.cancel(h));
    r.settle();
    r.router.poll();
    dropped_only(r, "cancel");
  }
  {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kRepriced));
    r.clock.advance(kDefaultQueueMaxAge + 1);
    r.router.poll();
    dropped_only(r, "queue age");
  }
  {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kRaise));
    ASSERT_TRUE(r.oms.apply(h, E::kFill, {.fill_qty = 10, .fill_price = kOurPrice}));
    r.router.poll();
    dropped_only(r, "late fill");
  }
  // Answered too, but the order is ending or has ended, and that is why nothing is sent.
  const auto answered_then = [&](std::string_view why, auto&& ends) {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kRepriced));
    ASSERT_TRUE(r.oms.apply(h, E::kModifyReject, {.reason_code = "X"}));
    ends(r, h);
    ASSERT_FALSE(r.oms.order(h).modify_out);
    r.settle();
    r.router.poll();
    dropped_only(r, why);
  };
  answered_then("answered, then a cancel", [](ModRig& r, OrderHandle h) { ASSERT_TRUE(r.router.cancel(h)); });
  answered_then("answered, then a cancel request recorded elsewhere",
                [](ModRig& r, OrderHandle h) { ASSERT_TRUE(r.oms.apply(h, E::kCancelRequest)); });
  answered_then("answered, then a cancel asked and not recorded",
                [](ModRig& r, OrderHandle h) { r.oms.note_cancel_asked(h); });
  answered_then("answered, then the broker's cancel",
                [](ModRig& r, OrderHandle h) { ASSERT_TRUE(r.oms.apply(h, E::kBrokerCancel)); });
  answered_then("answered, then filled", [](ModRig& r, OrderHandle h) {
    ASSERT_TRUE(r.oms.apply(h, E::kFill, {.fill_qty = 10, .fill_price = kOurPrice}));
  });
  // An answer that finds the order complete ends it.
  {
    ModRig r;
    const OrderHandle h = r.open_order();
    ASSERT_TRUE(r.modify(h, kCut));
    ASSERT_TRUE(r.oms.apply(h, E::kPartialFill, {.fill_qty = 6, .fill_price = kOurPrice}));
    ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));
    ASSERT_EQ(r.oms.order(h).status, kFilled);
    r.settle();
    r.router.poll();
    dropped_only(r, "an answer that completed the order");
  }
}

// A withdrawal the full sink couldn't record is still a cancel's or an expiry's, whatever answers it later.
TEST(ModifyRouter, AWithdrawalAwaitingTheSinkIsNotCountedAsAnsweredOnceItsAnswerComes) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.clock.advance(kDefaultQueueMaxAge + 1);
  r.sink.full = true;
  r.router.poll();
  ASSERT_EQ(r.router.modifies_queued(), 1U);
  r.sink.full = false;
  ASSERT_TRUE(r.oms.apply(h, E::kModifyReject, {.reason_code = "X"}));
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.router.modifies_dropped(), 1U);
  EXPECT_EQ(r.router.modifies_answered_unsent(), 0U);
}

// The queue stops at a modify it can't send yet (a busy adapter, a log that isn't durable). One behind it
// that the OMS already has an answer for is dropped all the same, so its order can be cut again meanwhile;
// one still unanswered waits its turn, and nothing goes out early.
TEST(ModifyRouter, AnAnsweredModifyBehindABlockedOneIsDroppedAndItsOrderCanBeCutAgain) {
  for (const bool busy : {true, false}) {
    SCOPED_TRACE(busy ? "busy adapter" : "log not durable");
    ModRig r;
    const OrderHandle first = r.open_order(10, "client-a");
    const OrderHandle second = r.open_order(10, "client-b");
    const OrderHandle third = r.open_order(10, "client-c");
    ASSERT_TRUE(r.modify(first, kRepriced));
    ASSERT_TRUE(r.modify(second, kRepriced));
    ASSERT_TRUE(r.modify(third, kRepriced));
    r.broker.refuse_modify = busy;
    if (busy) {
      r.settle();
    }
    r.router.poll();
    ASSERT_EQ(r.router.modifies_queued(), 3U);
    ASSERT_TRUE(r.oms.apply(second, E::kModifyReject, {.reason_code = "X"}));
    r.router.poll();
    EXPECT_EQ(r.router.modifies_queued(), 2U);
    EXPECT_EQ(r.router.modifies_answered_unsent(), 1U);
    EXPECT_EQ(r.router.modifies_dropped(), 1U);
    EXPECT_TRUE(r.broker.modifies.empty());
    const auto again = r.modify(second, kCut);
    ASSERT_TRUE(again.has_value()) << again.error().detail;
    r.router.poll();
    EXPECT_EQ(r.router.modifies_queued(), 3U);
    EXPECT_TRUE(r.broker.modifies.empty());

    r.broker.refuse_modify = false;
    r.settle();
    r.router.poll();
    EXPECT_EQ(r.broker.modify_clients, (std::vector<std::string>{"client-a", "client-c", "client-b"}));
    ASSERT_EQ(r.broker.modifies.size(), 3U);
    EXPECT_EQ(r.broker.modifies.at(2), kCut);
    EXPECT_EQ(r.oms.illegal_transitions(), 0U);
  }
}

// Behind a blocked one, only those the OMS has an answer for go. One whose order ended, or whose withdrawal
// was under way, isn't counted as answered there either.
TEST(ModifyRouter, BehindABlockedModifyOnlyAnAnsweredOneIsDropped) {
  ModRig r;
  const OrderHandle first = r.open_order(10, "client-a");
  const OrderHandle ended = r.open_order(10, "client-b");
  const OrderHandle filled = r.open_order(10, "client-c");
  const OrderHandle withdrawn = r.open_order(10, "client-d");
  ASSERT_TRUE(r.modify(first, kRepriced));
  ASSERT_TRUE(r.modify(ended, kRepriced));
  ASSERT_TRUE(r.modify(filled, kRepriced));
  ASSERT_TRUE(r.modify(withdrawn, kRepriced));
  ASSERT_TRUE(r.oms.apply(ended, E::kModifyReject, {.reason_code = "X"}));
  ASSERT_TRUE(r.oms.apply(ended, E::kBrokerCancel));
  ASSERT_TRUE(r.oms.apply(filled, E::kPartialFill, {.fill_qty = 4, .fill_price = kOurPrice}));
  // A cancel whose withdrawal a full sink couldn't take and which the broker then refused: the order is no
  // longer ending, and the modify is still the cancel's to withdraw.
  r.sink.full = true;
  ASSERT_TRUE(r.router.cancel(withdrawn));
  r.sink.full = false;
  ASSERT_TRUE(r.oms.apply(withdrawn, E::kCancelReject));
  ASSERT_TRUE(r.oms.apply(withdrawn, E::kModifyReject, {.reason_code = "X"}));
  ASSERT_EQ(r.oms.order(withdrawn).status, kOpen);
  ASSERT_EQ(r.router.modifies_queued(), 4U);

  r.router.poll();  // nothing is durable: the first stops the queue
  EXPECT_EQ(r.router.modifies_queued(), 2U);
  EXPECT_EQ(r.router.modifies_dropped(), 2U);
  EXPECT_EQ(r.router.modifies_answered_unsent(), 0U);
  EXPECT_TRUE(r.broker.modifies.empty());
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modify_clients, (std::vector<std::string>{"client-a", "client-c"}));
}

// A modify held for its order's ack has nothing recorded, so no modify is out for the order: that is not an
// answer, and behind a blocked modify it keeps waiting.
TEST(ModifyRouter, AHeldModifyBehindABlockedOneIsNotTakenForAnswered) {
  ModRig r;
  const OrderHandle open = r.open_order(10, "client-a");
  const OrderHandle held = r.sent_order();
  ASSERT_TRUE(r.modify(open, kRepriced));  // recorded and not durable: it blocks
  ASSERT_TRUE(r.modify(held, kRepriced));
  r.router.poll();
  EXPECT_EQ(r.router.modifies_dropped(), 0U);
  EXPECT_EQ(r.router.modifies_answered_unsent(), 0U);
  EXPECT_EQ(r.router.modifies_queued(), 2U);
  EXPECT_TRUE(r.broker.modifies.empty());

  ASSERT_TRUE(r.oms.apply(held, E::kBrokerAck, {.broker_order_id = "B2"}));
  r.settle();
  r.router.poll();  // sends the first and records the held one
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modify_clients, (std::vector<std::string>{"client-a", std::string(kClient)}));
  EXPECT_EQ(r.router.modifies_sent(), 2U);
  EXPECT_EQ(r.router.modifies_dropped(), 0U);
}

// One the broker has and has answered is finished, not dropped, behind a blocked modify too.
TEST(ModifyRouter, ASentAndAnsweredModifyBehindABlockedOneIsNotCountedAsDropped) {
  ModRig r;
  const OrderHandle open = r.open_order(10, "client-a");
  const OrderHandle held = r.sent_order();
  ASSERT_TRUE(r.modify(held, kRepriced));  // ahead in the queue
  ASSERT_TRUE(r.modify(open, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modify_clients, (std::vector<std::string>{"client-a"}));

  ASSERT_TRUE(r.oms.apply(held, E::kBrokerAck, {.broker_order_id = "B2"}));
  ASSERT_TRUE(r.oms.apply(open, E::kModifyConfirm));
  r.router.poll();  // records the held one, which isn't durable yet: it blocks
  ASSERT_EQ(r.oms.order(held).status, kModifyPending);
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.router.modifies_dropped(), 0U);
  EXPECT_EQ(r.router.modifies_answered_unsent(), 0U);

  r.settle();
  r.router.poll();
  EXPECT_EQ(r.router.modifies_sent(), 2U);
  EXPECT_EQ(r.router.modifies_dropped(), 0U);
}

TEST(ModifyRouter, AModifyTheAdapterRefusesStopsTheOnesBehindItForThatPoll) {
  ModRig r;
  const OrderHandle first = r.open_order(10, "client-a");
  const OrderHandle second = r.open_order(10, "client-b");
  ASSERT_TRUE(r.modify(first, kRepriced));
  ASSERT_TRUE(r.modify(second, kRepriced));
  r.settle();
  r.broker.refuse_modify = true;
  r.router.poll();
  EXPECT_EQ(r.broker.modify_attempts, 1);  // the second isn't even tried
  EXPECT_EQ(r.router.modifies_queued(), 2U);
  r.broker.refuse_modify = false;
  r.router.poll();
  EXPECT_EQ(r.broker.modify_clients, (std::vector<std::string>{"client-a", "client-b"}));
  EXPECT_EQ(r.router.modifies_sent(), 2U);
}

TEST(ModifyRouter, ASecondModifyRightAfterTheAnswerNeedsNoPollInBetween) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto first = r.approval(h, kRepriced);
  ASSERT_TRUE(r.router.modify(h, std::move(first)));
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));  // the answer arrives; nobody polls
  ASSERT_TRUE(r.modify(h, ModifyRequest{.price = Price::from_units(1'020'000)}).has_value());
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 2U);
  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));
  EXPECT_EQ(r.oms.order(h).details.price, Price::from_units(1'020'000));
  r.router.poll();
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelThatCantWithdrawTheModifyForAFullSinkStillGoesAndTheWithdrawalRetries) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.sink.full = true;
  ASSERT_TRUE(r.router.cancel(h));  // nothing waits on the log
  EXPECT_EQ(r.broker.cancels.size(), 1U);
  EXPECT_EQ(r.oms.order(h).status, kModifyPending);  // the withdrawal wasn't recorded
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  r.sink.full = false;
  r.router.poll();  // retried
  EXPECT_FALSE(r.oms.order(h).modify_out);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AFillDuringModifyPendingThatCompletesTheOldQtyWithdrawsARaise) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRaise));
  ASSERT_TRUE(r.oms.apply(h, E::kFill, {.fill_qty = 10, .fill_price = Price::from_units(1'000'000)}));
  EXPECT_EQ(r.oms.order(h).status, kPartiallyFilled);  // 10 of the raised 20
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());  // the order is complete at the broker: nothing to change
  EXPECT_EQ(r.oms.order(h).status, kFilled);
  EXPECT_EQ(r.oms.order(h).details.qty, 10);
  EXPECT_FALSE(r.oms.order(h).modify_out);
  EXPECT_EQ(r.sink.events.back().reason_code.view(), kModifyTooLate);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AFillDuringModifyPendingThatLeavesLessThanTheCutWithdrawsIt) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kCut));  // to 6
  ASSERT_TRUE(r.oms.apply(h, E::kPartialFill, {.fill_qty = 7, .fill_price = Price::from_units(1'000'000)}));
  r.settle();
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.oms.order(h).status, kPartiallyFilled);
  EXPECT_FALSE(r.oms.order(h).modify_out);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, APartialFillWhileTheModifyIsAtTheBrokerLeavesItsAnswerLegal) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.settle();
  r.router.poll();
  ASSERT_EQ(r.broker.modifies.size(), 1U);
  ASSERT_TRUE(r.oms.apply(h, E::kPartialFill, {.fill_qty = 4, .fill_price = Price::from_units(1'000'000)}));
  EXPECT_EQ(r.oms.order(h).status, kPartiallyFilled);
  ASSERT_TRUE(r.oms.apply(h, E::kModifyConfirm));  // the answer after the fill
  EXPECT_EQ(r.oms.order(h).status, kPartiallyFilled);
  EXPECT_EQ(r.oms.order(h).details.price, kRepriced.price);
  EXPECT_FALSE(r.oms.order(h).modify_out);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AModifyUsesTheAccountsSendBudget) {
  SimClock clock{1'000};
  LaggingSink sink;
  FakeBroker broker;
  const testing::FixedSendLimits limits{1};  // one a second
  Oms oms{sink, clock, 8};
  OrderRouter router{oms, sink, broker, Venue::kPaper, {.tag_limit = kTagLimit, .capacity = 8}, limits};
  const OrderHandle h = oms.create(order_of(10)).value();
  ASSERT_TRUE(router.submit(h, testing::approve(oms.order(h).details, clock)));
  sink.durable_count = sink.events.size();
  ASSERT_EQ(router.poll(), 1U);  // takes the second's token
  ASSERT_TRUE(oms.apply(h, E::kBrokerAck, {.broker_order_id = "B1"}));
  sink.durable_count = sink.events.size();
  ASSERT_TRUE(router.modify(h, testing::approve_modify(oms.order(h), kRepriced, clock)));
  sink.durable_count = sink.events.size();
  router.poll();
  EXPECT_TRUE(broker.modifies.empty());  // no token yet
  clock.advance(kNanosPerSecond);
  router.poll();
  EXPECT_EQ(broker.modifies.size(), 1U);
  EXPECT_EQ(oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ABusyAdapterIsRetriedAndSendsNothingMeanwhile) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.modify(h, kRepriced));
  r.settle();
  r.broker.busy = true;
  r.router.poll();
  EXPECT_TRUE(r.broker.modifies.empty());
  EXPECT_EQ(r.router.modifies_sent(), 0U);
  r.broker.busy = false;
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
}

TEST(ModifyRouter, AStaleApprovalIsRefusedAndRecordsNothing) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.clock.advance(kDefaultApprovalMaxAge + 1);
  const std::size_t before = r.sink.events.size();
  const auto result = r.router.modify(h, std::move(approval));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::kApprovalStale);
  EXPECT_EQ(r.sink.events.size(), before);
  EXPECT_EQ(r.oms.order(h).status, kOpen);
}

TEST(ModifyRouter, AnOrderWhoseCancelTheBrokerRefusedCanBeModifiedAgain) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  ASSERT_TRUE(r.router.cancel(h));
  ASSERT_EQ(r.oms.order(h).status, kCancelPending);
  ASSERT_TRUE(r.oms.apply(h, E::kCancelReject));  // the broker refused it: the order works on
  ASSERT_EQ(r.oms.order(h).status, kOpen);
  ASSERT_TRUE(r.router.modify(h, std::move(approval)).has_value());
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, ACancelThatWasNeverRecordedStillBlocksAModify) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.sink.full = true;  // the cancel goes to the broker but CANCEL_REQUEST can't be recorded
  ASSERT_TRUE(r.router.cancel(h));
  ASSERT_EQ(r.oms.order(h).status, kOpen);
  r.sink.full = false;
  EXPECT_EQ(r.router.modify(h, std::move(approval)).error().code, ErrorCode::kInvalidArgument);
}

// ADR-029 amendment: the cancel-asked flag clears on the broker's refusal, also when the request was never
// recorded (a full sink), so the order can be modified again; the refusal is recorded and the status stays.
TEST(ModifyRouter, ACancelRefusedAfterItsRequestCouldntBeRecordedLetsTheOrderBeModifiedAgain) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.sink.full = true;
  ASSERT_TRUE(r.router.cancel(h));
  r.sink.full = false;
  ASSERT_EQ(r.oms.order(h).status, kOpen);
  EXPECT_EQ(r.oms.apply(h, E::kCancelReject, {.reason_code = "TOO_LATE"}), kOpen);
  EXPECT_EQ(r.sink.events.back().from, kOpen);
  ASSERT_TRUE(r.router.modify(h, std::move(approval)).has_value());
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

// P1-b: a fill moved the order off CANCEL_PENDING, but the cancel is still asked: no modify until the broker
// answers it. A refusal then clears it and the order (PARTIALLY_FILLED) can be modified again.
TEST(ModifyRouter, ARecordedCancelThenAFillStillBlocksAModifyUntilTheBrokerRefusesTheCancel) {
  ModRig r;
  const OrderHandle h = r.open_order();
  ASSERT_TRUE(r.router.cancel(h));
  ASSERT_EQ(r.oms.order(h).status, kCancelPending);
  ASSERT_EQ(r.oms.apply(h, E::kPartialFill, {.fill_qty = 4, .fill_price = Price::from_units(1'000'000)}),
            kPartiallyFilled);
  EXPECT_EQ(r.modify(h, kRepriced).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.apply(h, E::kCancelReject, {.reason_code = "TOO_LATE"}), kPartiallyFilled);
  ASSERT_TRUE(r.modify(h, kRepriced).has_value());
  r.settle();
  r.router.poll();
  EXPECT_EQ(r.broker.modifies.size(), 1U);
  EXPECT_EQ(r.oms.illegal_transitions(), 0U);
}

TEST(ModifyRouter, AStaleModifyApprovalIsCountedApartFromStaleOrders) {
  ModRig r;
  const OrderHandle h = r.open_order();
  auto approval = r.approval(h, kRepriced);
  r.clock.advance(kDefaultApprovalMaxAge + 1);
  ASSERT_EQ(r.router.modify(h, std::move(approval)).error().code, ErrorCode::kApprovalStale);
  EXPECT_EQ(r.router.stale_modify_approvals(), 1U);
  EXPECT_EQ(r.router.stale_approvals(), 0U);
}

TEST(ModifyRouter, AnApprovalForAnotherOrderOrAnotherStateOrASpentOneIsRefused) {
  ModRig r;
  const OrderHandle a = r.open_order(10, "client-a");
  const OrderHandle b = r.open_order(10, "client-b");
  // For a, handed to b.
  EXPECT_EQ(r.router.modify(b, r.approval(a, kRepriced)).error().code, ErrorCode::kInvalidArgument);
  // For a at a different price than the one the order has now.
  auto approval = r.approval(a, kRepriced);
  auto moved = std::move(approval);
  // NOLINTNEXTLINE(bugprone-use-after-move): the point: a spent approval
  EXPECT_EQ(r.router.modify(a, std::move(approval)).error().code, ErrorCode::kInvalidArgument);  // spent
  EXPECT_TRUE(moved.order().price.has_value());
  EXPECT_EQ(r.router.modify(99, r.approval(a, kRepriced)).error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.router.modifies_queued(), 0U);
  EXPECT_EQ(r.oms.order(a).status, kOpen);
}

TEST(ModifyRouter, AnApprovalThatDiffersOnlyInTheBrokersOrderIdIsForAnotherOrder) {
  ModRig r;
  const OrderHandle h = r.open_order();  // B1 at the broker
  oms::Order other = r.oms.order(h);
  ASSERT_TRUE(other.broker_order_id.assign("B2"));
  const std::size_t before = r.sink.events.size();
  const auto result = r.router.modify(h, testing::approve_modify(other, kRepriced, r.clock));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(result.error().detail, "router: the modify approval is for another order");
  EXPECT_EQ(r.router.changed_modify_approvals(), 0U);
  EXPECT_EQ(r.sink.events.size(), before);
  // One given before the ack has no broker id to compare.
  other.broker_order_id = {};
  EXPECT_TRUE(r.router.modify(h, testing::approve_modify(other, kRepriced, r.clock)).has_value());
}

TEST(ModifyRouter, ARestoredOrderIsNotModifiedUntilReconciled) {
  ModRig r;
  const OrderHandle h = r.restored(kOpen);
  oms::Order shadow = r.oms.order(h);
  shadow.needs_reconcile = false;  // an approval can only be had for an order that looks working
  auto approval = testing::approve_modify(shadow, kRepriced, r.clock);
  EXPECT_EQ(r.router.modify(h, std::move(approval)).error().code, ErrorCode::kInvalidArgument);
  ASSERT_TRUE(r.oms.confirm_reconciled(h));
  EXPECT_TRUE(r.router.modify(h, testing::approve_modify(r.oms.order(h), kRepriced, r.clock)));
}

TEST(ModifyRouter, ASliceChildIsNotModified) {
  ModRig r;
  RecoveredOrder rec{.details = order_of(10)};
  rec.details.slice_parent = SliceParent{.id = Uuid{}, .qty = 30};
  rec.status = kOpen;
  rec.seq = 3;
  const OrderHandle h = r.oms.restore(rec).value();
  ASSERT_TRUE(r.oms.confirm_reconciled(h));
  oms::Order plain = r.oms.order(h);
  plain.details.slice_parent.reset();  // the gate refuses a slice child too: approve a lookalike
  auto approval = testing::approve_modify(plain, kRepriced, r.clock);
  const auto result = r.router.modify(h, std::move(approval));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(r.router.modifies_queued(), 0U);
}

}  // namespace
}  // namespace vyuha::oms
