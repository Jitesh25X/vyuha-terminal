// RiskGate::evaluate_modify (M2.5c1, D-59): the chain on the order as it would be after the modify, with the
// direction judged on the change; and ApprovedModify's own guarantees (invariant 1).

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>  // rapidcheck's headers use std::exception_ptr without including it
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "desk_fixture.h"
#include "scope_desk.h"
#include "vyuha/oms/order_router.h"
#include "vyuha/risk/approved_modify.h"
#include "vyuha/risk/risk_gate.h"
#include "vyuha/sim/sim_broker.h"

// NOLINTBEGIN(bugprone-unchecked-optional-access): every test does ASSERT_TRUE(has_value()) first
namespace vyuha::risk {
namespace {

// Invariant 1 by type, as for ApprovedOrder. tests/compile_fail.cc checks the same from the outside.
static_assert(!std::is_default_constructible_v<ApprovedModify>);
static_assert(!std::is_constructible_v<ApprovedModify, const oms::OrderDetails&>);
static_assert(!std::is_constructible_v<ApprovedModify, const oms::OrderDetails&, const GateStamp&>);
static_assert(!std::is_constructible_v<ApprovedModify, const oms::OrderDetails&, const oms::FixedString<40>&,
                                       const ModifyRequest&, const GateStamp&>);
static_assert(!std::is_copy_constructible_v<ApprovedModify>);
static_assert(!std::is_copy_assignable_v<ApprovedModify>);
static_assert(std::is_final_v<ApprovedModify>);
static_assert(!std::is_aggregate_v<ApprovedModify>);
static_assert(std::is_nothrow_move_constructible_v<ApprovedModify>);
static_assert(!std::is_trivially_copyable_v<ApprovedModify>);  // so std::bit_cast can't make one
// A sender's modify takes the gate's approval and nothing else.
template <typename T>
concept Modifiable = requires(oms::IOrderSender& s, const T& t) { s.modify(t); };
static_assert(Modifiable<ApprovedModify>);
static_assert(!Modifiable<oms::Order>);
static_assert(!Modifiable<oms::OrderDetails>);
static_assert(!Modifiable<ModifyRequest>);
// And so does the router's.
template <typename T>
concept RouterModifiable =
    requires(oms::OrderRouter& r, T t) { r.modify(oms::OrderHandle{0}, std::move(t)); };
static_assert(RouterModifiable<ApprovedModify>);
static_assert(!RouterModifiable<ModifyRequest>);
static_assert(!RouterModifiable<oms::OrderDetails>);

using oms::OrderStatus;

// The desk with every rule, where the order from buy()/sell() passes: a modify test then changes one thing.
struct ModDesk : ScopeDesk {
  RiskGate gate{RiskGate::create(chain, clock).value()};

  // The order as the OMS has it once acked, with its own quantity in the book's working total (M2.6).
  oms::Order working(const OrderDetails& details, OrderStatus status = OrderStatus::kOpen,
                     std::int32_t filled = 0) {
    oms::Order o{.details = details};
    o.status = status;
    o.filled_qty = filled;
    EXPECT_TRUE(o.broker_order_id.assign("B1"));
    EXPECT_TRUE(sb.add_working(who(), details.instrument_id, details.side, details.qty - filled));
    return o;
  }
  // The order as the OMS has it, but NOT in the book's working totals: nothing feeds them until M2.6, so this
  // is what the gate sees today (D-59, review of M2.5c1).
  static oms::Order unseeded(const OrderDetails& details, OrderStatus status = OrderStatus::kOpen,
                             std::int32_t filled = 0) {
    oms::Order o{.details = details};
    o.status = status;
    o.filled_qty = filled;
    EXPECT_TRUE(o.broker_order_id.assign("B1"));
    return o;
  }
  [[nodiscard]] ModifyDecision modify(const oms::Order& order, const ModifyRequest& request) {
    return gate.evaluate_modify(ctx, order, request);
  }
  static void expect_refused(const ModifyDecision& d, RuleCode code) {
    ASSERT_TRUE(d.rejection.has_value());
    EXPECT_EQ(d.rejection->code, code) << code_text(d.rejection->code);
    EXPECT_FALSE(d.approved.has_value());
  }
  // Every limit refuses any opening order, so what passes can only have been judged reducing.
  void close_every_door() {
    for (const LimitKey key : {LimitKey::kMaxPositionLots}) {
      clear_limits(key);
      limit(key, 0);
    }
    clear_limits(LimitKey::kMaxOpenOrders);
    limit(LimitKey::kMaxOpenOrders, 0);
  }
};

// ---- direction, judged on the change ----

TEST(ModifyGate, AQtyIncreaseThatAddsToThePositionFacesRules14To22) {
  ModDesk d;
  d.clear_limits(LimitKey::kMaxPositionLots);
  d.limit(LimitKey::kMaxPositionLots, 15 * kFromScale);
  const oms::Order o = d.working(d.buy(10));
  const ModifyDecision refused = d.modify(o, {.qty = 20});
  ModDesk::expect_refused(refused, RuleCode::kPosition);
  d.clear_limits(LimitKey::kMaxPositionLots);
  d.limit(LimitKey::kMaxPositionLots, 100 * kFromScale);
  EXPECT_TRUE(d.modify(o, {.qty = 20}).approved.has_value());
}

TEST(ModifyGate, AQtyIncreaseOnAReducingOrderThatStaysReducingIsNeverBlockedByLimits) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));  // long 10
  d.close_every_door();
  const oms::Order o = d.working(d.sell(5));           // a close of half
  const ModifyDecision out = d.modify(o, {.qty = 8});  // still inside the position
  ASSERT_TRUE(out.approved.has_value()) << (out.rejection ? code_text(out.rejection->code) : "");
  EXPECT_EQ(out.approved->order().qty, 8);
  EXPECT_TRUE(d.sb.positions_loaded());
}

TEST(ModifyGate, AQtyIncreaseThatFlipsThePositionIsOpening) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));
  d.close_every_door();
  const oms::Order o = d.working(d.sell(5));
  // 10 long, 5 working to sell, 15 more: lands at -10, the other side of flat.
  ModDesk::expect_refused(d.modify(o, {.qty = 20}), RuleCode::kPosition);
  // Up to exactly flat is still a close.
  EXPECT_TRUE(d.modify(o, {.qty = 10}).approved.has_value());
}

TEST(ModifyGate, AQtyDecreaseIsAlwaysReducingEvenOnAnOpeningOrder) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));  // opening: nothing held
  d.close_every_door();
  ASSERT_TRUE(d.modify(o, {.qty = 4}).approved.has_value());
  // The same order raised is refused by the same limits.
  ModDesk::expect_refused(d.modify(o, {.qty = 11}), RuleCode::kPosition);
}

TEST(ModifyGate, APriceOnlyChangeOnAnOpeningOrderRerunsValueAndMarginAtTheNewPrice) {
  ModDesk d;
  d.refresh_margin(rupees(1'120).units());  // 10 x 100 x 1.1 = 1,100 fits; 10 x 104 x 1.1 = 1,144 does not
  const oms::Order o = d.working(d.live_order());
  ModDesk::expect_refused(d.modify(o, {.price = rupees(104)}), RuleCode::kMargin);
  EXPECT_TRUE(d.modify(o, {.price = rupees(101)}).approved.has_value());

  // Rule 11 at the new price, for any order.
  ModDesk v;
  v.clear_limits(LimitKey::kMaxOrderValue);
  v.limit(LimitKey::kMaxOrderValue, rupees(1'030).units());
  const oms::Order p = v.working(v.buy(10));
  ModDesk::expect_refused(v.modify(p, {.price = rupees(104)}), RuleCode::kOrderValue);
  EXPECT_TRUE(v.modify(p, {.price = rupees(102)}).approved.has_value());
}

TEST(ModifyGate, APriceOnlyChangeOnAnOpeningOrderFacesTheLimitsOnTheOrder) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.close_every_door();
  ModDesk::expect_refused(d.modify(o, {.price = rupees(101)}), RuleCode::kPosition);
}

TEST(ModifyGate, APriceOnlyChangeOnAReducingOrderSkipsRules14To22) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));
  const oms::Order o = d.working(d.sell(10));  // a stop-loss's worth: closes it all
  d.close_every_door();
  d.refresh_margin(1);  // no margin at all: a live opening order couldn't be taken
  const ModifyDecision out = d.modify(o, {.price = rupees(99)});
  ASSERT_TRUE(out.approved.has_value()) << (out.rejection ? code_text(out.rejection->code) : "");
}

TEST(ModifyGate, ACutTogetherWithAPriceChangeTakesThePriceRule) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.close_every_door();
  // Only a pure cut is exempt: with a new price the order is judged as itself.
  ModDesk::expect_refused(d.modify(o, {.qty = 5, .price = rupees(101)}), RuleCode::kPosition);
}

TEST(ModifyGate, WithPositionsNotLoadedEveryModifyIsOpening) {
  ModDesk d;
  d.sb.set_positions_loaded(false);
  const oms::Order o = oms::Order{.details = d.buy(10), .status = OrderStatus::kOpen};
  for (const ModifyRequest& request :
       {ModifyRequest{.qty = 4}, ModifyRequest{.price = rupees(101)}, ModifyRequest{.qty = 12}}) {
    const ModifyDecision out = d.modify(o, request);
    ModDesk::expect_refused(out, RuleCode::kPosition);
    EXPECT_EQ(reason_text(*out.rejection), "R-DATA-MISSING:positions");
  }
}

// ---- rules that don't apply, and rules that do ----

TEST(ModifyGate, RDupDoesNotApplyAndTheModifyLeavesNoDuplicateEntry) {
  ModDesk d;
  const oms::Order twelve = d.working(d.buy(12));
  ASSERT_TRUE(d.gate.evaluate(d.ctx, d.buy(10)).approved.has_value());  // a recent order of 10 at 100
  const std::size_t entries = d.ctx.dup.count;
  ASSERT_GT(entries, 0U);
  // Cut to 10: the result equals that recent order, and a new order of it would be R-DUP.
  EXPECT_EQ(d.gate.evaluate(d.ctx, d.buy(10)).rejection->code, RuleCode::kDup);
  const ModifyDecision out = d.modify(twelve, {.qty = 10});
  EXPECT_TRUE(out.approved.has_value());
  EXPECT_EQ(d.ctx.dup.count, entries + 0U);
}

TEST(ModifyGate, AModifyAddsNoOrderSoTheOpenOrdersLimitDoesntCountIt) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.clear_limits(LimitKey::kMaxOpenOrders);
  d.limit(LimitKey::kMaxOpenOrders, 0);
  ASSERT_TRUE(d.sb.add_open_orders(d.who(), 3));
  EXPECT_TRUE(d.modify(o, {.price = rupees(101)}).approved.has_value());
}

TEST(ModifyGate, ROpsTakesATokenOnlyOnApproval) {
  ModDesk d;
  d.ctx.accounts.find(kAccount)->ops_cap = 1;
  const oms::Order o = d.working(d.buy(10));
  // Refused by the value rule: no token used.
  d.clear_limits(LimitKey::kMaxOrderValue);
  d.limit(LimitKey::kMaxOrderValue, rupees(1'030).units());
  ModDesk::expect_refused(d.modify(o, {.price = rupees(104)}), RuleCode::kOrderValue);
  const ModifyDecision first = d.modify(o, {.price = rupees(102)});
  ASSERT_TRUE(first.approved.has_value());  // the one token was still there
  const ModifyDecision second = d.modify(o, {.price = rupees(101)});
  ModDesk::expect_refused(second, RuleCode::kOps);  // and now it is spent, for modifies and orders alike
  EXPECT_EQ(d.gate.evaluate(d.ctx, d.sell(1)).rejection->code, RuleCode::kOps);
}

TEST(ModifyGate, ShapeFatFingerAndFreezeCheckTheNewValues) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  ModDesk::expect_refused(d.modify(o, {.price = Price::from_units(1'000'250)}),
                          RuleCode::kOrderShape);                                      // off tick
  ModDesk::expect_refused(d.modify(o, {.price = rupees(110)}), RuleCode::kFatFinger);  // 10% from the LTP
  // A freeze quantity of 20 on the future: the largest order is 19.
  InstrumentRef fut = *d.instruments.find(kFuture);
  fut.freeze_qty = 20;
  ASSERT_TRUE(d.instruments.put(kFuture, fut));
  OrderDetails future_order = d.buy(10);
  future_order.instrument_id = kFuture;
  const oms::Order f = d.working(future_order);
  EXPECT_TRUE(d.modify(f, {.qty = 19}).approved.has_value());
  const ModifyDecision over = d.modify(f, {.qty = 25});
  ModDesk::expect_refused(over, RuleCode::kOrderShape);
  EXPECT_EQ(reason_text(*over.rejection), kFreezeExceededReason);
}

TEST(ModifyGate, ATriggerMoveIsCheckedForSideAndBand) {
  ModDesk d;
  OrderDetails stop = d.buy(10);
  stop.order_type = oms::OrderType::kSl;
  stop.trigger_price = rupees(101);
  stop.price = rupees(102);
  const oms::Order o = d.working(stop);
  EXPECT_TRUE(d.modify(o, {.price = rupees(103), .trigger = rupees(102)}).approved.has_value());
  const ModifyDecision wrong_side = d.modify(o, {.price = rupees(100), .trigger = rupees(99)});
  ModDesk::expect_refused(wrong_side, RuleCode::kFatFinger);
  EXPECT_EQ(reason_text(*wrong_side.rejection), kTriggerSideReason);
  const ModifyDecision far = d.modify(o, {.price = rupees(131), .trigger = rupees(130)});
  ModDesk::expect_refused(far, RuleCode::kFatFinger);
}

TEST(ModifyGate, AKillAndASessionThatsDownStillRefuse) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.ctx.kill.block(KillSwitch::Scope::kAccount, kAccount);
  ModDesk::expect_refused(d.modify(o, {.price = rupees(101)}),
                          RuleCode::kKill);  // a cut alone is exempt (D-59)
  d.ctx.kill.release(KillSwitch::Scope::kAccount, kAccount);
  ASSERT_TRUE(d.modify(o, {.qty = 4}).approved.has_value());
  d.ctx.accounts.find(kAccount)->session_connected = false;
  const oms::Order live = d.working(d.live_order());
  ModDesk::expect_refused(d.modify(live, {.qty = 4}), RuleCode::kSession);
}

TEST(ModifyGate, AnIncompleteGateRefusesALiveModify) {
  ModDesk d;
  const RiskGate partial = RiskGate::create(pre_trade_rules(), d.clock).value();
  const oms::Order live = d.working(d.live_order());
  const ModifyDecision out = partial.evaluate_modify(d.ctx, live, {.qty = 4});
  ModDesk::expect_refused(out, RuleCode::kLiveDisabled);
  const oms::Order paper = d.working(d.buy(10));
  EXPECT_TRUE(partial.evaluate_modify(d.ctx, paper, {.qty = 4}).approved.has_value());
}

// ---- the book doesn't count the order yet (M2.6 feeds working totals): judge on the order's own quantity
// ----

TEST(ModifyGate, ABookThatDoesntCountTheOrderStillSeesAPriceChangeOnAnOpeningOrderAsOpening) {
  ModDesk d;
  const oms::Order o = ModDesk::unseeded(d.buy(10));  // nothing held, nothing working: it opens
  d.close_every_door();
  ModDesk::expect_refused(d.modify(o, {.price = rupees(101)}), RuleCode::kPosition);
}

TEST(ModifyGate, ABookThatDoesntCountTheOrderStillCatchesAQtyIncreaseThatFlipsThePosition) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));  // long 10
  d.close_every_door();
  const oms::Order o = ModDesk::unseeded(d.sell(5));
  // Sell 5 to sell 14 lands at -4. Judged on the 9 added alone it would read +1: reducing.
  ModDesk::expect_refused(d.modify(o, {.qty = 14}), RuleCode::kPosition);
  EXPECT_TRUE(d.modify(o, {.qty = 10}).approved.has_value());  // exactly flat is still a close
  EXPECT_TRUE(d.modify(o, {.qty = 8}).approved.has_value());
}

TEST(ModifyGate, ABookThatDoesntCountTheOrderJudgesAPartlyFilledOrdersRemainder) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));
  d.fill(Side::kSell, 4, rupees(100));  // the 4 already sold: long 6
  d.close_every_door();
  const oms::Order o = ModDesk::unseeded(d.sell(10), OrderStatus::kPartiallyFilled, 4);  // 6 left to sell
  EXPECT_TRUE(d.modify(o, {.price = rupees(99)}).approved.has_value());                  // closes exactly
  EXPECT_TRUE(d.modify(o, {.qty = 10, .price = rupees(99)}).approved.has_value());
  ModDesk::expect_refused(d.modify(o, {.qty = 11}), RuleCode::kPosition);  // 7 left against 6 held: a flip
}

TEST(ModifyGate, ACutIsReducingWhetherOrNotTheBookCountsTheOrder) {
  ModDesk d;
  const oms::Order o = ModDesk::unseeded(d.buy(10));
  d.close_every_door();
  EXPECT_TRUE(d.modify(o, {.qty = 4}).approved.has_value());
}

// A trailing stop that exactly closes the position is moved by a price-only change: it must never be refused,
// seeded or not. M2.6 must keep this when it switches to judging on the change alone.
TEST(ModifyGate, ATrailingStopThatExactlyClosesIsNeverRefused) {
  for (const bool seeded : {false, true}) {
    ModDesk d;
    d.fill(Side::kBuy, 10, rupees(100));
    d.close_every_door();
    d.refresh_margin(1);
    const oms::Order o = seeded ? d.working(d.sell(10)) : ModDesk::unseeded(d.sell(10));
    for (const std::int64_t price : {99, 98, 101}) {
      EXPECT_TRUE(d.modify(o, {.price = rupees(price)}).approved.has_value()) << seeded << " " << price;
    }
  }
}

TEST(ModifyGate, ABookThatCountsOnlyPartOfTheOrderUsesTheOwnQuantity) {
  ModDesk d;
  d.fill(Side::kBuy, 10, rupees(100));
  d.close_every_door();
  const oms::Order o = ModDesk::unseeded(d.sell(6));
  ASSERT_TRUE(d.sb.add_working(d.who(), kEquity, Side::kSell, 4));  // another exit: less than this order's 6
  EXPECT_TRUE(d.modify(o, {.price = rupees(99)}).approved.has_value());   // 4 + 6 closes exactly
  ModDesk::expect_refused(d.modify(o, {.qty = 8}), RuleCode::kPosition);  // 4 + 8 against 10: a flip
}

TEST(ModifyGate, ARequestThatChangesNothingOrIsNegativeIsRefusedBeforeAnyRuleRuns) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.ctx.kill.block(KillSwitch::Scope::kAccount, kAccount);
  ModDesk::expect_refused(d.modify(o, {}), RuleCode::kOrderShape);  // not R-KILL
  ModDesk::expect_refused(d.modify(o, {.qty = -3}), RuleCode::kOrderShape);
  ModDesk::expect_refused(d.modify(o, {.qty = 10}), RuleCode::kOrderShape);
  ModDesk::expect_refused(d.modify(o, {.price = rupees(101)}),
                          RuleCode::kKill);  // a real change meets the rules
  const ModifyDecision refused = d.modify(o, {});
  EXPECT_EQ(refused.stamp.ts, d.clock.now());  // it still says when it was decided
}

TEST(ModifyGate, APriceOnAMarketOrderOrATriggerOnALimitOrderIsRefusedAsShape) {
  ModDesk d;
  OrderDetails market = d.buy(10);
  market.order_type = oms::OrderType::kMarket;
  market.price.reset();
  ModDesk::expect_refused(d.modify(d.working(market), {.price = rupees(101)}), RuleCode::kOrderShape);
  OrderDetails stop_market = d.buy(10);
  stop_market.order_type = oms::OrderType::kSlM;
  stop_market.price.reset();
  stop_market.trigger_price = rupees(101);
  ModDesk::expect_refused(d.modify(d.working(stop_market), {.price = rupees(102)}), RuleCode::kOrderShape);
  EXPECT_TRUE(d.modify(d.working(stop_market), {.trigger = rupees(102)}).approved.has_value());
  ModDesk::expect_refused(d.modify(d.working(d.buy(10)), {.trigger = rupees(101)}), RuleCode::kOrderShape);
}

// ---- a kill and a cut (D-59 amended): only a pure qty cut passes R-KILL ----
// The gate has one block state; a block-only kill and a block-and-cancel kill (M2.7) both set it, so every
// scope that can be blocked is tried.

TEST(ModifyGate, AKillStillLetsAPureQtyCutThrough) {
  const std::array<std::pair<KillSwitch::Scope, Uuid>, 4> scopes{
      std::pair{KillSwitch::Scope::kDesk, Uuid{}}, std::pair{KillSwitch::Scope::kAccount, kAccount},
      std::pair{KillSwitch::Scope::kTrader, kUser}, std::pair{KillSwitch::Scope::kStrategy, kStrategy}};
  for (const auto& [scope, id] : scopes) {
    ModDesk d;
    OrderDetails details = d.buy(10);
    details.strategy_id = kStrategy;
    const oms::Order o = d.working(details);
    d.ctx.kill.block(scope, id);
    const ModifyDecision out = d.modify(o, {.qty = 4});
    EXPECT_TRUE(out.approved.has_value()) << static_cast<int>(scope);
    // The same order can't be opened or moved under that kill.
    ModDesk::expect_refused(d.modify(o, {.price = rupees(101)}), RuleCode::kKill);
  }
}

TEST(ModifyGate, AKillRefusesEverythingThatIsNotAPureCut) {
  ModDesk d;
  OrderDetails stop = d.buy(10);
  stop.order_type = oms::OrderType::kSl;
  stop.trigger_price = rupees(101);
  stop.price = rupees(102);
  const oms::Order o = d.working(stop);
  d.ctx.kill.block(KillSwitch::Scope::kAccount, kAccount);
  ModDesk::expect_refused(d.modify(o, {.qty = 4, .price = rupees(103)}),
                          RuleCode::kKill);  // a cut and a move
  ModDesk::expect_refused(d.modify(o, {.qty = 4, .trigger = rupees(103)}), RuleCode::kKill);
  ModDesk::expect_refused(d.modify(o, {.qty = 4, .price = rupees(102)}),
                          RuleCode::kKill);                                       // even the same price
  ModDesk::expect_refused(d.modify(o, {.qty = 12}), RuleCode::kKill);             // a raise
  ModDesk::expect_refused(d.modify(o, {.price = rupees(103)}), RuleCode::kKill);  // a price move
  ModDesk::expect_refused(d.modify(o, {.trigger = rupees(103)}), RuleCode::kKill);
  EXPECT_TRUE(d.modify(o, {.qty = 4}).approved.has_value());
}

TEST(ModifyGate, ACutUnderAKillIsStillCheckedByShapeAndByROps) {
  ModDesk d;
  d.fill(Side::kBuy, 1, rupees(100));                                  // anything: a position exists
  const OrderDetails option = d.option_order(Side::kBuy, 130, false);  // two lots of 65
  const oms::Order o = d.working(option);
  d.ctx.kill.block(KillSwitch::Scope::kAccount, kAccount);
  ModDesk::expect_refused(d.modify(o, {.qty = 100}), RuleCode::kOrderShape);  // not a lot multiple
  d.ctx.accounts.find(kAccount)->ops_cap = 1;
  ASSERT_TRUE(d.modify(o, {.qty = 65}).approved.has_value());  // takes the one token
  ModDesk::expect_refused(d.modify(o, {.qty = 65}), RuleCode::kOps);
}

TEST(ModifyGate, ACutUnderAKillIsStillCheckedForAFreezeQtyBelowIt) {
  // A cut can't land above the freeze quantity either: the new qty is what the rule reads.
  ModDesk d;
  InstrumentRef fut = *d.instruments.find(kFuture);
  fut.freeze_qty = 20;
  ASSERT_TRUE(d.instruments.put(kFuture, fut));
  OrderDetails future_order = d.buy(10);
  future_order.instrument_id = kFuture;
  oms::Order o = d.working(future_order);
  o.details.qty = 30;  // as the OMS had it before the freeze quantity was cut
  d.ctx.kill.block(KillSwitch::Scope::kDesk);
  ModDesk::expect_refused(d.modify(o, {.qty = 25}), RuleCode::kOrderShape);
  EXPECT_TRUE(d.modify(o, {.qty = 15}).approved.has_value());
}

// ---- what a modify must be before the rules look at it ----

TEST(ModifyGate, NothingToChangeAnEndedOrderAndAQtyAtOrBelowTheFillsAreRefusedAsShape) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10), OrderStatus::kPartiallyFilled, 4);
  ModDesk::expect_refused(d.modify(o, {}), RuleCode::kOrderShape);
  ModDesk::expect_refused(d.modify(o, {.qty = 10}), RuleCode::kOrderShape);  // the same qty
  ModDesk::expect_refused(d.modify(o, {.qty = 4}), RuleCode::kOrderShape);   // nothing left to work: a cancel
  ModDesk::expect_refused(d.modify(o, {.qty = -1}), RuleCode::kOrderShape);
  EXPECT_TRUE(d.modify(o, {.qty = 5}).approved.has_value());
  for (const OrderStatus status :
       {OrderStatus::kNew, OrderStatus::kApproved, OrderStatus::kFilled, OrderStatus::kCancelled,
        OrderStatus::kCancelPending, OrderStatus::kModifyPending, OrderStatus::kUnknown,
        OrderStatus::kExpired}) {
    oms::Order other = o;
    other.status = status;
    ModDesk::expect_refused(d.modify(other, {.qty = 5}), RuleCode::kOrderShape);
  }
  oms::Order sent = o;
  sent.status = OrderStatus::kSent;  // held by the router until the ack
  EXPECT_TRUE(d.modify(sent, {.qty = 5}).approved.has_value());
  oms::Order out = o;
  out.modify_out = true;
  ModDesk::expect_refused(d.modify(out, {.qty = 5}), RuleCode::kOrderShape);
  oms::Order restored = o;
  restored.needs_reconcile = true;
  ModDesk::expect_refused(d.modify(restored, {.qty = 5}), RuleCode::kOrderShape);
  const oms::Order child = [&] {
    oms::Order c = o;
    c.details.slice_parent = oms::SliceParent{.qty = 30};
    return c;
  }();
  ModDesk::expect_refused(d.modify(child, {.qty = 5}), RuleCode::kOrderShape);
}

TEST(ModifyGate, TheApprovalHoldsTheOrderAfterTheModifyAndItsIdentity) {
  ModDesk d;
  OrderDetails details = d.buy(10);
  details.strategy_id = kStrategy;
  const oms::Order o = d.working(details);
  ModifyDecision out = d.modify(o, {.qty = 7, .price = rupees(101)});
  ASSERT_TRUE(out.approved.has_value());
  const ApprovedModify& a = *out.approved;
  EXPECT_EQ(a.order().qty, 7);
  EXPECT_EQ(a.order().price, rupees(101));
  EXPECT_EQ(a.order().trigger_price, details.trigger_price);
  EXPECT_EQ(a.order().client_order_id, details.client_order_id);
  EXPECT_EQ(a.order().id, details.id);
  EXPECT_EQ(a.broker_order_id().view(), "B1");
  EXPECT_EQ(a.request(), (ModifyRequest{.qty = 7, .price = rupees(101)}));
  EXPECT_EQ(a.stamp(), out.stamp);
  EXPECT_EQ(a.stamp().ts, d.clock.now());
  EXPECT_FALSE(a.spent());
  const ApprovedModify moved = std::move(*out.approved);
  EXPECT_TRUE(out.approved->spent());
  EXPECT_EQ(out.approved->order().qty, 0);  // nothing sendable is left behind
  EXPECT_TRUE(out.approved->broker_order_id().empty());
  EXPECT_FALSE(moved.spent());
}

TEST(ModifyGate, ARejectedModifyChangesNothingAndTheGateIsPure) {
  ModDesk d;
  const oms::Order o = d.working(d.buy(10));
  d.clear_limits(LimitKey::kMaxOrderValue);
  d.limit(LimitKey::kMaxOrderValue, rupees(1'030).units());
  const auto before = d.ctx.accounts.find(kAccount)->ops;
  EXPECT_FALSE(d.modify(o, {.price = rupees(104)}).approved.has_value());
  EXPECT_EQ(d.ctx.accounts.find(kAccount)->ops, before);
  EXPECT_EQ(o.details.price, rupees(100));  // the order it was handed is untouched
  EXPECT_EQ(o.details.qty, 10);
}

// ---- gate -> router -> SimBroker -> OMS, with the full 22-rule chain and partial fills on ----

class DurableSink final : public oms::IOrderEventSink {
 public:
  // NOLINTNEXTLINE(bugprone-exception-escape): a test's allocation failure may terminate
  [[nodiscard]] bool try_push(const oms::OrderEventRecord& event) noexcept override {
    events.push_back(event);
    return true;
  }
  [[nodiscard]] std::uint64_t pushed() const noexcept override { return events.size(); }
  [[nodiscard]] std::uint64_t durable() const noexcept override { return events.size(); }
  std::vector<oms::OrderEventRecord> events;
};

struct PaperDesk : ModDesk {
  std::expected<sim::SimBroker, Error> sim_{
      sim::SimBroker::create(instruments, book, clock, {.partial_fills = true, .partial_fill_lots = 4})};
  sim::SimBroker& sim() { return *sim_; }
  DurableSink sink;
  oms::Oms oms{sink, clock, 16};
  GateSendLimits limits{ctx};
  oms::OrderRouter router{oms, sink, *sim_, oms::Venue::kPaper, {.tag_limit = 20, .capacity = 16}, limits};

  // A new order through the gate and the router, then the broker's ack.
  oms::OrderHandle place(const OrderDetails& details) {
    GateDecision decision = gate.evaluate(ctx, details);
    EXPECT_TRUE(decision.approved.has_value());
    const oms::OrderHandle h = oms.create(details).value();
    EXPECT_TRUE(router.submit(h, std::move(*decision.approved)).has_value());
    EXPECT_EQ(router.poll(), 1U);
    pump();
    EXPECT_EQ(oms.order(h).status, OrderStatus::kOpen);
    EXPECT_TRUE(sb.add_working(who(), details.instrument_id, details.side, details.qty));  // as M2.6 will
    return h;
  }
  void pump() {
    while (sim::apply_events(*sim_, oms) != 0U) {
    }
  }
  void market_tick(std::int64_t id, Price ltp) {
    md::Tick t;
    t.instrument_id = static_cast<md::InstrumentId>(id);
    t.ltp = ltp;
    t.recv_ts = clock.now();
    t.recv_mono = clock.monotonic();
    ASSERT_TRUE(book.update(t));
    ASSERT_TRUE(sim_->on_tick(t));
  }
};

TEST(ModifyEndToEnd, AnApprovedModifyReachesTheSimBrokerAndTheOmsFollowsItsPartialFills) {
  PaperDesk d;
  OrderDetails details = d.buy(12);
  details.price = rupees(99);
  details.id = id_of(40);
  ASSERT_TRUE(details.client_order_id.assign("e2e-1"));
  const oms::OrderHandle h = d.place(details);

  d.market_tick(kEquity, Price::from_units(989'500));  // 98.95: through 99, one chunk of 4
  d.pump();
  ASSERT_EQ(d.oms.order(h).filled_qty, 4);

  // Refused by the gate: opening, and past the position limit. Nothing reaches the router or the broker.
  d.clear_limits(LimitKey::kMaxPositionLots);
  d.limit(LimitKey::kMaxPositionLots, 20 * kFromScale);
  ModifyDecision refused = d.gate.evaluate_modify(d.ctx, d.oms.order(h), {.qty = 18});
  ASSERT_TRUE(refused.rejection.has_value());
  EXPECT_EQ(refused.rejection->code, RuleCode::kPosition);
  EXPECT_FALSE(d.oms.order(h).modify_out);
  EXPECT_EQ(d.sim().stats().modifies, 0U);

  // Allowed: 16 at 99.50.
  d.clear_limits(LimitKey::kMaxPositionLots);
  d.limit(LimitKey::kMaxPositionLots, 100 * kFromScale);
  ModifyDecision ok = d.gate.evaluate_modify(d.ctx, d.oms.order(h),
                                             {.qty = 16, .price = rupees(99) + Price::from_units(5'000)});
  ASSERT_TRUE(ok.approved.has_value()) << code_text(ok.rejection->code);
  ASSERT_TRUE(d.router.modify(h, std::move(*ok.approved)).has_value());
  EXPECT_EQ(d.oms.order(h).status, OrderStatus::kModifyPending);
  d.router.poll();
  d.pump();  // the confirm, and the chunk the new price fills against the last tick
  EXPECT_EQ(d.oms.order(h).details.qty, 16);
  EXPECT_EQ(d.oms.order(h).details.price, rupees(99) + Price::from_units(5'000));
  EXPECT_FALSE(d.oms.order(h).modify_out);

  for (int i = 0; i < 3 && d.oms.order(h).status != OrderStatus::kFilled; ++i) {
    d.market_tick(kEquity, Price::from_units(989'000));
    d.pump();
  }
  EXPECT_EQ(d.oms.order(h).status, OrderStatus::kFilled);
  EXPECT_EQ(d.oms.order(h).filled_qty, 16);
  EXPECT_EQ(d.oms.illegal_transitions(), 0U);
  EXPECT_EQ(d.oms.recon_mismatches(), 0U);
  EXPECT_EQ(d.sim().stats().apply_errors, 0U);
  EXPECT_EQ(d.sim().stats().modifies, 1U);
  EXPECT_GE(d.sim().stats().partial_fills, 3U);
}

}  // namespace
}  // namespace vyuha::risk
// NOLINTEND(bugprone-unchecked-optional-access)
