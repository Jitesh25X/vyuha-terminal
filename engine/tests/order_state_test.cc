// F-EX-2 (ADR-024): the transition table, checked against the PRD's list, written out here independently, and
// property tests over random event sequences.

#include "vyuha/oms/order_state.h"

#include <algorithm>
#include <cstdint>
#include <exception>  // rapidcheck's headers use std::exception_ptr without including it
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <rapidcheck.h>

#include "vyuha/core/clock.h"
#include "vyuha/oms/freeze_slicer.h"
#include "vyuha/oms/oms.h"

namespace vyuha::oms {
namespace {

using enum OrderStatus;
using E = OrderEvent;

const std::map<std::pair<OrderStatus, OrderEvent>, OrderStatus>& listed() {
  static const std::map<std::pair<OrderStatus, OrderEvent>, OrderStatus> table{
      {{kNew, E::kRiskReject}, kRiskRejected},
      {{kNew, E::kRiskApprove}, kApproved},
      {{kApproved, E::kSend}, kSent},
      {{kApproved, E::kExpire}, kExpired},
      {{kSent, E::kBrokerAck}, kOpen},
      {{kSent, E::kBrokerReject}, kBrokerRejected},
      {{kOpen, E::kPartialFill}, kPartiallyFilled},
      {{kPartiallyFilled, E::kPartialFill}, kPartiallyFilled},
      {{kOpen, E::kFill}, kFilled},
      {{kPartiallyFilled, E::kFill}, kFilled},
      {{kCancelPending, E::kPartialFill}, kPartiallyFilled},
      {{kCancelPending, E::kFill}, kFilled},
      {{kCancelPending, E::kCancelReject}, kOpen},
      {{kModifyPending, E::kPartialFill}, kPartiallyFilled},
      {{kModifyPending, E::kFill}, kFilled},
      // A modify's answer: the table says OPEN; Oms makes it PARTIALLY_FILLED for an order that has traded,
      // or FILLED once fills reach its qty (ADR-029, amended again; tested apart, and by the oracle below).
      {{kModifyPending, E::kModifyReject}, kOpen},
      {{kModifyPending, E::kCancelRequest}, kCancelPending},  // ADR-029: the modify stays out
      {{kModifyPending, E::kBrokerCancel},
       kCancelled},  // ADR-029 amendment: a broker fact; the modify stays out
      {{kOpen, E::kBrokerCancel}, kCancelled},
      {{kPartiallyFilled, E::kBrokerCancel}, kCancelled},
      {{kOpen, E::kBrokerReject}, kBrokerRejected},
      {{kOpen, E::kCancelRequest}, kCancelPending},
      {{kPartiallyFilled, E::kCancelRequest}, kCancelPending},
      {{kCancelPending, E::kCancelConfirm}, kCancelled},
      {{kOpen, E::kModifyRequest}, kModifyPending},
      {{kPartiallyFilled, E::kModifyRequest}, kModifyPending},
      {{kModifyPending, E::kModifyConfirm}, kOpen},
      {{kSent, E::kAckTimeout}, kUnknown},
      {{kSent, E::kPartialFill}, kPartiallyFilled},
      {{kSent, E::kFill}, kFilled},
      {{kSent, E::kBrokerCancel}, kCancelled},
      // A late ack: recorded, and the status stays.
      {{kPartiallyFilled, E::kBrokerAck}, kPartiallyFilled},
      {{kFilled, E::kBrokerAck}, kFilled},
      {{kCancelled, E::kBrokerAck}, kCancelled},
      {{kCancelPending, E::kBrokerAck}, kCancelPending},
      {{kModifyPending, E::kBrokerAck}, kModifyPending},
      {{kUnknown, E::kReconcileOpen}, kOpen},
      {{kUnknown, E::kReconcilePartial}, kPartiallyFilled},
      {{kUnknown, E::kReconcileFilled}, kFilled},
      {{kUnknown, E::kReconcileCancelled}, kCancelled},
      {{kUnknown, E::kReconcileRejected}, kBrokerRejected},
  };
  return table;
}

// ADR-029 amendment (owner, 2026-11-29): rows the PRD lists only while the order's cancel is asked
// (Order::cancel_asked). The confirm ends it as the requested cancel; the value for a reject means "the
// status stays". Without the flag these are not in the table above, so they are illegal.
const std::map<std::pair<OrderStatus, OrderEvent>, OrderStatus>& when_cancel_asked() {
  static const std::map<std::pair<OrderStatus, OrderEvent>, OrderStatus> table{
      {{kOpen, E::kCancelConfirm}, kCancelled},
      {{kPartiallyFilled, E::kCancelConfirm}, kCancelled},
      {{kModifyPending, E::kCancelConfirm}, kCancelled},
      {{kOpen, E::kCancelReject}, kOpen},
      {{kPartiallyFilled, E::kCancelReject}, kPartiallyFilled},
      {{kModifyPending, E::kCancelReject}, kModifyPending},
  };
  return table;
}

std::vector<OrderStatus> all_statuses() {
  std::vector<OrderStatus> out;
  for (std::uint8_t i = 1; i <= kOrderStatusCount; ++i) {
    out.push_back(static_cast<OrderStatus>(i));
  }
  return out;
}

std::vector<OrderEvent> all_events() {
  std::vector<OrderEvent> out;
  for (std::uint8_t i = 0; i < kOrderEventCount; ++i) {
    out.push_back(static_cast<OrderEvent>(i));
  }
  return out;
}

class FixedClock final : public IClock {
 public:
  [[nodiscard]] Nanos now() const noexcept override { return 1'000; }
  [[nodiscard]] Nanos monotonic() const noexcept override { return 1'000; }
};

class RecordingSink final : public IOrderEventSink {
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
  [[nodiscard]] std::uint64_t durable() const noexcept override { return events.size(); }
  std::vector<OrderEventRecord> events;
  bool full{false};
  bool is_healthy{true};
};

OrderDetails order_of(std::int32_t qty) {
  OrderDetails d{.is_paper = kPaperOrder};
  d.id.bytes.fill(1);
  EXPECT_TRUE(d.client_order_id.assign("client-1"));
  EXPECT_TRUE(d.tag.assign("manual"));
  d.qty = qty;
  d.price = Price::from_units(1'000'000);
  return d;
}

// The details that make an event valid for this order, so properties reach deep states.
EventDetails valid_details(const Order& o, OrderEvent event) {
  EventDetails d;
  const std::int32_t left = o.details.qty - o.filled_qty;
  d.fill_price = Price::from_units(10'000);
  if (event == E::kFill) {
    d.fill_qty = left > 0 ? left : 1;  // on a filled order, a late fill
  } else if (event == E::kPartialFill) {
    d.fill_qty = 1;
  } else if (event == E::kReconcilePartial) {
    d.broker_filled_qty = o.filled_qty + (left > 1 ? 1 : 0);
  } else if (event == E::kReconcileCancelled) {
    d.broker_filled_qty = o.filled_qty;
  }
  if (event == E::kRiskReject || event == E::kBrokerReject || event == E::kReconcileRejected ||
      event == E::kExpire) {
    d.reason_code = "R-TEST";
  }
  return d;
}

// A reconcile whose broker total can't be true of that state: "partly filled" with none or all of it, or
// "cancelled" with all of it. Oms refuses these, and recovery raises a mismatch.
bool contradictory_total(OrderEvent event, const EventDetails& d, std::int32_t qty) {
  return (event == E::kReconcilePartial && (d.broker_filled_qty <= 0 || d.broker_filled_qty >= qty)) ||
         (event == E::kReconcileCancelled && d.broker_filled_qty >= qty);
}

// An event the PRD lists for this status, if any: random walks would rarely get past NEW otherwise.
std::optional<OrderEvent> listed_event(OrderStatus from, std::uint8_t pick) {
  std::vector<OrderEvent> legal;
  for (const OrderEvent event : all_events()) {
    if (listed().contains({from, event})) {
      legal.push_back(event);
    }
  }
  return legal.empty() ? std::nullopt : std::optional{legal[pick % legal.size()]};
}

TEST(OrderState, TableIsExactlyThePrdList) {
  for (const OrderStatus from : all_statuses()) {
    for (const OrderEvent event : all_events()) {
      const auto it = listed().find({from, event});
      const auto got = next_status(from, event);
      if (it == listed().end()) {
        EXPECT_FALSE(got.has_value()) << to_string(from) << " event " << static_cast<int>(event);
      } else {
        EXPECT_EQ(got, it->second) << to_string(from) << " event " << static_cast<int>(event);
      }
    }
  }
}

constexpr Price kFillPrice = Price::from_units(10'000);

struct Live {
  FixedClock clock;
  RecordingSink sink;
  Oms oms{sink, clock, 4};
  OrderHandle handle{0};
  explicit Live(std::int32_t qty = 10) {
    handle = oms.create(order_of(qty)).value();
    EXPECT_TRUE(oms.apply(handle, E::kRiskApprove));
    EXPECT_TRUE(oms.apply(handle, E::kSend));
    EXPECT_TRUE(oms.apply(handle, E::kBrokerAck));
  }
  [[nodiscard]] const Order& order() const { return oms.order(handle); }
  auto fill(std::int32_t n, std::string_view trade) {
    return oms.apply(handle, E::kPartialFill,
                     {.fill_qty = n, .fill_price = kFillPrice, .broker_trade_id = trade});
  }
};

// ---- ADR-029: a cancel while a modify is pending ----

struct CancelDuringModify : Live {
  CancelDuringModify() {
    EXPECT_EQ(oms.apply(handle, E::kModifyRequest, {.modified_qty = 6, .modified_price = kNewPrice}),
              kModifyPending);
    EXPECT_EQ(oms.apply(handle, E::kCancelRequest), kCancelPending);  // recorded, as for an OPEN order
  }
  static constexpr Price kNewPrice = Price::from_units(1'100'000);
};

TEST(OmsModifyCancel, TheRequestIsRecordedFromModifyPendingAndTheModifyStaysOut) {
  CancelDuringModify c;
  EXPECT_EQ(c.sink.events.back().from, kModifyPending);
  EXPECT_EQ(c.sink.events.back().to, kCancelPending);
  EXPECT_TRUE(c.order().modify_out);
  EXPECT_EQ(c.order().details.qty, 10);  // the higher of the two while it is out
}

TEST(OmsModifyCancel, TheModifyConfirmedThenTheCancelConfirmedEndsCancelledAsRequested) {
  CancelDuringModify c;
  EXPECT_EQ(c.oms.apply(c.handle, E::kModifyConfirm), kCancelPending);  // status unchanged
  EXPECT_EQ(c.order().details.qty, 6);
  EXPECT_EQ(c.order().details.price, CancelDuringModify::kNewPrice);
  EXPECT_FALSE(c.order().modify_out);
  EXPECT_EQ(c.oms.apply(c.handle, E::kCancelConfirm), kCancelled);
  EXPECT_EQ(c.sink.events.back().from, kCancelPending);  // a requested cancel, not BROKER_CANCEL
  EXPECT_EQ(c.oms.illegal_transitions(), 0U);
}

TEST(OmsModifyCancel, TheModifyRejectedLeavesQtyAndPriceAndTheStatus) {
  CancelDuringModify c;
  EXPECT_EQ(c.oms.apply(c.handle, E::kModifyReject, {.reason_code = "X"}), kCancelPending);
  EXPECT_EQ(c.order().details.qty, 10);
  EXPECT_EQ(c.order().details.price, Price::from_units(1'000'000));
  EXPECT_FALSE(c.order().modify_out);
  EXPECT_EQ(c.oms.apply(c.handle, E::kCancelConfirm), kCancelled);
  EXPECT_EQ(c.oms.illegal_transitions(), 0U);
}

TEST(OmsModifyCancel, TheCancelConfirmedFirstThenTheModifysAnswerIsStillRecorded) {
  CancelDuringModify c;
  EXPECT_EQ(c.oms.apply(c.handle, E::kCancelConfirm), kCancelled);
  EXPECT_TRUE(c.order().modify_out);
  EXPECT_EQ(c.oms.apply(c.handle, E::kModifyReject, {.reason_code = "SIM_TOO_LATE"}), kCancelled);
  EXPECT_FALSE(c.order().modify_out);
  EXPECT_EQ(c.oms.illegal_transitions(), 0U);
}

TEST(OmsModifyCancel, ACancelRejectGoesBackToModifyPendingWhileTheModifyIsUnanswered) {
  CancelDuringModify c;
  EXPECT_EQ(c.oms.apply(c.handle, E::kCancelReject), kModifyPending);
  EXPECT_TRUE(c.order().modify_out);
  EXPECT_EQ(c.oms.apply(c.handle, E::kModifyConfirm), kOpen);
  EXPECT_EQ(c.order().details.qty, 6);
  EXPECT_EQ(c.oms.illegal_transitions(), 0U);
}

TEST(OmsModifyCancel, ACancelRejectAfterTheModifyWasAnsweredGoesToOpenOrPartiallyFilled) {
  {
    CancelDuringModify c;
    ASSERT_TRUE(c.oms.apply(c.handle, E::kModifyConfirm));
    EXPECT_EQ(c.oms.apply(c.handle, E::kCancelReject), kOpen);
  }
  {
    Live l;
    ASSERT_EQ(l.fill(3, "T1"), kPartiallyFilled);
    ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
    EXPECT_EQ(l.oms.apply(l.handle, E::kCancelReject), kPartiallyFilled);  // it has traded: not OPEN
  }
  {
    CancelDuringModify c;  // and a modify rejected, with no fill
    ASSERT_TRUE(c.oms.apply(c.handle, E::kModifyReject, {.reason_code = "X"}));
    EXPECT_EQ(c.oms.apply(c.handle, E::kCancelReject), kOpen);
  }
  {
    // A fill before the modify: the cancel is asked from MODIFY_PENDING, the modify is rejected, then the
    // cancel. The order has traded, so it goes back to PARTIALLY_FILLED, never OPEN.
    Live l;
    ASSERT_EQ(l.fill(3, "T1"), kPartiallyFilled);
    ASSERT_EQ(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 6}), kModifyPending);
    ASSERT_EQ(l.oms.apply(l.handle, E::kCancelRequest), kCancelPending);
    ASSERT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kCancelPending);
    EXPECT_EQ(l.oms.apply(l.handle, E::kCancelReject), kPartiallyFilled);
    EXPECT_EQ(l.order().filled_qty, 3);
    EXPECT_EQ(l.order().details.qty, 6);
  }
  {
    // A fill while the cancel is pending moves the order to PARTIALLY_FILLED; the cancel is still asked, so
    // the broker's refusal is recorded there and the status stays (ADR-029 amendment).
    CancelDuringModify c;
    ASSERT_EQ(c.fill(2, "T1"), kPartiallyFilled);
    ASSERT_EQ(c.oms.apply(c.handle, E::kModifyReject, {.reason_code = "X"}), kPartiallyFilled);
    EXPECT_EQ(c.oms.apply(c.handle, E::kCancelReject), kPartiallyFilled);
    EXPECT_EQ(c.oms.illegal_transitions(), 0U);
  }
}

// The rows that hold only while a cancel is asked, each with and without the flag; the flag can be set with
// no event (a full order log), and a refusal clears it.
TEST(OmsModifyCancel, TheCancelAskedRowsHoldOnlyWhileTheCancelIsAsked) {
  for (const auto& [row, to] : when_cancel_asked()) {
    const auto& [from, event] = row;
    for (const bool asked : {false, true}) {
      Live l;
      if (from == kPartiallyFilled) {
        ASSERT_EQ(l.fill(3, "T1"), kPartiallyFilled);
      } else if (from == kModifyPending) {
        ASSERT_EQ(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 6}), kModifyPending);
      }
      ASSERT_EQ(l.order().status, from);
      if (asked) {
        l.sink.full = true;  // nothing is recorded: the flag alone says it
        l.oms.note_cancel_asked(l.handle);
        l.sink.full = false;
      }
      EXPECT_EQ(l.order().cancel_asked, asked);
      const auto result = l.oms.apply(l.handle, event);
      if (!asked) {
        EXPECT_FALSE(result.has_value()) << to_string(from) << " event " << static_cast<int>(event);
        EXPECT_EQ(l.oms.illegal_transitions(), 1U);
        continue;
      }
      EXPECT_EQ(result, to) << to_string(from) << " event " << static_cast<int>(event);
      EXPECT_EQ(l.sink.events.back().from, from);
      EXPECT_EQ(l.order().cancel_asked, event != E::kCancelReject);
      EXPECT_EQ(l.oms.illegal_transitions(), 0U);
    }
  }
  Live l;  // an ended order can't be marked
  ASSERT_EQ(l.fill(10, "T1"), kFilled);
  l.oms.note_cancel_asked(l.handle);
  EXPECT_FALSE(l.order().cancel_asked);
}

// ADR-029, amended again: a modify's answer returns an order that has traded to PARTIALLY_FILLED, never OPEN,
// so a post-ack RMS reject (only from an untraded OPEN order) is not accepted for it.
TEST(OmsModifyCancel, AModifyAnswerOnAnOrderThatHasTradedReturnsItToPartiallyFilled) {
  for (const bool confirmed : {true, false}) {
    Live l;
    ASSERT_EQ(l.fill(3, "T1"), kPartiallyFilled);
    ASSERT_EQ(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 6}), kModifyPending);
    const OrderEvent answer = confirmed ? E::kModifyConfirm : E::kModifyReject;
    EXPECT_EQ(l.oms.apply(l.handle, answer, {.reason_code = confirmed ? "" : "X"}), kPartiallyFilled);
    EXPECT_EQ(l.order().details.qty, confirmed ? 6 : 10);
    EXPECT_FALSE(l.oms.apply(l.handle, E::kBrokerReject, {.reason_code = "RMS"}));
    EXPECT_EQ(l.order().status, kPartiallyFilled);
    EXPECT_EQ(l.oms.illegal_transitions(), 1U);
  }
  Live l;  // nothing filled: OPEN, as before
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 6}));
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kOpen);
}

// ADR-029, amended again: a cancel reject the adapter gave no reason for says CANCEL_REJECTED, so the log can
// rebuild the cancel-asked flag; an adapter's own reason is kept.
TEST(OmsModifyCancel, ACancelRejectWithNoReasonIsRecordedAsCancelRejected) {
  {
    Live l;
    ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
    ASSERT_EQ(l.oms.apply(l.handle, E::kCancelReject), kOpen);
    EXPECT_EQ(l.sink.events.back().reason_code.view(), "CANCEL_REJECTED");
  }
  {
    Live l;
    ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
    ASSERT_EQ(l.fill(2, "T1"), kPartiallyFilled);
    ASSERT_EQ(l.oms.apply(l.handle, E::kCancelReject, {.reason_code = "SIM_TOO_LATE"}), kPartiallyFilled);
    EXPECT_EQ(l.sink.events.back().reason_code.view(), "SIM_TOO_LATE");
  }
}

// ADR-029 amendment: a broker cancel nobody asked for while a modify is pending ends the order, and the
// modify's late answer is still legal on it.
TEST(OmsModifyCancel, ABrokerCancelDuringAModifyEndsItAndTheModifysLateAnswerIsStillApplied) {
  for (const bool confirmed : {true, false}) {
    Live l;
    ASSERT_EQ(l.oms.apply(l.handle, E::kModifyRequest,
                          {.modified_qty = 6, .modified_price = CancelDuringModify::kNewPrice}),
              kModifyPending);
    EXPECT_EQ(l.oms.apply(l.handle, E::kBrokerCancel, {.reason_code = "IOC_REMAINDER"}), kCancelled);
    EXPECT_EQ(l.sink.events.back().from, kModifyPending);
    EXPECT_EQ(l.sink.events.back().reason_code.view(), "IOC_REMAINDER");
    EXPECT_TRUE(l.order().modify_out);
    const OrderEvent answer = confirmed ? E::kModifyConfirm : E::kModifyReject;
    EXPECT_EQ(l.oms.apply(l.handle, answer, {.reason_code = confirmed ? "" : "TOO_LATE"}), kCancelled);
    EXPECT_FALSE(l.order().modify_out);
    EXPECT_EQ(l.order().details.qty, confirmed ? 6 : 10);
    EXPECT_EQ(l.oms.illegal_transitions(), 0U);
  }
  Live l;  // with no reason given, the log says who cancelled
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 6}));
  EXPECT_EQ(l.oms.apply(l.handle, E::kBrokerCancel), kCancelled);
  EXPECT_EQ(l.sink.events.back().reason_code.view(), "BROKER_CANCEL");
}

// ADR-029 amendment (3): a cancel confirm for an order whose cancel was asked is the requested cancel, even
// once a fill has moved it to PARTIALLY_FILLED, and the log says so.
TEST(OmsModifyCancel, ACancelConfirmAfterAFillMovedTheOrderOnIsTheRequestedCancel) {
  {
    Live l;
    ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
    ASSERT_EQ(l.fill(4, "T1"), kPartiallyFilled);
    EXPECT_EQ(l.oms.apply(l.handle, E::kCancelConfirm), kCancelled);
    EXPECT_EQ(l.sink.events.back().from, kPartiallyFilled);
    EXPECT_EQ(l.sink.events.back().reason_code.view(), "CANCEL_REQUESTED");
    EXPECT_EQ(l.order().filled_qty, 4);
  }
  {
    Live l;  // a plain requested cancel says so too
    ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
    EXPECT_EQ(l.oms.apply(l.handle, E::kCancelConfirm), kCancelled);
    EXPECT_EQ(l.sink.events.back().reason_code.view(), "CANCEL_REQUESTED");
  }
  {
    Live l;  // nobody asked: still illegal, as before
    ASSERT_EQ(l.fill(4, "T1"), kPartiallyFilled);
    EXPECT_FALSE(l.oms.apply(l.handle, E::kCancelConfirm));
    EXPECT_FALSE(l.oms.apply(l.handle, E::kCancelReject));
    EXPECT_EQ(l.oms.illegal_transitions(), 2U);
  }
}

TEST(OmsModifyCancel, AFillInCancelPendingWithAModifyOutIsStillAFact) {
  CancelDuringModify c;
  EXPECT_EQ(c.fill(4, "T1"), kPartiallyFilled);  // ADR-024: the fill raced the cancel
  EXPECT_EQ(c.order().filled_qty, 4);
  EXPECT_TRUE(c.order().modify_out);
  EXPECT_EQ(c.oms.apply(c.handle, E::kModifyConfirm), kPartiallyFilled);  // late answer: qty 6, status stays
  EXPECT_EQ(c.order().details.qty, 6);
  EXPECT_EQ(c.oms.apply(c.handle, E::kBrokerCancel), kCancelled);
  EXPECT_EQ(c.oms.illegal_transitions(), 0U);
  EXPECT_EQ(c.oms.recon_mismatches(), 0U);
}

TEST(OmsModifyCancel, AFillThatCompletesTheOldQtyInCancelPendingWithARaiseOutIsPartialNotFilled) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 20}));
  ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
  EXPECT_EQ(l.fill(10, "T1"), kPartiallyFilled);  // 10 of the raised 20
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyReject, {.reason_code = "X"}),
            kFilled);  // the answer completes it
  EXPECT_EQ(l.oms.illegal_transitions(), 0U);
}

TEST(OmsModifyCancel, AStaleModifyAnswerInCancelPendingWithNoModifyOutIsStillIllegal) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kCancelRequest));
  EXPECT_FALSE(l.oms.apply(l.handle, E::kModifyConfirm));
  EXPECT_EQ(l.oms.illegal_transitions(), 1U);
}

// One trade delivered by both postback and WebSocket must not count twice (positions read fill_qty).
TEST(OmsTradeIds, ADuplicateTradeCountsOnceAndIsRecordedWithoutShares) {
  Live l;
  EXPECT_EQ(l.fill(3, "T1"), kPartiallyFilled);
  EXPECT_EQ(l.fill(3, "T1"), kPartiallyFilled);
  EXPECT_EQ(l.order().filled_qty, 3);
  EXPECT_EQ(l.oms.duplicate_fills(), 1U);
  EXPECT_EQ(l.oms.recon_mismatches(), 0U);
  EXPECT_EQ(l.sink.events.back().reason_code.view(), kDuplicateFill);
  EXPECT_EQ(l.sink.events.back().fill_qty, 0);
  EXPECT_EQ(l.fill(7, "T2"), kFilled);  // the real last 7 still completes it
  EXPECT_EQ(l.order().filled_qty, 10);
}

TEST(OmsTradeIds, ADuplicateAfterTheOrderEndedChangesNothing) {
  Live l;
  ASSERT_EQ(l.fill(10, "T1"), kFilled);
  EXPECT_EQ(l.fill(10, "T1"), kFilled);
  EXPECT_EQ(l.order().filled_qty, 10);
  EXPECT_EQ(l.oms.recon_mismatches(), 0U);
}

// The trap: a fill the sink refused was never counted, so its retry is not a duplicate.
TEST(OmsTradeIds, AFillRetriedAfterAFullSinkIsNotADuplicate) {
  Live l;
  l.sink.full = true;
  EXPECT_FALSE(l.fill(3, "T1"));
  EXPECT_EQ(l.order().filled_qty, 0);
  l.sink.full = false;
  EXPECT_EQ(l.fill(3, "T1"), kPartiallyFilled);
  EXPECT_EQ(l.order().filled_qty, 3);
  EXPECT_EQ(l.oms.duplicate_fills(), 0U);
}

TEST(OmsTradeIds, TheSameIdOnAnotherOrderIsItsOwnTrade) {
  Live l;
  OrderDetails other = order_of(5);
  other.id.bytes.fill(9);
  ASSERT_TRUE(other.client_order_id.assign("client-2"));
  const OrderHandle h = l.oms.create(other).value();
  ASSERT_TRUE(l.oms.apply(h, E::kRiskApprove));
  ASSERT_TRUE(l.oms.apply(h, E::kSend));
  ASSERT_TRUE(l.oms.apply(h, E::kBrokerAck));
  EXPECT_EQ(l.fill(3, "T1"), kPartiallyFilled);
  EXPECT_TRUE(
      l.oms.apply(h, E::kPartialFill, {.fill_qty = 2, .fill_price = kFillPrice, .broker_trade_id = "T1"}));
  EXPECT_EQ(l.oms.order(h).filled_qty, 2);
}

TEST(OmsTradeIds, TradesSeenBeforeARestartStayDuplicates) {
  const FixedClock clock;
  RecordingSink sink;
  Oms oms{sink, clock, 4};
  RecoveredOrder r{.details = order_of(10)};
  r.status = kPartiallyFilled;
  r.seq = 5;
  r.filled_qty = 3;
  r.trade_ids = {"T1"};
  const OrderHandle h = oms.restore(r).value();
  EXPECT_EQ(oms.apply(h, E::kPartialFill, {.fill_qty = 3, .fill_price = kFillPrice, .broker_trade_id = "T1"}),
            kPartiallyFilled);
  EXPECT_EQ(oms.order(h).filled_qty, 3);
  EXPECT_EQ(oms.duplicate_fills(), 1U);
}

// Past what the OMS can store, a fill is still a fact: recorded, and raised, never lost.
TEST(OmsTradeIds, ATradeIdTooLongToStoreIsRecordedAndRaised) {
  Live l;
  const std::string too_long(41, 'x');
  EXPECT_EQ(l.fill(3, too_long), kPartiallyFilled);
  EXPECT_EQ(l.order().filled_qty, 3);
  EXPECT_EQ(l.sink.events.back().reason_code.view(), kReconMismatch);
}

TEST(OmsTradeIds, ATradeTableFullOfTradesStillRecordsAndRaises) {
  Live l(1'000'000);
  std::uint64_t raised = 0;
  for (int i = 0; i < 200; ++i) {
    const std::string trade = "T" + std::to_string(i);
    EXPECT_TRUE(l.fill(1, trade));
    raised = l.oms.recon_mismatches();
  }
  EXPECT_EQ(l.order().filled_qty, 200);
  EXPECT_GT(raised, 0U);  // a table for 4 orders can't hold 200 trades, and the desk hears about it
}

// A modify changes the order: what the OMS counts against, and what a restart restores (P1-7).
TEST(OmsModify, RaisingQtyKeepsTheOrderOpenPastTheOldQty) {
  Live l;
  ASSERT_EQ(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 20}), kModifyPending);
  EXPECT_EQ(l.sink.events.back().modify.row_qty, 20);  // the row must allow fills against the new qty
  ASSERT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kOpen);
  EXPECT_EQ(l.order().details.qty, 20);
  EXPECT_EQ(l.fill(10, "T1"), kPartiallyFilled);  // not FILLED: 10 are still live at the broker
  EXPECT_EQ(l.fill(10, "T2"), kFilled);
}

TEST(OmsModify, AFillBeforeTheConfirmCountsAgainstTheHigherQty) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 20}));
  EXPECT_EQ(l.fill(10, "T1"), kPartiallyFilled);
  EXPECT_EQ(l.oms.recon_mismatches(), 0U);
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kPartiallyFilled);  // late: applied, status stays
  EXPECT_EQ(l.order().details.qty, 20);
  EXPECT_EQ(l.oms.illegal_transitions(), 0U);
}

TEST(OmsModify, LoweringQtyCompletesAtTheNewQty) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 5}));
  EXPECT_EQ(l.sink.events.back().modify.row_qty, 0);  // the row keeps 10 until the broker confirms
  ASSERT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kOpen);
  EXPECT_EQ(l.order().details.qty, 5);
  EXPECT_EQ(l.sink.events.back().modify.row_qty, 5);
  EXPECT_EQ(l.fill(5, "T1"), kFilled);
}

TEST(OmsModify, AFillThatReachesTheLowerQtyBeforeTheConfirmCompletesOnConfirm) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 5}));
  EXPECT_EQ(l.fill(5, "T1"), kPartiallyFilled);  // it might be refused, and then 5 are still live
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyConfirm), kFilled);
  EXPECT_EQ(l.order().details.qty, 5);
}

TEST(OmsModify, ARejectedModifyPutsEverythingBack) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest,
                          {.modified_qty = 20, .modified_price = Price::from_units(2'000'000)}));
  ASSERT_EQ(l.oms.apply(l.handle, E::kModifyReject), kOpen);
  EXPECT_EQ(l.order().details.qty, 10);
  EXPECT_EQ(l.sink.events.back().modify.row_qty, 10);
  EXPECT_EQ(l.order().details.price, Price::from_units(1'000'000));
  EXPECT_EQ(l.fill(10, "T1"), kFilled);
}

TEST(OmsModify, ARejectAfterFillsReachedTheOldQtyCompletesIt) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 20}));
  ASSERT_EQ(l.fill(10, "T1"), kPartiallyFilled);
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyReject), kFilled);
  EXPECT_EQ(l.order().details.qty, 10);
}

// A fill moves the order off MODIFY_PENDING with the modify still out. A second one would lose what to go
// back to.
TEST(OmsModify, OneAtATimeEvenAfterAFillMovedTheOrderOn) {
  Live l;
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 15}));
  ASSERT_EQ(l.fill(1, "T1"), kPartiallyFilled);
  EXPECT_FALSE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 12}));
  EXPECT_EQ(l.order().details.qty, 15);
  EXPECT_EQ(l.oms.apply(l.handle, E::kModifyReject), kPartiallyFilled);
  EXPECT_EQ(l.order().details.qty, 10);
  EXPECT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 12}));  // now it may
}

TEST(OmsModify, PriceAndTriggerChangeOnlyOnConfirm) {
  Live l;
  const Price price = Price::from_units(2'000'000);
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_price = price}));
  EXPECT_EQ(l.order().details.price, Price::from_units(1'000'000));
  EXPECT_FALSE(l.sink.events.back().modify.applied);
  ASSERT_TRUE(l.oms.apply(l.handle, E::kModifyConfirm));
  EXPECT_EQ(l.order().details.price, price);
  EXPECT_TRUE(l.sink.events.back().modify.applied);
  EXPECT_EQ(l.sink.events.back().modify.price, price);
}

TEST(OmsModify, ValuesThatCantBeTrueAreRefusedAndChangeNothing) {
  Live l;
  ASSERT_EQ(l.fill(4, "T1"), kPartiallyFilled);
  EXPECT_FALSE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = 4}));  // nothing left to work
  EXPECT_FALSE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_qty = -1}));
  EXPECT_FALSE(l.oms.apply(l.handle, E::kModifyRequest, {.modified_price = Price::from_units(0)}));
  EXPECT_EQ(l.order().status, kPartiallyFilled);
  EXPECT_EQ(l.order().details.qty, 10);
}

// A restored order that was never sent can't be cleared for sending (P1-5, the restart rule).
TEST(OmsRestart, ConfirmReconciledIsRefusedForAnOrderThatWasNeverSent) {
  for (const OrderStatus status : {kNew, kApproved}) {
    const FixedClock clock;
    RecordingSink sink;
    Oms oms{sink, clock, 4};
    RecoveredOrder r{.details = order_of(10)};
    r.status = status;
    r.seq = 2;
    const OrderHandle h = oms.restore(r).value();
    EXPECT_FALSE(oms.confirm_reconciled(h).has_value());
    EXPECT_TRUE(oms.order(h).needs_reconcile);
    EXPECT_FALSE(oms.can_send(h));
  }
}

TEST(OrderState, ExpiredIsTerminalAndTheStatusNumbersMatchTheProto) {
  EXPECT_TRUE(is_terminal(kExpired));
  EXPECT_EQ(static_cast<int>(kExpired), 13);  // orders.v1.ORDER_STATUS_EXPIRED
  EXPECT_EQ(to_string(kExpired), "EXPIRED");
  EXPECT_EQ(parse_status("EXPIRED"), kExpired);
  EXPECT_FALSE(next_status(kExpired, E::kSend).has_value());
}

TEST(OrderState, TerminalStatesHaveNoWayOut) {
  for (const OrderStatus from : all_statuses()) {
    if (is_terminal(from)) {
      for (const OrderEvent event : all_events()) {
        const auto next = next_status(from, event);
        EXPECT_TRUE(!next.has_value() || next == from)
            << to_string(from) << " event " << static_cast<int>(event);
      }
    }
  }
}

TEST(OrderState, StatusNamesRoundTrip) {
  for (const OrderStatus s : all_statuses()) {
    EXPECT_EQ(parse_status(to_string(s)), s);
  }
  EXPECT_FALSE(parse_status("nonsense").has_value());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one property, and its oracle is the point
// The PRD's row for a modify's answer: OPEN, PARTIALLY_FILLED if it has fills, or FILLED if fills already
// reach the resulting qty.
OrderStatus status_after(OrderStatus listed_status, OrderEvent event, const Order& before,
                         const Order& after) {
  const bool answer = event == E::kModifyConfirm || event == E::kModifyReject;
  if (event == E::kCancelReject) {  // ADR-029: back to what it would have been; an order that traded is PF
    if (before.modify_out) {
      return kModifyPending;
    }
    return before.filled_qty > 0 ? kPartiallyFilled : kOpen;
  }
  if (answer && before.filled_qty >= after.details.qty) {
    return kFilled;
  }
  // A modify's answer returns an order that has traded to PARTIALLY_FILLED (ADR-029, amended again).
  return answer && listed_status == kOpen && before.filled_qty > 0 ? kPartiallyFilled : listed_status;
}

// A third of the walks start from OPEN and a third from a recorded cancel, so the deep rows (a fill during a
// cancel, then the cancel's answer) are reached in the default number of cases. Whether a cancel is asked.
bool start_walk(Oms& oms, OrderHandle handle, int start) {
  if (start == 0) {
    return false;
  }
  for (const OrderEvent e : {E::kRiskApprove, E::kSend, E::kBrokerAck}) {
    RC_ASSERT(oms.apply(handle, e).has_value());
  }
  if (start == 1) {
    return false;
  }
  RC_ASSERT(oms.apply(handle, E::kCancelRequest).has_value());
  return true;
}

// Mostly a listed event, to walk deep; one in four anything at all. While a cancel is asked, one in four is
// the fill that moves the order off CANCEL_PENDING (P1-b) or, once off it, a cancel's answer, so the rows
// that hold only then are reached too.
OrderEvent walk_event(OrderStatus status, bool cancel_asked, std::uint8_t pick, std::uint8_t arbitrary) {
  if (cancel_asked && pick % 4 == 1) {
    if (status == kCancelPending) {
      return E::kPartialFill;
    }
    return arbitrary % 2 == 0 ? E::kCancelConfirm : E::kCancelReject;
  }
  const auto wanted = pick % 4 != 0 ? listed_event(status, arbitrary) : std::nullopt;
  return wanted.value_or(static_cast<OrderEvent>(arbitrary % kOrderEventCount));
}

// Where a row that holds only while a cancel is asked takes the order, if it is one and the cancel is asked.
std::optional<OrderStatus> asked_row(OrderStatus from, OrderEvent event, bool cancel_asked) {
  const auto row = when_cancel_asked().find({from, event});
  if (!cancel_asked || row == when_cancel_asked().end()) {
    return std::nullopt;
  }
  return row->second;  // CANCELLED for a confirm; for a reject, the status it was in
}

// The oracle's flag after a recorded event: a request sets it, a refusal clears it.
bool still_asked(bool asked, OrderEvent event) {
  if (event == E::kCancelReject) {
    return false;
  }
  return asked || event == E::kCancelRequest;
}

// D-56: the log says who cancelled.
bool says_who_cancelled(OrderEvent event, const OrderEventRecord& e) {
  if (event == E::kCancelConfirm) {
    return e.reason_code.view() == kCancelRequested;
  }
  return event != E::kBrokerCancel || e.reason_code.view() == kBrokerCancelled;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one oracle, read top to bottom
TEST(OmsProperty, OnlyListedTransitionsHappenAndEveryOneIsRecorded) {
  std::uint64_t refused_illegal = 0;
  std::uint64_t late_fills = 0;
  std::uint64_t cancel_asked_rows = 0;
  using Picks = std::vector<std::pair<std::uint8_t, std::uint8_t>>;
  const auto walk = [&](const Picks& raw, std::uint8_t qty_raw) {
    const FixedClock clock;
    RecordingSink sink;
    Oms oms(sink, clock, 1);
    const auto handle = oms.create(order_of(1 + (qty_raw % 5)));
    RC_ASSERT(handle.has_value());
    std::uint64_t expected_illegal = 0;
    std::uint64_t expected_mismatches = 0;
    bool was_unknown = false;
    // The oracle's own: set by a recorded request, cleared by a refusal.
    bool cancel_asked = start_walk(oms, *handle, (qty_raw / 5) % 3);
    for (const auto& [pick, arbitrary] : raw) {
      const Order before = oms.order(*handle);
      const OrderEvent event = walk_event(before.status, cancel_asked, pick, arbitrary);
      const std::size_t events_before = sink.events.size();
      const EventDetails details = valid_details(before, event);
      const auto result = oms.apply(*handle, event, details);
      const Order& after = oms.order(*handle);
      const bool is_fill = event == E::kPartialFill || event == E::kFill;
      if (is_fill) {
        // A fill is a fact: always recorded. Which fill it is comes from the totals, and the list says
        // what it does.
        const std::int32_t total = before.filled_qty + details.fill_qty;
        const OrderEvent actual = total >= before.details.qty ? E::kFill : E::kPartialFill;
        const auto listing = listed().find({before.status, actual});
        const bool mismatch = listing == listed().end() || total > before.details.qty;
        RC_ASSERT(result.has_value());
        RC_ASSERT(after.status == (listing != listed().end() ? listing->second : before.status));
        RC_ASSERT(after.filled_qty == std::min(total, before.details.qty));
        RC_ASSERT(sink.events.back().fill_qty == details.fill_qty);
        RC_ASSERT((sink.events.back().reason_code.view() == kReconMismatch) == mismatch);
        expected_mismatches += mismatch ? 1 : 0;
        late_fills += mismatch ? 1 : 0;
      } else if (const auto asked_to = asked_row(before.status, event, cancel_asked); asked_to.has_value()) {
        // ADR-029 amendment: the PRD's rows that hold while the order's cancel is asked.
        ++cancel_asked_rows;
        RC_ASSERT(result.has_value());
        RC_ASSERT(after.status == *asked_to);
      } else if (const auto listing = listed().find({before.status, event}); listing == listed().end()) {
        // The oracle is the PRD's list, not the code under test.
        ++expected_illegal;
        ++refused_illegal;
        RC_ASSERT(!result.has_value());
        RC_ASSERT(result.error().code == ErrorCode::kIllegalTransition);
      } else {
        // Listed events succeed, bar a broker total the order can't hold.
        const bool unrepresentable = contradictory_total(event, details, before.details.qty);
        RC_ASSERT(result.has_value() != unrepresentable);
        if (result.has_value()) {
          RC_ASSERT(after.status == status_after(listing->second, event, before, after));
        }
      }
      if (result.has_value()) {
        cancel_asked = still_asked(cancel_asked, event);
        RC_ASSERT(sink.events.size() == events_before + 1);
        const OrderEventRecord& e = sink.events.back();
        RC_ASSERT(says_who_cancelled(event, e));
        RC_ASSERT(e.from == before.status);
        RC_ASSERT(e.to == after.status);
        RC_ASSERT(e.seq == before.seq + 1);
        RC_ASSERT(after.seq == e.seq);
        RC_ASSERT(e.filled_qty == after.filled_qty);
      } else {  // a refused event changes nothing and records nothing
        RC_ASSERT(sink.events.size() == events_before);
        RC_ASSERT(after.status == before.status);
        RC_ASSERT(after.seq == before.seq);
        RC_ASSERT(after.filled_qty == before.filled_qty);
      }
      RC_ASSERT(after.filled_qty >= before.filled_qty);
      RC_ASSERT(after.filled_qty <= after.details.qty);
      RC_ASSERT(after.status != kFilled || after.filled_qty == after.details.qty);
      RC_ASSERT(is_terminal(after.status) || after.cancel_asked == cancel_asked);
      was_unknown = was_unknown || before.status == kUnknown;
      RC_ASSERT(!was_unknown || (after.status != kApproved && after.status != kSent));  // never re-sent
    }
    RC_ASSERT(oms.illegal_transitions() == expected_illegal);
    RC_ASSERT(oms.recon_mismatches() == expected_mismatches);
  };
  EXPECT_TRUE(rc::check("random event sequences", walk));
  // The rows that hold only while a cancel is asked need three picks in a row to go right, and about one seed
  // in 500 never drew them. So these walks open with them: a recorded cancel of an order for 2 to 5, a
  // partial fill that moves it off CANCEL_PENDING, then the cancel's answer (either one), and then anything.
  EXPECT_TRUE(rc::check("random event sequences after a fill during a cancel", [&](const Picks& tail) {
    constexpr std::uint8_t kFillOrAnswer = 1;  // walk_event's pick while a cancel is asked
    Picks raw{{kFillOrAnswer, 0}, {kFillOrAnswer, *rc::gen::inRange<std::uint8_t>(0, 2)}};
    raw.insert(raw.end(), tail.begin(), tail.end());
    constexpr int kFromRecordedCancel = 2 * 5;  // start_walk's third start; the rest is the qty
    const std::uint64_t before = cancel_asked_rows;
    walk(raw, static_cast<std::uint8_t>(kFromRecordedCancel + *rc::gen::inRange(1, 5)));
    RC_ASSERT(cancel_asked_rows > before);
  }));
  EXPECT_GT(refused_illegal, 0U);
  EXPECT_GT(late_fills, 0U);
  EXPECT_GT(cancel_asked_rows, 0U);
}

// The walks above are random, so this proves deterministically that the real Oms can reach every status.
TEST(Oms, EveryStatusIsReachableThroughListedEvents) {
  std::set<OrderStatus> reached{kNew};
  std::vector<std::vector<OrderEvent>> walks{{}};
  for (std::size_t next = 0; next < walks.size(); ++next) {
    const std::vector<OrderEvent> walk = walks[next];
    const FixedClock clock;
    RecordingSink sink;
    Oms oms(sink, clock, 1);
    const OrderHandle handle = oms.create(order_of(3)).value();
    for (const OrderEvent event : walk) {
      ASSERT_TRUE(oms.apply(handle, event, valid_details(oms.order(handle), event)).has_value());
    }
    for (const OrderEvent event : all_events()) {
      const auto listing = listed().find({oms.order(handle).status, event});
      if (listing != listed().end() && reached.insert(listing->second).second) {
        std::vector<OrderEvent> longer = walk;
        longer.push_back(event);
        walks.push_back(std::move(longer));
      }
    }
  }
  EXPECT_EQ(reached.size(), std::size_t{kOrderStatusCount});
}

TEST(OmsProperty, AFullSinkLeavesTheOrderUnchangedInEveryState) {
  const bool ok = rc::check("sink full", [](const std::vector<std::uint8_t>& walk, std::uint8_t raw) {
    const FixedClock clock;
    RecordingSink sink;
    Oms oms(sink, clock, 1);
    const auto handle = oms.create(order_of(3));
    RC_ASSERT(handle.has_value());
    for (const std::uint8_t pick : walk) {
      const auto event = listed_event(oms.order(*handle).status, pick);
      if (event.has_value()) {
        if (!oms.apply(*handle, *event, valid_details(oms.order(*handle), *event)).has_value()) {
          continue;  // a partial fill that one lot left can't represent
        }
      }
    }
    const Order before = oms.order(*handle);
    sink.full = true;
    const auto event = static_cast<OrderEvent>(raw % kOrderEventCount);
    const auto result = oms.apply(*handle, event, valid_details(before, event));
    const EventDetails details = valid_details(before, event);
    const bool is_fill = event == E::kPartialFill || event == E::kFill;
    const bool would_apply = is_fill || (listed().contains({before.status, event}) &&
                                         !contradictory_total(event, details, before.details.qty));
    RC_ASSERT(!result.has_value());
    if (would_apply) {
      RC_ASSERT(result.error().code == ErrorCode::kCapacityExceeded);
    }
    RC_ASSERT(oms.order(*handle).status == before.status);
    RC_ASSERT(oms.order(*handle).seq == before.seq);
  });
  EXPECT_TRUE(ok);
}

struct Walked {
  FixedClock clock;
  RecordingSink sink;
  Oms oms{sink, clock, 4};
  OrderHandle handle{0};
};

void walk_to_open(Walked& w, std::int32_t qty) {
  w.handle = w.oms.create(order_of(qty)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kSend));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kBrokerAck, {.broker_order_id = "B1"}));
}

TEST(Oms, FirstEventInsertsTheOrder) {
  Walked w;
  w.handle = w.oms.create(order_of(10)).value();
  ASSERT_EQ(w.sink.events.size(), 1U);
  EXPECT_FALSE(w.sink.events[0].from.has_value());
  EXPECT_EQ(w.sink.events[0].to, kNew);
  EXPECT_EQ(w.sink.events[0].seq, 1);
  ASSERT_TRUE(w.sink.events[0].details.has_value());
  EXPECT_EQ(w.sink.events[0].details.value_or(order_of(0)).qty, 10);
}

TEST(Oms, RefusesOrdersPostgresWouldRefuse) {
  Walked w;
  EXPECT_FALSE(w.oms.create(order_of(0)));
  OrderDetails no_price = order_of(1);
  no_price.price.reset();
  EXPECT_FALSE(w.oms.create(no_price));
  OrderDetails no_trigger = order_of(1);
  no_trigger.order_type = OrderType::kSl;
  EXPECT_FALSE(w.oms.create(no_trigger));
  EXPECT_TRUE(w.sink.events.empty());
}

TEST(Oms, PoolFullIsAnErrorAndSinkFullLeavesNoOrder) {
  const FixedClock clock;
  RecordingSink sink;
  Oms oms(sink, clock, 1);
  sink.full = true;
  EXPECT_EQ(oms.create(order_of(1)).error().code, ErrorCode::kCapacityExceeded);
  EXPECT_EQ(oms.size(), 0U);
  sink.full = false;
  ASSERT_TRUE(oms.create(order_of(1)));
  OrderDetails second = order_of(1);
  ASSERT_TRUE(second.client_order_id.assign("client-2"));
  second.id.bytes.fill(2);  // one id is one order
  EXPECT_EQ(oms.create(second).error().code, ErrorCode::kCapacityExceeded);
}

TEST(Oms, FillsAddUpWhicheverEventTheBrokerUpdateCameAs) {
  Walked w;
  walk_to_open(w, 10);
  const Price px = Price::from_units(10'000);
  EXPECT_FALSE(
      w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 0, .fill_price = px}));  // no shares: garbage
  EXPECT_FALSE(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = -1, .fill_price = px}));
  EXPECT_EQ(w.oms.illegal_transitions(), 0U);
  EXPECT_EQ(w.oms.apply(w.handle, E::kFill, {.fill_qty = 3, .fill_price = px}), kPartiallyFilled);
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 3, .fill_price = px}), kPartiallyFilled);
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 4, .fill_price = px}), kFilled);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 10);
  EXPECT_EQ(w.oms.order(w.handle).broker_order_id.view(), "B1");
  EXPECT_EQ(w.oms.recon_mismatches(), 0U);
}

TEST(Oms, AFillRacingACancelOrModifyIsAccepted) {
  const Price px = Price::from_units(10'000);
  Walked a;
  walk_to_open(a, 10);
  ASSERT_TRUE(a.oms.apply(a.handle, E::kCancelRequest));
  EXPECT_EQ(a.oms.apply(a.handle, E::kPartialFill, {.fill_qty = 4, .fill_price = px}), kPartiallyFilled);
  ASSERT_TRUE(a.oms.apply(a.handle, E::kCancelRequest));
  EXPECT_EQ(a.oms.apply(a.handle, E::kFill, {.fill_qty = 6, .fill_price = px}), kFilled);
  EXPECT_EQ(a.oms.recon_mismatches(), 0U);

  Walked b;
  walk_to_open(b, 10);
  ASSERT_TRUE(b.oms.apply(b.handle, E::kModifyRequest));
  EXPECT_EQ(b.oms.apply(b.handle, E::kPartialFill, {.fill_qty = 4, .fill_price = px}), kPartiallyFilled);
  ASSERT_TRUE(b.oms.apply(b.handle, E::kModifyRequest));
  // An order that has traded goes back to PARTIALLY_FILLED, never OPEN (ADR-029, amended again).
  EXPECT_EQ(b.oms.apply(b.handle, E::kModifyReject), kPartiallyFilled);
  EXPECT_EQ(b.oms.order(b.handle).filled_qty, 4);
  ASSERT_TRUE(b.oms.apply(b.handle, E::kCancelRequest));
  // A refused cancel returns an order that has traded to PARTIALLY_FILLED, whatever it was asked from.
  EXPECT_EQ(b.oms.apply(b.handle, E::kCancelReject), kPartiallyFilled);
}

TEST(Oms, BrokerInitiatedEndsKeepFilledQty) {
  const Price px = Price::from_units(10'000);
  Walked a;
  walk_to_open(a, 10);
  ASSERT_TRUE(a.oms.apply(a.handle, E::kPartialFill, {.fill_qty = 4, .fill_price = px}));
  EXPECT_EQ(a.oms.apply(a.handle, E::kBrokerCancel, {.reason_code = "IOC_REMAINDER"}), kCancelled);
  EXPECT_EQ(a.oms.order(a.handle).filled_qty, 4);

  Walked b;
  walk_to_open(b, 10);
  EXPECT_EQ(b.oms.apply(b.handle, E::kBrokerReject, {.reason_code = "RMS"}), kBrokerRejected);
}

TEST(Oms, ALateFillOnATerminalOrderIsRecordedAndRaisesAMismatch) {
  const Price px = Price::from_units(10'000);
  Walked w;
  walk_to_open(w, 10);
  ASSERT_TRUE(w.oms.apply(w.handle, E::kBrokerCancel));
  const std::size_t before = w.sink.events.size();
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 2, .fill_price = px}), kCancelled);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 2);
  EXPECT_EQ(w.oms.recon_mismatches(), 1U);
  ASSERT_EQ(w.sink.events.size(), before + 1);
  EXPECT_EQ(w.sink.events.back().reason_code.view(), kReconMismatch);
  EXPECT_EQ(w.sink.events.back().from, kCancelled);
  EXPECT_EQ(w.sink.events.back().to, kCancelled);
  EXPECT_EQ(w.sink.events.back().fill_qty, 2);
}

TEST(Oms, AnOverfillIsRecordedInFullButCappedOnTheOrder) {
  const Price px = Price::from_units(10'000);
  Walked w;
  walk_to_open(w, 10);
  EXPECT_EQ(w.oms.apply(w.handle, E::kFill, {.fill_qty = 15, .fill_price = px}), kFilled);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 10);  // the column's CHECK; the event keeps the real number
  EXPECT_EQ(w.sink.events.back().fill_qty, 15);
  EXPECT_EQ(w.sink.events.back().reason_code.view(), kReconMismatch);
  EXPECT_EQ(w.oms.apply(w.handle, E::kFill, {.fill_qty = 1, .fill_price = px}),
            kFilled);  // and again, after FILLED
  EXPECT_EQ(w.oms.recon_mismatches(), 2U);
}

TEST(Oms, AFillInAStateWithNoFillTransitionKeepsTheStatus) {
  const Price px = Price::from_units(10'000);
  Walked w;
  w.handle = w.oms.create(order_of(10)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kSend));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kAckTimeout));
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 2, .fill_price = px}), kUnknown);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 2);
  EXPECT_EQ(w.oms.recon_mismatches(), 1U);
  EXPECT_EQ(w.oms.illegal_transitions(), 0U);
}

TEST(Oms, AFillCanBeatTheAckAndTheLateAckIsARecordedNoOp) {
  const Price px = Price::from_units(10'000);
  Walked w;
  w.handle = w.oms.create(order_of(10)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kSend));
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 4, .fill_price = px}), kPartiallyFilled);
  const std::size_t before = w.sink.events.size();
  EXPECT_EQ(w.oms.apply(w.handle, E::kBrokerAck, {.broker_order_id = "B1"}), kPartiallyFilled);
  ASSERT_EQ(w.sink.events.size(), before + 1);
  EXPECT_EQ(w.sink.events.back().reason_code.view(), kLateAck);
  EXPECT_EQ(w.sink.events.back().from, kPartiallyFilled);
  EXPECT_EQ(w.sink.events.back().to, kPartiallyFilled);
  EXPECT_EQ(w.oms.order(w.handle).broker_order_id.view(), "B1");  // the ack's one contribution
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 4);
  EXPECT_EQ(w.oms.recon_mismatches(), 0U);
  EXPECT_EQ(w.oms.illegal_transitions(), 0U);
}

TEST(Oms, ACompleteFillOrCancelBeforeTheAckAlsoTakesALateAck) {
  const Price px = Price::from_units(10'000);
  Walked filled;
  filled.handle = filled.oms.create(order_of(10)).value();
  ASSERT_TRUE(filled.oms.apply(filled.handle, E::kRiskApprove));
  ASSERT_TRUE(filled.oms.apply(filled.handle, E::kSend));
  EXPECT_EQ(filled.oms.apply(filled.handle, E::kFill, {.fill_qty = 10, .fill_price = px}), kFilled);
  EXPECT_EQ(filled.oms.apply(filled.handle, E::kBrokerAck), kFilled);
  EXPECT_EQ(filled.oms.recon_mismatches(), 0U);
  EXPECT_EQ(filled.oms.illegal_transitions(), 0U);

  Walked cancelled;
  cancelled.handle = cancelled.oms.create(order_of(10)).value();
  ASSERT_TRUE(cancelled.oms.apply(cancelled.handle, E::kRiskApprove));
  ASSERT_TRUE(cancelled.oms.apply(cancelled.handle, E::kSend));
  EXPECT_EQ(cancelled.oms.apply(cancelled.handle, E::kBrokerCancel, {.reason_code = "IOC"}), kCancelled);
  EXPECT_EQ(cancelled.oms.apply(cancelled.handle, E::kBrokerAck), kCancelled);
  EXPECT_EQ(cancelled.oms.recon_mismatches(), 0U);
  EXPECT_EQ(cancelled.oms.illegal_transitions(), 0U);
}

TEST(Oms, AnAckOnAnOpenOrderIsStillIllegal) {
  Walked w;
  walk_to_open(w, 10);  // it has had its ack
  EXPECT_EQ(w.oms.apply(w.handle, E::kBrokerAck).error().code, ErrorCode::kIllegalTransition);
}

TEST(OmsIntake, TheSameRequestReturnsTheExistingOrderAndRecordsNothing) {
  Walked w;
  const auto first = w.oms.intake(order_of(10));
  ASSERT_TRUE(first.has_value());
  EXPECT_FALSE(first->existing);
  const std::size_t events = w.sink.events.size();
  OrderDetails again = order_of(10);
  again.id.bytes.fill(9);  // a retry gets a new engine id and a new timestamp; those aren't the request
  again.created_at = 123;
  const auto second = w.oms.intake(again);
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(second->existing);
  EXPECT_EQ(second->handle, first->handle);
  EXPECT_EQ(w.sink.events.size(), events);
  EXPECT_EQ(w.oms.size(), 1U);
}

TEST(OmsIntake, ADifferentBodyIsOrderDup) {
  Walked w;
  ASSERT_TRUE(w.oms.intake(order_of(10)).has_value());
  const std::size_t events = w.sink.events.size();
  const auto changed = [](auto&& edit) {
    OrderDetails d = order_of(10);
    edit(d);
    return d;
  };
  for (const OrderDetails& d :
       {changed([](OrderDetails& o) { o.qty = 11; }), changed([](OrderDetails& o) { o.side = Side::kSell; }),
        changed([](OrderDetails& o) { o.price = Price::from_units(1); }),
        changed([](OrderDetails& o) { o.instrument_id = 7; }),
        changed([](OrderDetails& o) { o.is_paper = kLiveOrder; })}) {
    const auto dup = w.oms.intake(d);
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(dup.error().code, ErrorCode::kOrderDup);
  }
  EXPECT_EQ(w.sink.events.size(), events);
  EXPECT_EQ(w.oms.size(), 1U);
}

// The protective legs are part of the request (D-58): a resend that adds, drops or moves one isn't the same
// order, and answering it with the existing one would tell the caller a stop is there that isn't.
TEST(OmsIntake, ADifferentBracketIsOrderDup) {
  const Bracket legs{.stop_trigger = Price::from_units(970'000),
                     .stop_price = Price::from_units(965'000),
                     .target_price = Price::from_units(1'040'000)};
  const auto with = [](const std::optional<Bracket>& bracket) {
    OrderDetails d = order_of(10);
    d.bracket = bracket;
    return d;
  };
  const auto expect_dup = [](Oms& oms, const OrderDetails& d) {
    const auto dup = oms.intake(d);
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(dup.error().code, ErrorCode::kOrderDup);
  };

  Walked plain;
  ASSERT_TRUE(plain.oms.intake(with(std::nullopt)).has_value());
  {
    SCOPED_TRACE("added");
    expect_dup(plain.oms, with(legs));
  }

  Walked w;
  const auto first = w.oms.intake(with(legs));
  ASSERT_TRUE(first.has_value());
  const std::size_t events = w.sink.events.size();
  {
    SCOPED_TRACE("removed");
    expect_dup(w.oms, with(std::nullopt));
  }
  Bracket edited = legs;
  edited.stop_trigger = Price::from_units(975'000);
  {
    SCOPED_TRACE("stop_trigger");
    expect_dup(w.oms, with(edited));
  }
  for (const std::optional<Price>& other :
       {std::optional<Price>{}, std::optional{Price::from_units(960'000)}}) {
    SCOPED_TRACE(other.has_value() ? "changed" : "dropped");
    edited = legs;
    edited.stop_price = other;
    {
      SCOPED_TRACE("stop_price");
      expect_dup(w.oms, with(edited));
    }
    edited = legs;
    edited.target_price = other;
    {
      SCOPED_TRACE("target_price");
      expect_dup(w.oms, with(edited));
    }
  }

  const auto again = w.oms.intake(with(legs));  // the same bracket is still a retry
  ASSERT_TRUE(again.has_value());
  EXPECT_TRUE(again->existing);
  EXPECT_EQ(again->handle, first->handle);
  EXPECT_EQ(w.sink.events.size(), events);
  EXPECT_EQ(w.oms.size(), 1U);
}

// Which fields of two orders differ, in declaration order. It names every field, so it stops compiling when
// OrderDetails gets a new one: add it here, and to the cases of the test below.
std::vector<bool> differing_fields(const OrderDetails& a, const OrderDetails& b) {
  const auto fields = [](const OrderDetails& d) {
    const auto& [id, parent_id, client_order_id, account_id, user_id, strategy_id, source, instrument_id,
                 side, qty, order_type, product, validity, price, trigger_price, market_protection_millipct,
                 tag, is_paper, created_at, slice, slice_parent, bracket] = d;
    return std::tie(id, parent_id, client_order_id, account_id, user_id, strategy_id, source, instrument_id,
                    side, qty, order_type, product, validity, price, trigger_price,
                    market_protection_millipct, tag, is_paper, created_at, slice, slice_parent, bracket);
  };
  return std::apply(
      [&](const auto&... x) {
        return std::apply([&](const auto&... y) { return std::vector<bool>{!(x == y)...}; }, fields(b));
      },
      fields(a));
}

class OneId final : public IOrderIdSource {
 public:
  [[nodiscard]] Uuid next() noexcept override { return {}; }
};

// An order with every optional field set, so a case can change a value or drop it.
OrderDetails full_order() {
  OrderDetails d = order_of(10);
  d.parent_id = Uuid{};
  d.strategy_id = Uuid{};
  d.trigger_price = Price::from_units(990'000);
  d.market_protection_millipct = 2'000;
  d.slice_parent = SliceParent{.qty = 100};
  EXPECT_TRUE(d.slice_parent->client_order_id.assign("parent-1"));
  d.bracket = Bracket{.stop_trigger = Price::from_units(970'000),
                      .stop_price = Price::from_units(965'000),
                      .target_price = Price::from_units(1'040'000)};
  return d;
}

// NOLINTBEGIN(bugprone-unchecked-optional-access): full_order sets every optional
TEST(SameRequest, EveryFieldButTheIdTheCreationTimeAndTheSliceIntentCounts) {
  using Edit = void (*)(OrderDetails&);
  const OrderDetails base = full_order();
  ASSERT_TRUE(same_request(base, base));
  std::vector<bool> covered(differing_fields(base, base).size(), false);
  const auto expect = [&](const char* name, Edit edit, bool same) {
    SCOPED_TRACE(name);
    OrderDetails other = base;
    edit(other);
    EXPECT_EQ(same_request(base, other), same);
    EXPECT_EQ(same_request(other, base), same);
    EXPECT_TRUE(same_request(other, other));
    const std::vector<bool> differ = differing_fields(base, other);
    EXPECT_EQ(std::ranges::count(differ, true), 1);  // the case changes one field and no other
    std::ranges::transform(covered, differ, covered.begin(), std::logical_or{});
  };
  const std::vector<std::pair<const char*, Edit>> part_of_the_request{
      {"parent_id", [](OrderDetails& o) { o.parent_id->bytes.fill(9); }},
      {"parent_id dropped", [](OrderDetails& o) { o.parent_id.reset(); }},
      {"client_order_id", [](OrderDetails& o) { EXPECT_TRUE(o.client_order_id.assign("client-2")); }},
      {"account_id", [](OrderDetails& o) { o.account_id.bytes.fill(9); }},
      {"user_id", [](OrderDetails& o) { o.user_id.bytes.fill(9); }},
      {"strategy_id", [](OrderDetails& o) { o.strategy_id->bytes.fill(9); }},
      {"strategy_id dropped", [](OrderDetails& o) { o.strategy_id.reset(); }},
      {"source", [](OrderDetails& o) { o.source = Source::kStrategy; }},
      {"instrument_id", [](OrderDetails& o) { o.instrument_id = 7; }},
      {"side", [](OrderDetails& o) { o.side = Side::kSell; }},
      {"qty", [](OrderDetails& o) { o.qty = 11; }},
      {"order_type", [](OrderDetails& o) { o.order_type = OrderType::kSl; }},
      {"product", [](OrderDetails& o) { o.product = Product::kNrml; }},
      {"validity", [](OrderDetails& o) { o.validity = Validity::kIoc; }},
      {"price", [](OrderDetails& o) { o.price = Price::from_units(1); }},
      {"price dropped", [](OrderDetails& o) { o.price.reset(); }},
      {"trigger_price", [](OrderDetails& o) { o.trigger_price = Price::from_units(1); }},
      {"trigger_price dropped", [](OrderDetails& o) { o.trigger_price.reset(); }},
      {"market_protection", [](OrderDetails& o) { o.market_protection_millipct = 1; }},
      {"market_protection dropped", [](OrderDetails& o) { o.market_protection_millipct.reset(); }},
      {"tag", [](OrderDetails& o) { EXPECT_TRUE(o.tag.assign("other")); }},
      {"is_paper", [](OrderDetails& o) { o.is_paper = kLiveOrder; }},
      {"slice_parent id", [](OrderDetails& o) { o.slice_parent->id.bytes.fill(9); }},
      {"slice_parent qty", [](OrderDetails& o) { o.slice_parent->qty = 1; }},
      {"slice_parent client_order_id",
       [](OrderDetails& o) { EXPECT_TRUE(o.slice_parent->client_order_id.assign("parent-2")); }},
      {"slice_parent dropped", [](OrderDetails& o) { o.slice_parent.reset(); }},
      {"bracket stop_trigger", [](OrderDetails& o) { o.bracket->stop_trigger = Price::from_units(1); }},
      {"bracket stop_price", [](OrderDetails& o) { o.bracket->stop_price = Price::from_units(1); }},
      {"bracket target_price", [](OrderDetails& o) { o.bracket->target_price = Price::from_units(1); }},
      {"bracket dropped", [](OrderDetails& o) { o.bracket.reset(); }},
  };
  for (const auto& [name, edit] : part_of_the_request) {
    expect(name, edit, false);
  }
  // A retry gets a new engine id and time, and the slicer's intent is the engine's own.
  expect("id", [](OrderDetails& o) { o.id.bytes.fill(9); }, true);
  expect("created_at", [](OrderDetails& o) { o.created_at = 123; }, true);
  expect(
      "slice",
      [](OrderDetails& o) {
        OneId ids;
        std::vector<OrderDetails> child(1, order_of(1));
        ASSERT_EQ(FreezeSlicer::slice(order_of(1), 1, ids, child), 1U);
        o.slice = child[0].slice;  // only the slicer can make one
      },
      true);
  EXPECT_EQ(std::ranges::count(covered, false), 0);  // and every field had its case
}
// NOLINTEND(bugprone-unchecked-optional-access)

// FixedString compares by text: what an earlier, longer value left behind it doesn't make a request differ.
TEST(SameRequest, LeftoverBytesInAFixedStringDontCount) {
  const OrderDetails base = order_of(10);
  OrderDetails other = base;
  ASSERT_TRUE(other.client_order_id.assign("a-much-longer-client-order-id"));
  ASSERT_TRUE(other.client_order_id.assign(base.client_order_id.view()));
  ASSERT_TRUE(other.tag.assign("a-much-longer-tag"));
  ASSERT_TRUE(other.tag.assign(base.tag.view()));
  EXPECT_TRUE(same_request(base, other));
}

// Each bracket price is stored as numeric(18,4), like price and trigger_price.
TEST(OmsIntake, ABracketPriceThatCantBeStoredIsRefused) {
  constexpr std::int64_t kPast = 1'000'000'000'000'000'000;  // 10^14 rupees: one unit past the column
  const Bracket legs{.stop_trigger = Price::from_units(970'000),
                     .stop_price = Price::from_units(965'000),
                     .target_price = Price::from_units(1'040'000)};
  const auto intake = [](const Bracket& bracket) {
    Walked w;
    OrderDetails d = order_of(10);
    d.bracket = bracket;
    const auto taken = w.oms.intake(d);
    EXPECT_EQ(w.sink.events.size(), taken.has_value() ? 1U : 0U);
    return taken.has_value() ? std::nullopt : std::optional{taken.error().code};
  };
  const std::vector<std::pair<const char*, void (*)(Bracket&, Price)>> prices{
      {"stop_trigger", [](Bracket& b, Price p) { b.stop_trigger = p; }},
      {"stop_price", [](Bracket& b, Price p) { b.stop_price = p; }},
      {"target_price", [](Bracket& b, Price p) { b.target_price = p; }},
  };
  for (const auto& [name, set] : prices) {
    SCOPED_TRACE(name);
    for (const std::int64_t sign : {1, -1}) {
      Bracket b = legs;
      set(b, Price::from_units(sign * (kPast - 1)));
      EXPECT_EQ(intake(b), std::nullopt);
      set(b, Price::from_units(sign * kPast));
      EXPECT_EQ(intake(b), ErrorCode::kInvalidArgument);
    }
  }
}

TEST(OmsIntake, ARestoredOrderIsADuplicateToo) {
  Walked w;
  RecoveredOrder r{.details = order_of(10)};
  r.status = kOpen;
  r.seq = 3;
  const auto h = w.oms.restore(r);
  ASSERT_TRUE(h.has_value());
  const auto again = w.oms.intake(order_of(10));
  ASSERT_TRUE(again.has_value());
  EXPECT_TRUE(again->existing);
  EXPECT_EQ(again->handle, *h);
}

// The bracket survives the restart as part of the request: the same one is the existing order, and any other
// is ORDER_DUP, so a caller is never told that a stop it changed is in place.
TEST(OmsIntake, ARestoredBracketedOrderIsTheSameRequestOnlyWithTheSameBracket) {
  const auto with = [](const std::optional<Bracket>& bracket) {
    OrderDetails d = order_of(10);
    d.bracket = bracket;
    return d;
  };
  const Price other = Price::from_units(960'000);
  const Bracket legs{.stop_trigger = Price::from_units(970'000),
                     .stop_price = Price::from_units(965'000),
                     .target_price = Price::from_units(1'040'000)};
  Bracket trigger = legs;
  trigger.stop_trigger = other;
  Bracket stop = legs;
  stop.stop_price = other;
  Bracket target = legs;
  target.target_price = other;
  Bracket no_stop_price = legs;
  no_stop_price.stop_price.reset();
  Bracket no_target = legs;
  no_target.target_price.reset();
  const std::vector<std::pair<const char*, std::optional<Bracket>>> brackets{
      {"none", std::nullopt},        {"all three", legs},      {"stop_trigger", trigger},
      {"stop_price", stop},          {"target_price", target}, {"no stop_price", no_stop_price},
      {"no target_price", no_target}};
  // Each restored in turn, and every one of them asked for again.
  for (const auto& [restored_name, restored] : brackets) {
    SCOPED_TRACE(std::string("restored: ") + restored_name);
    Walked w;
    const auto h = w.oms.restore({.details = with(restored), .status = kOpen, .seq = 3});
    ASSERT_TRUE(h.has_value());
    for (const auto& [asked_name, asked] : brackets) {
      SCOPED_TRACE(std::string("asked: ") + asked_name);
      OrderDetails retry = with(asked);
      retry.id.bytes.fill(9);
      retry.created_at = 123;
      const auto taken = w.oms.intake(retry);
      if (&asked_name == &restored_name) {
        ASSERT_TRUE(taken.has_value());
        EXPECT_TRUE(taken->existing);
        EXPECT_EQ(taken->handle, *h);
      } else {
        ASSERT_FALSE(taken.has_value());
        EXPECT_EQ(taken.error().code, ErrorCode::kOrderDup);
      }
    }
    EXPECT_TRUE(w.sink.events.empty());
    EXPECT_EQ(w.oms.size(), 1U);
  }
}

TEST(OmsIntake, ManyClientIdsDontCollideInTheIndex) {
  const FixedClock clock;
  RecordingSink sink;
  Oms oms(sink, clock, 64);
  for (int i = 0; i < 64; ++i) {
    OrderDetails d = order_of(1);
    ASSERT_TRUE(d.client_order_id.assign("client-" + std::to_string(i)));
    d.id.bytes[1] = static_cast<std::uint8_t>(i + 2);  // one id is one order
    const auto taken = oms.intake(d);
    ASSERT_TRUE(taken.has_value());
    EXPECT_FALSE(taken->existing);
    EXPECT_TRUE(oms.intake(d).value_or(Intake{}).existing);
  }
}

TEST(OmsRefuse, OnlyAnUnsentOrderEndsRejected) {
  Walked w;
  w.handle = w.oms.create(order_of(10)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  w.oms.refuse(w.oms.order(w.handle).details.id);
  EXPECT_EQ(w.oms.order(w.handle).status, kRiskRejected);
  EXPECT_FALSE(w.oms.can_send(w.handle));

  Walked live;
  walk_to_open(live, 10);
  live.oms.refuse(live.oms.order(live.handle).details.id);
  EXPECT_EQ(live.oms.order(live.handle).status, kOpen);  // it's at the broker: facts still matter
  EXPECT_EQ(live.oms.refused_by_storage(), 1U);
}

TEST(Oms, AZeroPriceFillIsStillAFillAndRaisesAMismatch) {
  Walked w;
  walk_to_open(w, 10);
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, {.fill_qty = 2}), kPartiallyFilled);
  EXPECT_EQ(w.oms.recon_mismatches(), 1U);
}

TEST(Oms, AFullSinkRefusesAFillSoTheCallerRetries) {
  Walked w;
  walk_to_open(w, 10);
  w.sink.full = true;
  const EventDetails fill{.fill_qty = 2, .fill_price = Price::from_units(10'000)};
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, fill).error().code, ErrorCode::kCapacityExceeded);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 0);
  EXPECT_EQ(w.oms.recon_mismatches(), 0U);
  w.sink.full = false;
  EXPECT_EQ(w.oms.apply(w.handle, E::kPartialFill, fill), kPartiallyFilled);
}

TEST(Oms, UnknownIsNeverSentAgain) {
  Walked w;
  w.handle = w.oms.create(order_of(1)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kSend));
  EXPECT_EQ(w.oms.apply(w.handle, E::kAckTimeout), kUnknown);
  EXPECT_EQ(w.oms.apply(w.handle, E::kSend).error().code, ErrorCode::kIllegalTransition);
  EXPECT_EQ(w.oms.illegal_transitions(), 1U);
  EXPECT_EQ(w.oms.apply(w.handle, E::kReconcilePartial, {.broker_filled_qty = 2}).error().code,
            ErrorCode::kInvalidArgument);  // more than the order
  EXPECT_EQ(w.oms.apply(w.handle, E::kReconcileFilled), kFilled);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 1);
}

TEST(Oms, ARestoredOrderContinuesItsSeqAndIsNeverSent) {
  Walked w;
  RecoveredOrder r{.details = order_of(5)};
  r.status = kApproved;
  r.seq = 2;
  const auto handle = w.oms.restore(r);
  ASSERT_TRUE(handle);
  EXPECT_TRUE(w.sink.events.empty());  // restoring records nothing
  EXPECT_TRUE(w.oms.order(*handle).needs_reconcile);
  // The SENT event may have been lost in the crash, so the broker may already have this order.
  EXPECT_EQ(w.oms.apply(*handle, E::kSend).error().code, ErrorCode::kIllegalTransition);

  RecoveredOrder open = r;
  open.status = kOpen;
  open.seq = 4;
  open.filled_qty = 1;
  open.broker_order_id = "B9";
  const auto h2 = w.oms.restore(open);
  ASSERT_TRUE(h2);
  EXPECT_EQ(w.oms.apply(*h2, E::kModifyRequest).error().code, ErrorCode::kIllegalTransition);
  ASSERT_TRUE(w.oms.confirm_reconciled(*h2));
  EXPECT_EQ(w.oms.apply(*h2, E::kModifyRequest), kModifyPending);
  // It has a fill, so the answer returns it to PARTIALLY_FILLED, not OPEN (ADR-029, amended again).
  EXPECT_EQ(w.oms.apply(*h2, E::kModifyConfirm), kPartiallyFilled);
  EXPECT_EQ(w.oms.apply(*h2, E::kFill, {.fill_qty = 4, .fill_price = Price::from_units(10'000)}), kFilled);
  EXPECT_EQ(w.sink.events.back().seq, 7);
  EXPECT_EQ(w.oms.order(*h2).broker_order_id.view(), "B9");

  RecoveredOrder terminal = r;
  terminal.status = kFilled;
  EXPECT_FALSE(w.oms.restore(terminal));
}

TEST(Oms, NothingIsSentWhileEventsArentReachingStorage) {
  Walked w;
  w.handle = w.oms.create(order_of(1)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  w.sink.is_healthy = false;
  EXPECT_EQ(w.oms.apply(w.handle, E::kSend).error().code, ErrorCode::kOrderLogUnavailable);
  EXPECT_EQ(w.oms.order(w.handle).status, kApproved);
  EXPECT_EQ(w.oms.illegal_transitions(), 0U);
  w.sink.is_healthy = true;
  EXPECT_EQ(w.oms.apply(w.handle, E::kSend), kSent);
}

TEST(Oms, ReconcileCancelledTakesTheBrokersFilledQty) {
  Walked w;
  w.handle = w.oms.create(order_of(5)).value();
  ASSERT_TRUE(w.oms.apply(w.handle, E::kRiskApprove));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kSend));
  ASSERT_TRUE(w.oms.apply(w.handle, E::kAckTimeout));
  EXPECT_FALSE(w.oms.apply(w.handle, E::kReconcileCancelled, {.broker_filled_qty = 5}));  // that's FILLED
  EXPECT_EQ(w.oms.apply(w.handle, E::kReconcileCancelled, {.broker_filled_qty = 2}), kCancelled);
  EXPECT_EQ(w.oms.order(w.handle).filled_qty, 2);
}

TEST(Oms, RejectionsNeedAReasonAndPricesMustFitTheColumn) {
  Walked w;
  w.handle = w.oms.create(order_of(1)).value();
  EXPECT_FALSE(w.oms.apply(w.handle, E::kRiskReject));
  EXPECT_EQ(w.oms.apply(w.handle, E::kRiskReject, {.reason_code = "R-KILL"}), kRiskRejected);
  OrderDetails huge = order_of(1);
  huge.price = Price::from_units(1'000'000'000'000'000'000);
  EXPECT_FALSE(w.oms.create(huge));
  OrderDetails negative = order_of(1);
  negative.market_protection_millipct = -500;
  EXPECT_FALSE(w.oms.create(negative));
}

TEST(Uuid, RoundTrips) {
  const std::string text = "0190a3b4-7c2d-7e11-8f00-aabbccddeeff";
  const auto id = Uuid::parse(text);
  ASSERT_TRUE(id.has_value());
  if (id.has_value()) {
    EXPECT_EQ(id->to_string(), text);
  }
  EXPECT_FALSE(Uuid::parse("not-a-uuid").has_value());
  EXPECT_FALSE(Uuid::parse("0190a3b4-7c2d-7e11-8f00-aabbccddeefg").has_value());
  EXPECT_FALSE(Uuid::parse("0190a3b4x7c2d-7e11-8f00-aabbccddeeff").has_value());
}

}  // namespace
}  // namespace vyuha::oms
