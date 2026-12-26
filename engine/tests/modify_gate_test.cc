// RiskGate::evaluate_modify (M2.5c1, D-59): the chain on the order as it would be after the modify, with the
// direction judged on the change; and ApprovedModify's own guarantees (invariant 1).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>  // rapidcheck's headers use std::exception_ptr without including it
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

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
static_assert(!std::is_constructible_v<ApprovedModify, const oms::OrderDetails&, const oms::Order&,
                                       const ModifyRequest&, const GateStamp&>);
// What the gate judged can be read and not changed.
static_assert(std::is_same_v<decltype(std::declval<ApprovedModify&>().judged()), const ModifyBasis&>);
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

// ---- a pure quantity cut skips all of R-FAT-FINGER (D-61) ----

constexpr Price paise(std::int64_t p) { return Price::from_paise(p); }

// A resting order, bracketed or not, and what the market did to it after it was placed. Prices are given for
// a buy; a sell is the mirror about 100, the LTP the order was placed at.
struct CutCase {
  std::string_view name;
  oms::OrderType type{oms::OrderType::kLimit};
  std::optional<Price> price = std::nullopt;
  std::optional<Price> trigger = std::nullopt;
  std::optional<Price> ltp = std::nullopt;  // the fresh LTP now; empty: the last one has gone stale
  std::optional<Price> lower = std::nullopt;
  std::optional<Price> upper = std::nullopt;
  bool live{false};
  // Why the same order is refused when it is checked in full. A bracketed one can meet the bracket's own
  // price checks first (rule 9).
  std::string_view reason;
  std::string_view bracketed_reason;
};

constexpr std::string_view kFatFingerText = "R-FAT-FINGER";
constexpr std::string_view kBracketBandText = "R-ORDER-SHAPE:bracket-band";

constexpr std::array<CutCase, 9> kCutCases{{
    {.name = "LIMIT, stale LTP",
     .price = rupees(100),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kFatFingerText,
     .bracketed_reason = kBracketBandText},
    {.name = "SL, stale LTP",
     .type = oms::OrderType::kSl,
     .price = rupees(102),
     .trigger = rupees(101),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kFatFingerText,
     .bracketed_reason = kBracketBandText},
    {.name = "LIMIT more than fat_finger_pct from a fresh LTP",
     .price = rupees(100),
     .ltp = rupees(108),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kFatFingerText,
     .bracketed_reason = kBracketBandText},
    {.name = "SL trigger more than fat_finger_pct from a fresh LTP",
     .type = oms::OrderType::kSl,
     .price = rupees(102),
     .trigger = rupees(101),
     .ltp = rupees(95),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kFatFingerText,
     .bracketed_reason = kFatFingerText},
    {.name = "SL, the market past its trigger",
     .type = oms::OrderType::kSl,
     .price = rupees(102),
     .trigger = rupees(101),
     .ltp = paise(10'150),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kTriggerSideReason,
     .bracketed_reason = kTriggerSideReason},
    {.name = "SL-M, the market past its trigger",
     .type = oms::OrderType::kSlM,
     .trigger = rupees(101),
     .ltp = paise(10'150),
     .lower = rupees(90),
     .upper = rupees(110),
     .reason = kTriggerSideReason,
     .bracketed_reason = kTriggerSideReason},
    {.name = "LIMIT outside a moved circuit band",
     .price = rupees(100),
     .ltp = rupees(98),
     .lower = rupees(80),
     .upper = rupees(99),
     .reason = kFatFingerText,
     .bracketed_reason = kFatFingerText},
    {.name = "SL trigger outside a moved circuit band",
     .type = oms::OrderType::kSl,
     .price = rupees(102),
     .trigger = rupees(101),
     .ltp = rupees(100),
     .lower = rupees(80),
     .upper = paise(10'050),
     .reason = kTriggerBandReason,
     .bracketed_reason = kTriggerBandReason},
    {.name = "a live LIMIT with no known circuit band",
     .price = rupees(100),
     .ltp = rupees(100),
     .live = true,
     .reason = kFatFingerText,
     .bracketed_reason = kFatFingerText},
}};

std::optional<Price> mirrored(std::optional<Price> p, Side side) {
  return p.has_value() && side == Side::kSell ? std::optional{rupees(200) - *p} : p;
}

OrderDetails cut_order(const ModDesk& d, const CutCase& c, Side side, bool bracketed) {
  OrderDetails o = c.live ? d.live_order() : d.order();  // 10 of the equity
  o.side = side;
  o.order_type = c.type;
  o.price = mirrored(c.price, side);
  o.trigger_price = mirrored(c.trigger, side);
  if (bracketed) {
    o.bracket = oms::Bracket{.stop_trigger = *mirrored(rupees(97), side),
                             .target_price = mirrored(rupees(104), side)};
  }
  return o;
}

// The market as the case has it now.
void move_market(ModDesk& d, const CutCase& c, Side side) {
  InstrumentRef i = *d.instruments.find(kEquity);
  const bool buy = side == Side::kBuy;
  i.lower_circuit = mirrored(buy ? c.lower : c.upper, side);
  i.upper_circuit = mirrored(buy ? c.upper : c.lower, side);
  ASSERT_TRUE(d.instruments.put(kEquity, i));
  d.clock.advance(kLtpMaxAge + 1);
  d.restamp_marks();
  d.refresh_margin();
  if (c.ltp.has_value()) {
    d.tick(kEquity, *mirrored(c.ltp, side), d.clock.monotonic());
  }
}

std::string_view refusal(const std::optional<RuleResult>& rejection) {
  return rejection.has_value() ? reason_text(*rejection) : std::string_view{"approved"};
}

class PureCut : public testing::TestWithParam<std::tuple<std::size_t, Side, bool>> {
 protected:
  void SetUp() override {
    SCOPED_TRACE(test_case().name);
    order_ = desk_.working(cut_order(desk_, test_case(), side(), bracketed()));
    move_market(desk_, test_case(), side());
  }
  [[nodiscard]] static const CutCase& test_case() { return kCutCases.at(std::get<0>(GetParam())); }
  [[nodiscard]] static Side side() { return std::get<1>(GetParam()); }
  [[nodiscard]] static bool bracketed() { return std::get<2>(GetParam()); }
  [[nodiscard]] static std::string_view reason() {
    return bracketed() ? test_case().bracketed_reason : test_case().reason;
  }
  ModDesk& desk() { return desk_; }
  [[nodiscard]] const oms::Order& order() const { return order_; }

 private:
  ModDesk desk_;
  oms::Order order_{.details = desk_.order()};  // SetUp replaces it
};

TEST_P(PureCut, IsApprovedWithNoWarningWhateverTheMarketDid) {
  SCOPED_TRACE(test_case().name);
  const ModifyDecision cut = desk().modify(order(), {.qty = 4});
  EXPECT_EQ(refusal(cut.rejection), "approved");
  EXPECT_TRUE(cut.approved.has_value());
  EXPECT_EQ(cut.warning_count, 0U);
}

TEST_P(PureCut, TheSameCutNamingTheOrdersOwnPriceOrTriggerIsCheckedInFull) {
  SCOPED_TRACE(test_case().name);
  if (order().details.price.has_value()) {
    const ModifyDecision priced = desk().modify(order(), {.qty = 4, .price = order().details.price});
    EXPECT_EQ(refusal(priced.rejection), reason());
  }
  if (order().details.trigger_price.has_value()) {
    const ModifyDecision triggered =
        desk().modify(order(), {.qty = 4, .trigger = order().details.trigger_price});
    EXPECT_EQ(refusal(triggered.rejection), reason());
  }
}

TEST_P(PureCut, ARaiseAndANewOrderAreCheckedInFull) {
  SCOPED_TRACE(test_case().name);
  EXPECT_EQ(refusal(desk().modify(order(), {.qty = 12}).rejection), reason());
  EXPECT_EQ(refusal(desk().gate.evaluate(desk().ctx, order().details).rejection), reason());
}

INSTANTIATE_TEST_SUITE_P(ModifyGate, PureCut,
                         testing::Combine(testing::Range(std::size_t{0}, kCutCases.size()),
                                          testing::Values(Side::kBuy, Side::kSell), testing::Bool()),
                         [](const testing::TestParamInfo<PureCut::ParamType>& info) {
                           return "Case" + std::to_string(std::get<0>(info.param)) +
                                  (std::get<1>(info.param) == Side::kBuy ? "Buy" : "Sell") +
                                  (std::get<2>(info.param) ? "Bracketed" : "Plain");
                         });

TEST(PureCutGate, AnInstrumentThatNeverTickedDoesNotBlockACut) {
  constexpr std::int64_t kNeverTicked = 30;
  ModDesk d;
  ASSERT_TRUE(d.instruments.put(kNeverTicked, *d.instruments.find(kEquity)));
  OrderDetails details = d.buy(10);
  details.instrument_id = kNeverTicked;
  const oms::Order o = d.working(details);
  EXPECT_EQ(refusal(d.modify(o, {.qty = 4}).rejection), "approved");
  EXPECT_EQ(refusal(d.modify(o, {.qty = 4, .price = rupees(100)}).rejection), kFatFingerText);
}

TEST(PureCutGate, ASoftFatFingerLimitDoesNotWarnOnACut) {
  ModDesk d;
  d.clear_limits(LimitKey::kFatFingerPct);
  d.limit(LimitKey::kFatFingerPct, 5 * kFromScale, LimitScope::kDesk, false);
  const oms::Order o = d.working(d.buy(10));
  d.tick(kEquity, rupees(108), d.clock.monotonic());
  const ModifyDecision cut = d.modify(o, {.qty = 4});
  ASSERT_TRUE(cut.approved.has_value()) << refusal(cut.rejection);
  EXPECT_EQ(cut.warning_count, 0U);
  const ModifyDecision priced = d.modify(o, {.qty = 4, .price = rupees(100)});
  ASSERT_TRUE(priced.approved.has_value()) << refusal(priced.rejection);
  ASSERT_EQ(priced.warning_count, 1U);
  EXPECT_EQ(priced.warning_list().front().code, RuleCode::kFatFinger);
}

TEST(PureCutGate, EveryOtherRuleStillAppliesToACutOnAStaleLtp) {
  ModDesk d;
  const oms::Order option = d.working(d.option_order(Side::kBuy, 130, false));  // two lots of 65
  const oms::Order equity = d.working(d.buy(10));
  const oms::Order live = d.working(d.live_order());
  d.clock.advance(kLtpMaxAge + 1);
  EXPECT_EQ(refusal(d.modify(option, {.qty = 100}).rejection), "R-ORDER-SHAPE");  // not a lot multiple
  EXPECT_EQ(refusal(d.modify(option, {.qty = 65}).rejection), "approved");
  // The value limit, tightened after the order was placed: 5 at 100 is over it, 4 is not.
  d.clear_limits(LimitKey::kMaxOrderValue);
  d.limit(LimitKey::kMaxOrderValue, rupees(400).units());
  EXPECT_EQ(refusal(d.modify(equity, {.qty = 5}).rejection), "R-ORDER-VALUE");
  EXPECT_EQ(refusal(d.modify(equity, {.qty = 4}).rejection), "approved");
  d.ctx.accounts.find(kAccount)->session_connected = false;
  EXPECT_EQ(refusal(d.modify(live, {.qty = 4}).rejection), "R-SESSION");
}

// Whatever the order, the market and the band: a pure cut never hears from R-FAT-FINGER, and it is approved
// whenever nothing else is wrong with it.
RC_GTEST_PROP(PureCutGate, NeverRefusedOrWarnedByFatFinger, ()) {
  ModDesk d;
  const Side side = *rc::gen::element(Side::kBuy, Side::kSell);
  const bool stop = *rc::gen::arbitrary<bool>();
  const bool hard = *rc::gen::arbitrary<bool>();
  const bool stale = *rc::gen::arbitrary<bool>();
  const auto ltp = *rc::gen::inRange<std::int64_t>(1, 400);
  const auto lower = *rc::gen::inRange<std::int64_t>(1, 200);
  const bool band = *rc::gen::arbitrary<bool>();
  const auto qty = *rc::gen::inRange<std::int32_t>(1, 10);
  d.clear_limits(LimitKey::kFatFingerPct);
  d.limit(LimitKey::kFatFingerPct, 5 * kFromScale, LimitScope::kDesk, hard);
  OrderDetails details = *rc::gen::arbitrary<bool>() ? d.live_order() : d.order();
  details.side = side;
  if (stop) {
    details.order_type = oms::OrderType::kSl;
    details.trigger_price = mirrored(rupees(99), side);
  }
  const oms::Order o = d.working(details);
  InstrumentRef i = *d.instruments.find(kEquity);
  i.lower_circuit = band ? std::optional{rupees(lower)} : std::nullopt;
  i.upper_circuit = band ? std::optional{rupees(lower + 20)} : std::nullopt;
  RC_ASSERT(d.instruments.put(kEquity, i));
  d.tick(kEquity, rupees(ltp), d.clock.monotonic());
  if (stale) {
    d.clock.advance(kLtpMaxAge + 1);
  }
  const ModifyDecision cut = d.modify(o, {.qty = qty});
  RC_ASSERT(cut.approved.has_value());
  RC_ASSERT(cut.warning_count == 0U);
}

// ---- a pure cut of a MARKET or SL-M order with no fresh LTP to value it at (D-62) ----

// Paper, 10 of the equity: a MARKET order, or an SL-M with its trigger on the right side of the LTP of 100.
OrderDetails unpriced_order(const ModDesk& d, oms::OrderType type, Side side) {
  OrderDetails o = d.order();
  o.side = side;
  o.order_type = type;
  o.price.reset();
  if (type == oms::OrderType::kSlM) {
    o.trigger_price = mirrored(rupees(101), side);
  }
  return o;
}

// Why there is no fresh LTP.
enum class Outage : std::uint8_t { kStale, kNeverTicked, kPaused, kZeroLtp, kFutureStamp, kUnstamped };
constexpr std::string_view outage_name(Outage outage) {
  constexpr std::array<std::string_view, 6> kNames{"Stale",   "NeverTicked", "Paused",
                                                   "ZeroLtp", "FutureStamp", "Unstamped"};
  return kNames.at(static_cast<std::size_t>(outage));
}
constexpr std::int64_t kNoTicks = 30;  // the equity's twin, with no tick ever

class CutWithNoLtp : public testing::TestWithParam<std::tuple<oms::OrderType, Side, Outage>> {
 protected:
  void SetUp() override {
    const InstrumentRef twin = *desk_.instruments.find(kEquity);
    ASSERT_TRUE(desk_.instruments.put(kNoTicks, twin));
    OrderDetails details = unpriced_order(desk_, type(), std::get<1>(GetParam()));
    if (outage() == Outage::kNeverTicked) {
      details.instrument_id = kNoTicks;
    }
    order_ = desk_.working(details);
    if (outage() != Outage::kNeverTicked) {
      // The control: with a fresh LTP a raise passes, so the refusals below are the outage's. It is also the
      // gate's first look at the clocks, which a pause is measured from.
      ASSERT_EQ(refusal(desk_.modify(order_, {.qty = 11}).rejection), "approved");
    }
    const Nanos now = desk_.clock.monotonic();
    switch (outage()) {
      case Outage::kStale:
        desk_.clock.advance(kLtpMaxAge + 1);
        break;
      case Outage::kNeverTicked:
        break;
      case Outage::kPaused:
        desk_.clock.step_wall(kPauseGap + 1);  // the tick still looks young, but predates the pause
        break;
      case Outage::kZeroLtp:
        desk_.tick(kEquity, Price{}, now);
        break;
      case Outage::kFutureStamp:
        desk_.tick(kEquity, rupees(100), now + 1);
        break;
      case Outage::kUnstamped:
        desk_.tick(kEquity, rupees(100), 0);
        break;
    }
  }
  [[nodiscard]] static oms::OrderType type() { return std::get<0>(GetParam()); }
  [[nodiscard]] static Outage outage() { return std::get<2>(GetParam()); }
  ModDesk& desk() { return desk_; }
  [[nodiscard]] const oms::Order& order() const { return order_; }
  // R-ORDER-VALUE's own answer to a modify: in the full chain R-FAT-FINGER refuses an SL-M first.
  [[nodiscard]] std::string_view value_rule_alone(const ModifyRequest& request) {
    std::vector<Rule> only;
    for (const Rule& r : all_rules()) {
      if (r.code == RuleCode::kOrderValue) {
        only.push_back(r);
      }
    }
    const RiskGate gate = RiskGate::create(only, desk_.clock).value();
    return refusal(gate.evaluate_modify(desk_.ctx, order_, request).rejection);
  }

 private:
  ModDesk desk_;
  oms::Order order_{.details = desk_.order()};  // SetUp replaces it
};

TEST_P(CutWithNoLtp, APureCutIsApprovedWithNoWarning) {
  const ModifyDecision cut = desk().modify(order(), {.qty = 4});
  EXPECT_EQ(refusal(cut.rejection), "approved");
  EXPECT_TRUE(cut.approved.has_value());
  EXPECT_EQ(cut.warning_count, 0U);
}

TEST_P(CutWithNoLtp, EverythingElseStillNeedsTheFreshLtp) {
  const std::string_view first = type() == oms::OrderType::kSlM ? "R-FAT-FINGER" : "R-ORDER-VALUE";
  EXPECT_EQ(refusal(desk().modify(order(), {.qty = 12}).rejection), first);
  EXPECT_EQ(value_rule_alone({.qty = 12}), "R-ORDER-VALUE");
  EXPECT_EQ(refusal(desk().gate.evaluate(desk().ctx, order().details).rejection), first);
  if (type() == oms::OrderType::kSlM) {  // a MARKET order takes no trigger: R-ORDER-SHAPE
    const std::optional<Price> own = order().details.trigger_price;
    const std::optional<Price> moved = mirrored(rupees(102), order().details.side);
    for (const ModifyRequest& request :
         {ModifyRequest{.trigger = moved}, ModifyRequest{.qty = 4, .trigger = moved},
          ModifyRequest{.qty = 4, .trigger = own}}) {
      EXPECT_EQ(refusal(desk().modify(order(), request).rejection), first);
      EXPECT_EQ(value_rule_alone(request), "R-ORDER-VALUE");
    }
  }
}

INSTANTIATE_TEST_SUITE_P(ModifyGate, CutWithNoLtp,
                         testing::Combine(testing::Values(oms::OrderType::kMarket, oms::OrderType::kSlM),
                                          testing::Values(Side::kBuy, Side::kSell),
                                          testing::Values(Outage::kStale, Outage::kNeverTicked,
                                                          Outage::kPaused, Outage::kZeroLtp,
                                                          Outage::kFutureStamp, Outage::kUnstamped)),
                         [](const testing::TestParamInfo<CutWithNoLtp::ParamType>& info) {
                           const std::string why(outage_name(std::get<2>(info.param)));
                           return std::string(std::get<0>(info.param) == oms::OrderType::kMarket ? "Market"
                                                                                                 : "SlM") +
                                  (std::get<1>(info.param) == Side::kBuy ? "Buy" : "Sell") + why;
                         });

// With a fresh LTP the value and lot limits judge the cut, and with none they don't. The limits are tightened
// after the order was placed.
void expect_limit_judges_a_cut(LimitKey key, oms::OrderType type, Side side, bool hard) {
  SCOPED_TRACE(testing::Message() << "limit " << static_cast<int>(key) << ", type " << static_cast<int>(type)
                                  << ", side " << static_cast<int>(side) << ", hard " << hard);
  ModDesk d;
  const oms::Order o = d.working(unpriced_order(d, type, side));
  // An SL-M is valued at the higher of its trigger (101 to buy, 99 to sell) and the LTP of 100.
  const Price unit = type == oms::OrderType::kSlM && side == Side::kBuy ? rupees(101) : rupees(100);
  d.clear_limits(key);
  d.limit(key, key == LimitKey::kMaxOrderValue ? 4 * unit.units() : 4 * kFromScale, LimitScope::kDesk, hard);
  const ModifyDecision at_limit = d.modify(o, {.qty = 4});
  EXPECT_EQ(refusal(at_limit.rejection), "approved");
  EXPECT_EQ(at_limit.warning_count, 0U);
  const ModifyDecision over = d.modify(o, {.qty = 5});
  EXPECT_EQ(refusal(over.rejection), hard ? "R-ORDER-VALUE" : "approved");
  EXPECT_EQ(over.warning_count, hard ? 0U : 1U);
  EXPECT_EQ(over.warnings.front().code == RuleCode::kOrderValue, !hard);
  d.clock.advance(kLtpMaxAge + 1);
  const ModifyDecision stale = d.modify(o, {.qty = 5});
  EXPECT_EQ(refusal(stale.rejection), "approved");
  EXPECT_EQ(stale.warning_count, 0U);
}

TEST(PureCutGate, ACutOfAMarketOrSlMOrderFacesTheValueAndLotLimitsOnlyOnAFreshLtp) {
  for (const LimitKey key : {LimitKey::kMaxOrderValue, LimitKey::kMaxOrderQtyLots}) {
    for (const oms::OrderType type : {oms::OrderType::kMarket, oms::OrderType::kSlM}) {
      for (const Side side : {Side::kBuy, Side::kSell}) {
        expect_limit_judges_a_cut(key, type, side, /*hard=*/true);
        expect_limit_judges_a_cut(key, type, side, /*hard=*/false);
      }
    }
  }
}

TEST(PureCutGate, ACutOfABracketedMarketOrSlMEntryPassesOnAStaleLtp) {
  for (const oms::OrderType type : {oms::OrderType::kMarket, oms::OrderType::kSlM}) {
    SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type));
    ModDesk d;
    OrderDetails details = unpriced_order(d, type, Side::kBuy);  // an SL-M's trigger is 101
    details.bracket = oms::Bracket{.stop_trigger = rupees(97), .target_price = rupees(104)};
    const oms::Order o = d.working(details);
    const std::int64_t unit = type == oms::OrderType::kSlM ? 101 : 100;  // its trigger, or the LTP
    d.clear_limits(LimitKey::kMaxOrderValue);
    d.limit(LimitKey::kMaxOrderValue, rupees(4 * unit).units());
    EXPECT_EQ(refusal(d.modify(o, {.qty = 5}).rejection), "R-ORDER-VALUE");
    EXPECT_EQ(refusal(d.modify(o, {.qty = 4}).rejection), "approved");
    d.clock.advance(kLtpMaxAge + 1);
    const ModifyDecision cut = d.modify(o, {.qty = 5});
    EXPECT_EQ(refusal(cut.rejection), "approved");
    EXPECT_EQ(cut.warning_count, 0U);
    // The bracket of a MARKET entry is judged against the market price itself, which there isn't.
    EXPECT_EQ(refusal(d.modify(o, {.qty = 12}).rejection),
              type == oms::OrderType::kSlM ? kBracketBandText : "R-DATA-MISSING:mark");
    if (type == oms::OrderType::kSlM) {
      EXPECT_EQ(refusal(d.modify(o, {.qty = 5, .trigger = rupees(101)}).rejection), kBracketBandText);
    }
  }
}

// R-ORDER-VALUE on its own, because earlier rules refuse these first in the full chain: the skip is only for
// a missing LTP, not for a contract that can't be checked or a LIMIT or SL order with no price.
TEST(PureCutGate, OrderValueStillRefusesACutItCannotCheckForAnotherReason) {
  ModDesk d;
  std::vector<Rule> only;
  for (const Rule& r : all_rules()) {
    if (r.code == RuleCode::kOrderValue) {
      only.push_back(r);
    }
  }
  const RiskGate value = RiskGate::create(only, d.clock).value();
  const auto cut = [&](const OrderDetails& details) {
    return refusal(value.evaluate_modify(d.ctx, ModDesk::unseeded(details), {.qty = 4}).rejection);
  };
  d.clock.advance(kLtpMaxAge + 1);
  OrderDetails market = unpriced_order(d, oms::OrderType::kMarket, Side::kBuy);
  EXPECT_EQ(cut(market), "approved");
  market.instrument_id = 31;  // not in the master
  EXPECT_EQ(cut(market), "R-ORDER-VALUE");
  InstrumentRef bad = *d.instruments.find(kEquity);
  bad.lot_size = 0;
  ASSERT_TRUE(d.instruments.put(31, bad));
  EXPECT_EQ(cut(market), "R-ORDER-VALUE");
  for (const oms::OrderType type : {oms::OrderType::kLimit, oms::OrderType::kSl}) {
    OrderDetails priced = d.buy(10);
    priced.order_type = type;
    EXPECT_EQ(cut(priced), "approved");  // valued at its own price
    priced.price.reset();
    EXPECT_EQ(cut(priced), "R-ORDER-VALUE");
  }
}

// What an outage still does to a live cut: with positions loaded it is reducing, so stale marks, Greeks and
// margin don't matter. With none loaded it counts as opening (D-27) and is refused for the positions.
TEST(PureCutGate, ALiveCutPassesOnStaleMarksGreeksAndMarginButNotWithoutPositions) {
  for (const oms::OrderType type : {oms::OrderType::kMarket, oms::OrderType::kSlM}) {
    for (const std::int64_t instrument : {kEquity, kFuture, kOption}) {
      for (const Side side : {Side::kBuy, Side::kSell}) {
        SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << ", instrument " << instrument
                                        << ", side " << static_cast<int>(side));
        ModDesk d;
        OrderDetails details = unpriced_order(d, type, side);
        details.is_paper = oms::kLiveOrder;
        details.instrument_id = instrument;
        details.qty = 130;  // two of the option's lots
        const oms::Order o = d.working(details);
        d.clock.advance(Nanos{10} * kNanosPerMinute);  // past every age limit
        EXPECT_EQ(refusal(d.modify(o, {.qty = 65}).rejection), "approved");
        d.sb.set_positions_loaded(false);
        EXPECT_EQ(refusal(d.modify(o, {.qty = 65}).rejection), "R-DATA-MISSING:positions");
        d.ctx.accounts.find(kAccount)->session_connected = false;
        EXPECT_EQ(refusal(d.modify(o, {.qty = 65}).rejection), "R-SESSION");
      }
    }
  }
}

// Whatever the LTP, the limits and the cut: with no fresh LTP a pure cut of a MARKET or SL-M order passes
// R-ORDER-VALUE, and with one it passes exactly when it is inside both limits (D-62).
RC_GTEST_PROP(PureCutGate, OrderValueJudgesAnUnpricedCutOnlyOnAFreshLtp, ()) {
  ModDesk d;
  const Side side = *rc::gen::element(Side::kBuy, Side::kSell);
  const auto type = *rc::gen::element(oms::OrderType::kMarket, oms::OrderType::kSlM);
  const bool stale = *rc::gen::arbitrary<bool>();
  const auto ltp = *rc::gen::inRange<std::int64_t>(1, 400);
  const auto qty = *rc::gen::inRange<std::int32_t>(1, 10);
  const auto max_value = *rc::gen::inRange<std::int64_t>(1, 2'000);
  const auto max_lots = *rc::gen::inRange<std::int64_t>(1, 10);
  const oms::Order o = d.working(unpriced_order(d, type, side));
  d.clear_limits(LimitKey::kMaxOrderValue);
  d.limit(LimitKey::kMaxOrderValue, rupees(max_value).units());
  d.clear_limits(LimitKey::kMaxOrderQtyLots);
  d.limit(LimitKey::kMaxOrderQtyLots, max_lots * kFromScale);
  d.tick(kEquity, rupees(ltp), d.clock.monotonic());
  if (stale) {
    d.clock.advance(kLtpMaxAge + 1);
  }
  const std::int64_t trigger = side == Side::kBuy ? 101 : 99;
  const std::int64_t unit = type == oms::OrderType::kSlM ? std::max(ltp, trigger) : ltp;
  const bool inside = qty * unit <= max_value && qty <= max_lots;
  const ModifyDecision cut = d.modify(o, {.qty = qty});
  RC_ASSERT(refusal(cut.rejection) == (stale || inside ? "approved" : "R-ORDER-VALUE"));
}

// ---- a pure cut skips rule 18's uncover check (D-63) ----

constexpr std::int64_t kPutOption2 = 32;  // the put option's twin, so a long put can cover a short one

// Each way an order takes cover away: four lots of cover held against four lots short, and an order for two
// of them. One lot of it would still leave a short bare, so a cut to one lot can't pass the check itself.
struct UncoverCase {
  std::string_view name;
  std::int64_t cover;    // what the order trades
  Side side;             // of the order: the side that takes the cover away
  std::int64_t shorted;  // the option held short
};
constexpr std::array<UncoverCase, 4> kUncoverCases{{
    {.name = "LongCall", .cover = kOption, .side = Side::kSell, .shorted = kOption2},
    {.name = "LongPut", .cover = kPutOption, .side = Side::kSell, .shorted = kPutOption2},
    {.name = "LongFutureUnderCalls", .cover = kHedgeFut, .side = Side::kSell, .shorted = kOption},
    {.name = "ShortFutureUnderPuts", .cover = kHedgeFut, .side = Side::kBuy, .shorted = kPutOption},
}};
constexpr std::string_view kUncoverText = "R-SHORT-OPT-UNCOVER";
constexpr std::int32_t kOneLot = 65;

void add_put_twin(ModDesk& d) {
  const InstrumentRef twin = *d.instruments.find(kPutOption);
  ASSERT_TRUE(d.instruments.put(kPutOption2, twin));
  d.tick(kPutOption2, rupees(100));
  d.mark(kPutOption2, rupees(100));
}

// Rule 18 alone, with the facts evaluate_modify gives a modify.
Outcome rule18_of_modify(const ModDesk& d, const OrderDetails& o, bool pure_cut, bool opening = false) {
  const auto rules = all_rules();
  const auto found = std::ranges::find(rules, RuleCode::kShortOpt, &Rule::code);
  const GateFacts facts{.now = d.clock.now(),
                        .monotonic = d.clock.monotonic(),
                        .opening = opening,
                        .instrument = d.instruments.find(o.instrument_id),
                        .account = std::as_const(d.ctx).accounts.find(o.account_id),
                        .modify = true,
                        .pure_cut = pure_cut};
  return found->eval(d.ctx, o, facts);
}

// Paper or live, with the order in the book's working totals (M2.6) or not (today), and with none or one lot
// of it filled already.
struct UncoverSetup {
  bool live{false};
  bool counted{false};
  std::int32_t filled{0};
};
constexpr std::array<UncoverSetup, 8> kUncoverSetups{{{.live = false, .counted = false, .filled = 0},
                                                      {.live = false, .counted = true, .filled = 0},
                                                      {.live = true, .counted = false, .filled = 0},
                                                      {.live = true, .counted = true, .filled = 0},
                                                      {.live = false, .counted = false, .filled = kOneLot},
                                                      {.live = false, .counted = true, .filled = kOneLot},
                                                      {.live = true, .counted = false, .filled = kOneLot},
                                                      {.live = true, .counted = true, .filled = kOneLot}}};

class CutOfAHedge : public testing::TestWithParam<std::tuple<std::size_t, oms::OrderType>> {
 protected:
  [[nodiscard]] static const UncoverCase& test_case() { return kUncoverCases.at(std::get<0>(GetParam())); }
  [[nodiscard]] static oms::OrderType type() { return std::get<1>(GetParam()); }
  [[nodiscard]] static bool is_stop() {
    return type() == oms::OrderType::kSl || type() == oms::OrderType::kSlM;
  }
  [[nodiscard]] static bool has_price() {
    return type() == oms::OrderType::kLimit || type() == oms::OrderType::kSl;
  }
  // Holds the book and gives the order with two lots working. What it has filled already is in its qty, and
  // in the book: the cover was that much bigger before.
  static oms::Order two_lots(ModDesk& d, const UncoverSetup& setup) {
    add_put_twin(d);
    const UncoverCase& c = test_case();
    d.fill(c.side == Side::kSell ? Side::kBuy : Side::kSell, (4 * kLot) + setup.filled, rupees(100), c.cover);
    if (setup.filled != 0) {
      d.fill(c.side, setup.filled, rupees(100), c.cover);
    }
    d.fill(Side::kSell, 4 * kLot, rupees(100), c.shorted);
    OrderDetails o = setup.live ? d.live_order() : d.order();
    o.instrument_id = c.cover;
    o.side = c.side;
    o.qty = (2 * kOneLot) + setup.filled;
    o.order_type = type();
    o.price = has_price() ? mirrored(is_stop() ? rupees(102) : rupees(100), c.side) : std::nullopt;
    o.trigger_price = is_stop() ? mirrored(rupees(101), c.side) : std::nullopt;
    const OrderStatus status = setup.filled != 0 ? OrderStatus::kPartiallyFilled : OrderStatus::kOpen;
    return setup.counted ? d.working(o, status, setup.filled) : ModDesk::unseeded(o, status, setup.filled);
  }
  // The qty that cuts the order to one lot working.
  static std::int32_t cut_qty(const oms::Order& order) { return order.filled_qty + kOneLot; }
  // The same order, new, at one lot: what the cut leaves working.
  static OrderDetails one_lot(const oms::Order& order) {
    OrderDetails o = order.details;
    o.qty = kOneLot;
    return o;
  }
};

TEST_P(CutOfAHedge, IsApprovedWithNoWarningThoughWhatIsLeftWouldStillUncoverAShort) {
  for (const UncoverSetup& setup : kUncoverSetups) {
    SCOPED_TRACE(testing::Message() << "live " << setup.live << ", counted " << setup.counted << ", filled "
                                    << setup.filled);
    ModDesk d;
    const oms::Order o = two_lots(d, setup);
    for (const bool stale : {false, true}) {
      SCOPED_TRACE(testing::Message() << "stale " << stale);
      if (stale) {
        d.clock.advance(kLtpMaxAge + 1);
        // R-FAT-FINGER or R-ORDER-VALUE refuses a new order on a stale LTP first, so ask rule 18 itself.
        const Outcome alone = d.check_reducing(RuleCode::kShortOpt, one_lot(o));
        EXPECT_EQ(alone.verdict, Verdict::kReject);
        EXPECT_EQ(alone.reason, RuleReason::kUncover);
      } else {
        EXPECT_EQ(refusal(d.gate.evaluate(d.ctx, one_lot(o)).rejection), kUncoverText);
      }
      const ModifyDecision cut = d.modify(o, {.qty = cut_qty(o)});
      EXPECT_EQ(refusal(cut.rejection), "approved");
      EXPECT_TRUE(cut.approved.has_value());
      EXPECT_EQ(cut.warning_count, 0U);
    }
  }
}

TEST_P(CutOfAHedge, AnyOtherModifyIsStillRefusedAsUncovering) {
  for (const UncoverSetup& setup : kUncoverSetups) {
    SCOPED_TRACE(testing::Message() << "live " << setup.live << ", counted " << setup.counted << ", filled "
                                    << setup.filled);
    ModDesk d;
    const oms::Order o = two_lots(d, setup);
    EXPECT_EQ(refusal(d.modify(o, {.qty = o.details.qty + kOneLot}).rejection), kUncoverText);  // a raise
    if (has_price()) {
      const std::optional<Price> own = o.details.price;
      const std::optional<Price> moved = mirrored(rupees(103), test_case().side);
      EXPECT_EQ(refusal(d.modify(o, {.price = moved}).rejection), kUncoverText);
      EXPECT_EQ(refusal(d.modify(o, {.qty = cut_qty(o), .price = own}).rejection), kUncoverText);
      EXPECT_EQ(refusal(d.modify(o, {.qty = cut_qty(o), .price = moved}).rejection), kUncoverText);
    }
    if (is_stop()) {
      const std::optional<Price> own = o.details.trigger_price;
      const std::optional<Price> moved = mirrored(paise(10'150), test_case().side);
      EXPECT_EQ(refusal(d.modify(o, {.trigger = moved}).rejection), kUncoverText);
      EXPECT_EQ(refusal(d.modify(o, {.qty = cut_qty(o), .trigger = own}).rejection), kUncoverText);
      EXPECT_EQ(refusal(d.modify(o, {.qty = cut_qty(o), .trigger = moved}).rejection), kUncoverText);
    }
  }
}

TEST_P(CutOfAHedge, IsStillRefusedWithNoPositionsLoaded) {
  for (const UncoverSetup& setup : kUncoverSetups) {
    SCOPED_TRACE(testing::Message() << "live " << setup.live << ", counted " << setup.counted << ", filled "
                                    << setup.filled);
    ModDesk d;
    const oms::Order o = two_lots(d, setup);
    d.sb.set_positions_loaded(false);
    EXPECT_EQ(refusal(d.modify(o, {.qty = cut_qty(o)}).rejection), "R-DATA-MISSING:positions");
    // An earlier rule says so in the full chain; rule 18 does too, asked alone.
    EXPECT_TRUE(names(rule18_of_modify(d, one_lot(o), /*pure_cut=*/true), DataSource::kPositions));
  }
}

INSTANTIATE_TEST_SUITE_P(ModifyGate, CutOfAHedge,
                         testing::Combine(testing::Range(std::size_t{0}, kUncoverCases.size()),
                                          testing::Values(oms::OrderType::kLimit, oms::OrderType::kMarket,
                                                          oms::OrderType::kSl, oms::OrderType::kSlM)),
                         [](const testing::TestParamInfo<CutOfAHedge::ParamType>& info) {
                           const oms::OrderType type = std::get<1>(info.param);
                           const std::string_view suffix = type == oms::OrderType::kLimit    ? "Limit"
                                                           : type == oms::OrderType::kMarket ? "Market"
                                                           : type == oms::OrderType::kSl     ? "Sl"
                                                                                             : "SlM";
                           return std::string(kUncoverCases.at(std::get<0>(info.param)).name) +
                                  std::string(suffix);
                         });

// Rule 18 on its own, because earlier rules refuse these first in the full chain: the skip is only of the
// uncover check.
TEST(PureCutGate, RuleShortOptStillRefusesACutOfAnUnknownInstrumentAndAnOpeningShortWithNoCover) {
  const ModDesk d;
  OrderDetails unknown = d.option_order(Side::kSell, kOneLot, false);
  unknown.instrument_id = 31;  // not in the master
  EXPECT_EQ(rule18_of_modify(d, unknown, /*pure_cut=*/true).verdict, Verdict::kReject);
  // The gate never calls a pure cut opening once positions are loaded; if it did, cover would be asked for.
  const OrderDetails bare = d.option_order(Side::kSell, kOneLot, false);
  const Outcome out = rule18_of_modify(d, bare, /*pure_cut=*/true, /*opening=*/true);
  EXPECT_EQ(out.verdict, Verdict::kReject);
  EXPECT_EQ(out.reason, RuleReason::kNoCover);
}

TEST(PureCutGate, ANewOpeningShortWithNoCoverIsStillRefusedNoCover) {
  for (const bool live : {false, true}) {
    ModDesk d;
    d.fresh_greeks_all();
    const OrderDetails bare = d.option_order(Side::kSell, kOneLot, live);
    EXPECT_EQ(refusal(d.gate.evaluate(d.ctx, bare).rejection), "R-SHORT-OPT:no-cover");
  }
}

// One underlying's calls, puts and futures, a random position in each. Every option has fresh Greeks: a live
// future sold through flat is opening, and rule 17 would refuse it for them before rule 18 is asked.
void random_hedged_book(ModDesk& d) {
  for (const std::int64_t id : {kOption, kOption2, kCallFar, kPutOption, kPutOption2, kFarPut, kHedgeFut,
                                kHedgeFutNear, kHedgeFut25}) {
    const auto lots = *rc::gen::inRange<std::int64_t>(-3, 5);
    if (lots != 0) {
      const std::int64_t units = std::abs(lots) * d.instruments.find(id)->lot_size;
      d.fill(lots > 0 ? Side::kBuy : Side::kSell, units, rupees(100), id);
    }
    if (d.instruments.find(id)->segment == Segment::kOpt) {
      ASSERT_TRUE(
          d.sb.set_greeks(id, {.delta = 50 * kRupee, .vega = 2 * kRupee, .as_of = d.clock.monotonic()}));
    }
  }
}

// Whatever is held, and whatever the order: a pure cut is never refused as uncovering, while a new order for
// what the cut leaves is refused exactly when the book says it uncovers.
TEST(PureCutGate, IsNeverRefusedAsUncoveringThoughTheSameQtyNewIsWheneverItUncovers) {
  int uncovering = 0;
  int covered = 0;
  const bool ok = rc::check([&] {
    ModDesk d;
    add_put_twin(d);
    random_hedged_book(d);
    OrderDetails details = *rc::gen::arbitrary<bool>() ? d.live_order() : d.order();
    details.instrument_id = *rc::gen::element(kOption, kPutOption, kHedgeFut, kHedgeFutNear, kHedgeFut25);
    const InstrumentRef& traded = *d.instruments.find(details.instrument_id);
    const bool option = traded.segment == Segment::kOpt;
    details.side = option ? Side::kSell : *rc::gen::element(Side::kBuy, Side::kSell);
    if (*rc::gen::arbitrary<bool>()) {
      details.order_type = oms::OrderType::kMarket;
      details.price.reset();
    }
    const auto lots = *rc::gen::inRange<std::int32_t>(2, 7);
    const auto left = *rc::gen::inRange<std::int32_t>(1, lots);
    details.qty = lots * traded.lot_size;
    const oms::Order order = *rc::gen::arbitrary<bool>() ? d.working(details) : ModDesk::unseeded(details);

    OrderDetails fresh = details;
    fresh.qty = left * traded.lot_size;
    // An option sold beyond what is held opens a short: that asks for cover of its own, not this check.
    if (!option || RiskGate::reduces(d.ctx, fresh)) {
      const bool uncovers = d.sb.uncover(kAccount, fresh.instrument_id, fresh.side, fresh.qty).uncovers;
      const GateDecision as_new = d.gate.evaluate(d.ctx, fresh);
      RC_ASSERT((refusal(as_new.rejection) == kUncoverText) == uncovers);
      ++(uncovers ? uncovering : covered);
    }
    if (*rc::gen::arbitrary<bool>()) {
      d.clock.advance(kLtpMaxAge + 1);
    }
    const ModifyDecision cut = d.modify(order, {.qty = fresh.qty});
    RC_ASSERT(refusal(cut.rejection) == "approved");
    RC_ASSERT(cut.warning_count == 0U);
  });
  EXPECT_TRUE(ok);
  EXPECT_GT(uncovering, 0);
  EXPECT_GT(covered, 0);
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
  EXPECT_EQ(a.judged(), (ModifyBasis{.qty = 10, .price = rupees(100)}));  // before the modify
  EXPECT_EQ(a.stamp(), out.stamp);
  EXPECT_EQ(a.stamp().ts, d.clock.now());
  EXPECT_FALSE(a.spent());
  ApprovedModify moved = std::move(*out.approved);
  EXPECT_TRUE(out.approved->spent());
  EXPECT_EQ(out.approved->order().qty, 0);  // nothing sendable is left behind
  EXPECT_TRUE(out.approved->broker_order_id().empty());
  EXPECT_EQ(out.approved->judged(), ModifyBasis{});
  EXPECT_FALSE(moved.spent());
  EXPECT_EQ(moved.judged(), (ModifyBasis{.qty = 10, .price = rupees(100)}));
  // The router's queue moves its entries by assignment: over an approval for an order with another qty, price
  // and trigger, so that nothing of it can pass for what was moved in.
  OrderDetails stop = d.buy(20);
  stop.order_type = oms::OrderType::kSl;
  stop.price = rupees(102);
  stop.trigger_price = rupees(101);
  ModifyDecision other = d.modify(d.working(stop), {.qty = 6});
  ASSERT_TRUE(other.approved.has_value());
  ASSERT_EQ(other.approved->judged(), (ModifyBasis{.qty = 20, .price = rupees(102), .trigger = rupees(101)}));
  *other.approved = std::move(moved);
  EXPECT_EQ(other.approved->order().qty, 7);
  EXPECT_EQ(other.approved->judged(), (ModifyBasis{.qty = 10, .price = rupees(100)}));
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

  // A new order through the gate and the router to the broker, `wait` after its approval. Not acked: SENT.
  oms::OrderHandle send(const OrderDetails& details, Nanos wait = 0) {
    GateDecision decision = gate.evaluate(ctx, details);
    EXPECT_TRUE(decision.approved.has_value());
    const oms::OrderHandle h = oms.create(details).value();
    EXPECT_TRUE(router.submit(h, std::move(*decision.approved)).has_value());
    clock.advance(wait);
    EXPECT_EQ(router.poll(), 1U);
    EXPECT_EQ(oms.order(h).status, OrderStatus::kSent);
    return h;
  }
  // The same, then the broker's ack.
  oms::OrderHandle place(const OrderDetails& details, Nanos wait = 0) {
    const oms::OrderHandle h = send(details, wait);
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

// ---- an approval is good only for the order it was judged against (M2.5c2a-replay) ----

// What a modify can change, as one side holds it.
struct Terms {
  std::int32_t qty{0};
  std::optional<Price> price;
  std::optional<Price> trigger;
  bool operator==(const Terms&) const = default;
};
Terms terms_of(const OrderDetails& o) { return {.qty = o.qty, .price = o.price, .trigger = o.trigger_price}; }

struct ReplayDesk : PaperDesk {
  static OrderDetails named(OrderDetails details, std::uint8_t id) {
    details.id = id_of(id);
    EXPECT_TRUE(details.client_order_id.assign("replay-" + std::to_string(id)));
    return details;
  }
  [[nodiscard]] Terms at_broker(oms::OrderHandle h) {
    const auto found = sim().find_by_tag(oms::broker_tag(oms.order(h).details.client_order_id.view(), 20));
    EXPECT_TRUE(found.has_value() && found->size() == 1U);
    const oms::BrokerOrderView& view = found->at(0);
    return {.qty = view.qty, .price = view.price, .trigger = view.trigger_price};
  }
  [[nodiscard]] Terms at_oms(oms::OrderHandle h) const { return terms_of(oms.order(h).details); }
  [[nodiscard]] ApprovedModify approve(oms::OrderHandle h, const ModifyRequest& request) {
    ModifyDecision decision = gate.evaluate_modify(ctx, oms.order(h), request);
    EXPECT_EQ(refusal(decision.rejection), "approved");
    return std::move(decision.approved).value();
  }
  // Through the router to the broker, and its confirm back.
  void confirm(oms::OrderHandle h, ApprovedModify approval) {
    const Terms want = terms_of(approval.order());
    const std::uint64_t before = sim().stats().modifies;
    const auto accepted = router.modify(h, std::move(approval));
    ASSERT_TRUE(accepted.has_value()) << accepted.error().detail;
    router.poll();
    pump();
    ASSERT_EQ(sim().stats().modifies, before + 1);
    ASSERT_EQ(at_oms(h), want);
    ASSERT_EQ(at_broker(h), want);
    ASSERT_FALSE(oms.order(h).modify_out);
  }
  // The approval is young enough, but its order has changed: refused, with nothing recorded, queued or sent.
  void expect_refused_as_changed(oms::OrderHandle h, ApprovedModify approval) {
    ASSERT_LE(clock.monotonic() - approval.stamp().monotonic, oms::kDefaultApprovalMaxAge);
    const Terms order = at_oms(h);
    const std::size_t events = sink.events.size();
    const std::uint64_t answered = sim().stats().modifies + sim().stats().modify_rejects;
    const std::uint64_t counted = router.changed_modify_approvals();
    const auto result = router.modify(h, std::move(approval));
    EXPECT_FALSE(result.has_value());
    if (!result.has_value()) {
      EXPECT_EQ(result.error().code, ErrorCode::kApprovalStale);
      EXPECT_EQ(result.error().detail, oms::kModifyOrderChanged);
    }
    EXPECT_EQ(router.changed_modify_approvals(), counted + 1);
    EXPECT_EQ(router.stale_modify_approvals(), 0U);
    router.poll();
    pump();
    EXPECT_EQ(at_oms(h), order);
    EXPECT_EQ(at_broker(h), order);
    EXPECT_EQ(sink.events.size(), events);
    EXPECT_EQ(sim().stats().modifies + sim().stats().modify_rejects, answered);
    EXPECT_FALSE(oms.order(h).modify_out);
  }
};

// An approval taken first, then another that the broker confirms, on an order for 10. Prices and triggers are
// a buy's.
struct ReplayCase {
  std::string_view name;
  oms::OrderType type{oms::OrderType::kLimit};
  bool stale{false};  // the LTP is stale from before the order reaches the broker
  ModifyRequest old_one;
  ModifyRequest confirmed;
};
constexpr std::array<ReplayCase, 14> kReplayCases{{
    {.name = "LimitCuts", .old_one = {.qty = 5}, .confirmed = {.qty = 3}},
    {.name = "LimitCutsStaleLtp", .stale = true, .old_one = {.qty = 5}, .confirmed = {.qty = 3}},
    {.name = "MarketCutsStaleLtp",
     .type = oms::OrderType::kMarket,
     .stale = true,
     .old_one = {.qty = 5},
     .confirmed = {.qty = 3}},
    {.name = "SlMCutsStaleLtp",
     .type = oms::OrderType::kSlM,
     .stale = true,
     .old_one = {.qty = 5},
     .confirmed = {.qty = 3}},
    {.name = "LimitCutNamingItsPriceThenAReprice",
     .old_one = {.qty = 5, .price = rupees(99)},
     .confirmed = {.price = rupees(98)}},
    {.name = "LimitPureCutThenAReprice", .old_one = {.qty = 5}, .confirmed = {.price = rupees(98)}},
    {.name = "LimitRepriceThenACut", .old_one = {.price = rupees(98)}, .confirmed = {.qty = 3}},
    {.name = "LimitRaiseThenACut", .old_one = {.qty = 12}, .confirmed = {.qty = 3}},
    {.name = "LimitCutThenARaise", .old_one = {.qty = 5}, .confirmed = {.qty = 12}},
    {.name = "SlCutNamingItsTriggerThenATriggerMove",
     .type = oms::OrderType::kSl,
     .old_one = {.qty = 5, .trigger = rupees(101)},
     .confirmed = {.trigger = paise(10'150)}},
    {.name = "SlPureCutThenATriggerMove",
     .type = oms::OrderType::kSl,
     .old_one = {.qty = 5},
     .confirmed = {.trigger = paise(10'150)}},
    {.name = "SlRepriceThenATriggerMove",
     .type = oms::OrderType::kSl,
     .old_one = {.price = rupees(103)},
     .confirmed = {.trigger = paise(10'150)}},
    {.name = "SlMPureCutThenATriggerMove",
     .type = oms::OrderType::kSlM,
     .old_one = {.qty = 5},
     .confirmed = {.trigger = paise(10'150)}},
    {.name = "SlMTriggerMoveThenACut",
     .type = oms::OrderType::kSlM,
     .old_one = {.trigger = paise(10'150)},
     .confirmed = {.qty = 3}},
}};

class ModifyReplay : public testing::TestWithParam<std::tuple<std::size_t, Side>> {
 protected:
  [[nodiscard]] static const ReplayCase& test_case() { return kReplayCases.at(std::get<0>(GetParam())); }
  [[nodiscard]] static Side side() { return std::get<1>(GetParam()); }
  [[nodiscard]] static ModifyRequest request(const ModifyRequest& buy) {
    return {.qty = buy.qty, .price = mirrored(buy.price, side()), .trigger = mirrored(buy.trigger, side())};
  }
  // 10 of the equity, resting away from the LTP of 100. A MARKET order rests only because the LTP is stale.
  static oms::OrderHandle place(ReplayDesk& d) {
    const oms::OrderType type = test_case().type;
    OrderDetails o = unpriced_order(d, type, side());
    if (type == oms::OrderType::kLimit) {
      o.price = mirrored(rupees(99), side());
    } else if (type == oms::OrderType::kSl) {
      o.trigger_price = mirrored(rupees(101), side());
      o.price = mirrored(rupees(102), side());
    }
    return d.place(ReplayDesk::named(o, 41), test_case().stale ? kLtpMaxAge + 1 : Nanos{0});
  }
};

TEST_P(ModifyReplay, AnApprovalIsRefusedOnceAnotherModifyHasChangedTheOrder) {
  ReplayDesk d;
  const oms::OrderHandle h = place(d);
  ApprovedModify old_one = d.approve(h, request(test_case().old_one));
  d.clock.advance(oms::kDefaultApprovalMaxAge / 2);
  ASSERT_NO_FATAL_FAILURE(d.confirm(h, d.approve(h, request(test_case().confirmed))));
  d.clock.advance(oms::kDefaultApprovalMaxAge / 2);  // still as old as an approval may be
  d.expect_refused_as_changed(h, std::move(old_one));
  EXPECT_EQ(d.oms.illegal_transitions(), 0U);
}

// The control: the same two changes, each approved after the one before it was confirmed.
TEST_P(ModifyReplay, TheSameModifyApprovedAfterTheChangeIsAccepted) {
  ReplayDesk d;
  const oms::OrderHandle h = place(d);
  ASSERT_NO_FATAL_FAILURE(d.confirm(h, d.approve(h, request(test_case().confirmed))));
  ModifyRequest again = request(test_case().old_one);
  if (test_case().stale) {
    again.qty = 2;  // back up to 5 would be a raise, which needs the fresh LTP
  }
  ASSERT_NO_FATAL_FAILURE(d.confirm(h, d.approve(h, again)));
  EXPECT_EQ(d.router.changed_modify_approvals(), 0U);
  EXPECT_EQ(d.oms.illegal_transitions(), 0U);
}

INSTANTIATE_TEST_SUITE_P(ModifyEndToEnd, ModifyReplay,
                         testing::Combine(testing::Range(std::size_t{0}, kReplayCases.size()),
                                          testing::Values(Side::kBuy, Side::kSell)),
                         [](const testing::TestParamInfo<ModifyReplay::ParamType>& info) {
                           return std::string(kReplayCases.at(std::get<0>(info.param)).name) +
                                  (std::get<1>(info.param) == Side::kBuy ? "Buy" : "Sell");
                         });

// D-63 lets a cut be approved that still uncovers a short, so a replayed one would go out as a raise that
// does: a hedge sell of three lots, with the shorts opened after it was placed.
class HedgeReplay : public testing::TestWithParam<std::size_t> {};

TEST_P(HedgeReplay, ACutOfAHedgeCantGoOutAsARaiseThatUncoversAShort) {
  const UncoverCase& c = kUncoverCases.at(GetParam());
  ReplayDesk d;
  add_put_twin(d);
  d.fill(c.side == Side::kSell ? Side::kBuy : Side::kSell, 4 * kLot, rupees(100), c.cover);
  OrderDetails o = d.order();
  o.instrument_id = c.cover;
  o.side = c.side;
  o.qty = 3 * kOneLot;
  o.price = c.side == Side::kBuy ? rupees(99) : rupees(101);  // rests away from the LTP of 100
  const oms::OrderHandle h = d.place(ReplayDesk::named(o, 42));
  d.fill(Side::kSell, 4 * kLot, rupees(100), c.shorted);

  ApprovedModify to_two = d.approve(h, {.qty = 2 * kOneLot});
  ASSERT_NO_FATAL_FAILURE(d.confirm(h, d.approve(h, {.qty = kOneLot})));
  // Asked for now, it is a raise that the gate refuses.
  EXPECT_EQ(refusal(d.gate.evaluate_modify(d.ctx, d.oms.order(h), {.qty = 2 * kOneLot}).rejection),
            kUncoverText);
  d.expect_refused_as_changed(h, std::move(to_two));
  EXPECT_EQ(d.oms.illegal_transitions(), 0U);
}

INSTANTIATE_TEST_SUITE_P(ModifyEndToEnd, HedgeReplay, testing::Range(std::size_t{0}, kUncoverCases.size()),
                         [](const testing::TestParamInfo<std::size_t>& info) {
                           return std::string(kUncoverCases.at(info.param).name);
                         });

TEST(ModifyEndToEnd, AnApprovalForAnotherOrderSaysSoWhateverEitherOrderIsNow) {
  ReplayDesk d;
  OrderDetails details = d.buy(10);
  details.price = rupees(99);
  const oms::OrderHandle a = d.place(ReplayDesk::named(details, 43));
  d.clock.advance(2 * kNanosPerSecond);  // past the R-DUP window
  const oms::OrderHandle b = d.place(ReplayDesk::named(details, 44));
  const auto expect_other = [&](ApprovedModify approval) {
    const std::size_t events = d.sink.events.size();
    const auto result = d.router.modify(b, std::move(approval));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::kInvalidArgument);
    EXPECT_EQ(result.error().detail, "router: the modify approval is for another order");
    EXPECT_EQ(d.sink.events.size(), events);
  };
  expect_other(d.approve(a, {.qty = 5}));  // the two are alike but for their ids
  ApprovedModify for_a = d.approve(a, {.qty = 5});
  ASSERT_NO_FATAL_FAILURE(d.confirm(b, d.approve(b, {.qty = 3})));
  expect_other(std::move(for_a));  // and now they differ in qty too
  EXPECT_EQ(d.router.changed_modify_approvals(), 0U);
}

TEST(ModifyEndToEnd, AFillSinceTheApprovalIsNotAChange) {
  ReplayDesk d;
  OrderDetails details = d.buy(12);
  details.price = rupees(99);
  const oms::OrderHandle h = d.place(ReplayDesk::named(details, 45));
  ApprovedModify to_eight = d.approve(h, {.qty = 8});
  ApprovedModify to_four = d.approve(h, {.qty = 4});
  d.market_tick(kEquity, paise(9'895));  // through 99: one chunk of 4
  d.pump();
  ASSERT_EQ(d.oms.order(h).filled_qty, 4);
  d.market_tick(kEquity, rupees(100));  // so the modify's own look at the market fills nothing

  // Nothing would be left to work: refused by the OMS as before, and not as a changed order.
  const std::size_t events = d.sink.events.size();
  const auto late = d.router.modify(h, std::move(to_four));
  ASSERT_FALSE(late.has_value());
  EXPECT_EQ(late.error().code, ErrorCode::kInvalidArgument);
  EXPECT_EQ(d.sink.events.size(), events);

  ASSERT_NO_FATAL_FAILURE(d.confirm(h, std::move(to_eight)));
  EXPECT_EQ(d.oms.order(h).filled_qty, 4);
  EXPECT_EQ(d.oms.order(h).status, OrderStatus::kPartiallyFilled);
  EXPECT_EQ(d.router.changed_modify_approvals(), 0U);
}

// Another modify the broker confirmed that didn't go through this router. Nothing does that today (see
// OrderRouter::record_held): it stands for any way the order's values could change under a held modify.
void change_behind_the_router(PaperDesk& d, oms::OrderHandle h, const ModifyRequest& to) {
  ASSERT_TRUE(d.oms
                  .apply(h, oms::OrderEvent::kModifyRequest,
                         {.modified_qty = to.qty, .modified_price = to.price, .modified_trigger = to.trigger})
                  .has_value());
  ASSERT_TRUE(d.oms.apply(h, oms::OrderEvent::kModifyConfirm).has_value());
}

TEST(ModifyEndToEnd, AHeldModifyIsDroppedUnrecordedIfTheOrderChangedBeforeItCouldBeRecorded) {
  for (const ModifyRequest& change : {ModifyRequest{.qty = 3}, ModifyRequest{.price = rupees(98)}}) {
    SCOPED_TRACE(testing::Message() << "qty " << change.qty);
    ReplayDesk d;
    OrderDetails details = d.buy(10);
    details.price = rupees(99);
    const oms::OrderHandle h = d.send(ReplayDesk::named(details, 46));
    ASSERT_TRUE(d.router.modify(h, d.approve(h, {.qty = 5})).has_value());
    EXPECT_EQ(d.router.modifies_queued(), 1U);
    d.pump();  // the ack
    ASSERT_EQ(d.oms.order(h).status, OrderStatus::kOpen);
    ASSERT_NO_FATAL_FAILURE(change_behind_the_router(d, h, change));
    const Terms changed = d.at_oms(h);
    const std::size_t events = d.sink.events.size();

    d.router.poll();
    d.pump();
    EXPECT_EQ(d.router.modifies_queued(), 0U);
    EXPECT_EQ(d.router.changed_modify_approvals(), 1U);
    EXPECT_EQ(d.router.modifies_dropped(), 1U);
    EXPECT_EQ(d.router.modifies_sent(), 0U);
    EXPECT_EQ(d.sink.events.size(), events);
    EXPECT_EQ(d.at_oms(h), changed);
    EXPECT_EQ(d.at_broker(h).qty, 10);  // the sim never heard of either
    EXPECT_EQ(d.sim().stats().modifies, 0U);
  }
}

TEST(ModifyEndToEnd, AHeldModifyOfAnUnchangedOrderIsRecordedAndSentAfterTheAckAndAFill) {
  ReplayDesk d;
  OrderDetails details = d.buy(12);
  details.price = rupees(99);
  const oms::OrderHandle h = d.send(ReplayDesk::named(details, 47));
  ASSERT_TRUE(d.router.modify(h, d.approve(h, {.qty = 8})).has_value());
  d.market_tick(kEquity, paise(9'895));  // a chunk of 4
  d.pump();
  ASSERT_EQ(d.oms.order(h).filled_qty, 4);
  d.market_tick(kEquity, rupees(100));
  d.router.poll();
  d.pump();
  EXPECT_EQ(d.oms.order(h).details.qty, 8);
  EXPECT_EQ(d.at_broker(h).qty, 8);
  EXPECT_EQ(d.router.modifies_sent(), 1U);
  EXPECT_EQ(d.router.changed_modify_approvals(), 0U);
}

// A recorded modify waits for its request to be durable and for a token. If the OMS takes an answer for it
// meanwhile, the order is no longer the one it was judged against, and it is never sent.
struct AnsweredDesk : ReplayDesk {
  oms::OrderHandle h{0};
  AnsweredDesk() {
    OrderDetails details = buy(10);
    details.price = rupees(99);
    h = place(named(details, 49));
  }
  // Recorded, and not polled, so not sent.
  void record(const ModifyRequest& request) {
    const std::uint64_t sent = router.modifies_sent();
    ASSERT_TRUE(router.modify(h, approve(h, request)).has_value());
    ASSERT_EQ(oms.order(h).status, OrderStatus::kModifyPending);
    ASSERT_EQ(router.modifies_sent(), sent);
  }
  // The OMS has the answer. What is left is dropped, with nothing recorded or sent, and the two sides agree.
  void expect_dropped(std::int32_t qty) {
    ASSERT_FALSE(oms.order(h).modify_out);
    const std::size_t events = sink.events.size();
    const std::uint64_t sent = router.modifies_sent();
    const std::uint64_t dropped = router.modifies_dropped();
    router.poll();
    pump();
    router.poll();
    EXPECT_EQ(router.modifies_sent(), sent);
    EXPECT_EQ(router.modifies_dropped(), dropped + 1);
    EXPECT_EQ(router.modifies_queued(), 0U);
    EXPECT_EQ(sink.events.size(), events);
    EXPECT_EQ(at_oms(h).qty, qty);
    EXPECT_EQ(at_broker(h).qty, qty);
    EXPECT_EQ(oms.illegal_transitions(), 0U);
  }
};

TEST(ModifyEndToEnd, ALateConfirmOfAnEarlierCutStopsTheRecordedOneFromGoingOutAsARaise) {
  AnsweredDesk d;
  // The broker applies a cut to 3, but it is recorded as rejected: the OMS still has 10.
  ASSERT_NO_FATAL_FAILURE(d.record({.qty = 3}));
  d.router.poll();
  ASSERT_EQ(d.at_broker(d.h).qty, 3);
  while (d.sim().peek_event() != nullptr) {
    d.sim().discard_event();
  }
  ASSERT_TRUE(d.oms.apply(d.h, oms::OrderEvent::kModifyReject, {.reason_code = "TIMEOUT"}).has_value());
  ASSERT_EQ(d.at_oms(d.h).qty, 10);

  d.ctx.kill.block(KillSwitch::Scope::kAccount, kAccount);
  ASSERT_NO_FATAL_FAILURE(d.record({.qty = 5}));  // a pure cut of 10 passes a kill
  ASSERT_TRUE(d.oms.apply(d.h, oms::OrderEvent::kModifyConfirm, {.modified_qty = 3}).has_value());
  d.expect_dropped(3);
}

TEST(ModifyEndToEnd, ARecordedModifyIsNotSentAfterARecoverSettledItsOrder) {
  for (const std::int32_t qty : {5, 15}) {
    SCOPED_TRACE(testing::Message() << "qty " << qty);
    AnsweredDesk d;
    ASSERT_NO_FATAL_FAILURE(d.record({.qty = qty}));
    static_cast<void>(d.router.recover(d.h, d.sim()));  // the broker's book, still at 10, is the answer
    d.expect_dropped(10);
  }
}

TEST(ModifyEndToEnd, ARecordedRaiseIsNotSentAfterAReject) {
  AnsweredDesk d;
  ASSERT_NO_FATAL_FAILURE(d.record({.qty = 15}));
  ASSERT_TRUE(d.oms.apply(d.h, oms::OrderEvent::kModifyReject, {.reason_code = "RMS"}).has_value());
  d.expect_dropped(10);
}

// The control: a fill moves the status on while the modify is still unanswered, and it is sent.
TEST(ModifyEndToEnd, ARecordedModifyIsStillSentAfterAFillMovedTheStatus) {
  AnsweredDesk d;
  ASSERT_NO_FATAL_FAILURE(d.record({.qty = 8}));
  d.market_tick(kEquity, paise(9'895));  // a chunk of 4
  d.pump();
  d.market_tick(kEquity, rupees(100));
  ASSERT_EQ(d.oms.order(d.h).status, OrderStatus::kPartiallyFilled);
  ASSERT_TRUE(d.oms.order(d.h).modify_out);
  d.router.poll();
  d.pump();
  EXPECT_EQ(d.router.modifies_sent(), 1U);
  EXPECT_EQ(d.router.modifies_dropped(), 0U);
  EXPECT_EQ(d.at_oms(d.h).qty, 8);
  EXPECT_EQ(d.at_broker(d.h).qty, 8);
}

TEST(ModifyEndToEnd, AnApprovalBothChangedAndTooOldCountsOnlyAsChanged) {
  AnsweredDesk d;
  ApprovedModify old_one = d.approve(d.h, {.qty = 5});
  ASSERT_NO_FATAL_FAILURE(d.confirm(d.h, d.approve(d.h, {.qty = 3})));
  d.clock.advance(oms::kDefaultApprovalMaxAge + 1);
  const auto result = d.router.modify(d.h, std::move(old_one));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().detail, oms::kModifyOrderChanged);
  EXPECT_EQ(d.router.changed_modify_approvals(), 1U);
  EXPECT_EQ(d.router.stale_modify_approvals(), 0U);
}

// Random approvals, sends, broker answers, fills and changes from elsewhere. The test keeps its own copy of
// the order's values, from the event log alone, and of what they were at each approval (by its stamp).
class ReplaySequence {
 public:
  struct Totals {
    int recorded{0};
    int refused{0};
    int dropped{0};
    int filled{0};
    int strays{0};
  };
  explicit ReplaySequence(Totals& totals) : totals_(&totals) {
    d_.ctx.accounts.find(kAccount)->ops_cap = oms::kMaxOpsCap;
    OrderDetails o = d_.buy(kFirst.qty);
    o.order_type = oms::OrderType::kSl;
    o.price = kFirst.price;
    o.trigger_price = kFirst.trigger;
    h_ = d_.send(ReplayDesk::named(o, 48));  // unacked: the first modifies are held
  }
  // A modify held for the ack, then a change before the poll that would record it: rare by chance alone.
  void hold_then_change() {
    approve();
    if (!held_.empty()) {
      send();
    }
    d_.pump();
    change();
    check_events();
  }
  void step() {
    d_.clock.advance(kNanosPerSecond / 100);  // 10 ms, so each approval has its own stamp
    d_.tick(kEquity, rupees(100), d_.clock.monotonic());
    const auto action =
        *rc::gen::weightedElement<int>({{12, 0}, {12, 1}, {8, 2}, {8, 3}, {1, 4}, {4, 5}, {3, 6}});
    if (action == 0) {
      approve();
    } else if (action == 1 && !held_.empty()) {
      send();
    } else if (action == 2) {
      poll();
    } else if (action == 3) {
      d_.pump();
    } else if (action == 4) {
      d_.market_tick(kEquity, paise(10'101));  // through the trigger: a chunk of 4 fills
      d_.market_tick(kEquity, rupees(100));
    } else if (action == 5) {
      change();
    } else if (action == 6) {
      stray_answer();
    }
    check_events();
  }
  [[nodiscard]] bool working() const { return !oms::is_terminal(d_.oms.order(h_).status); }
  void finish() {
    totals_->filled += d_.oms.order(h_).filled_qty > 0 ? 1 : 0;
    RC_ASSERT(d_.oms.illegal_transitions() == 0U);
  }

 private:
  static constexpr Terms kFirst{.qty = 12, .price = rupees(102), .trigger = rupees(101)};

  static ModifyRequest random_request() {
    ModifyRequest r;
    const auto what = *rc::gen::inRange(1, 8);
    r.qty = (what & 1) != 0 ? *rc::gen::inRange<std::int32_t>(1, 20) : 0;
    if ((what & 2) != 0) {
      r.price = *rc::gen::element(rupees(102), paise(10'250), rupees(103));
    }
    if ((what & 4) != 0) {
      r.trigger = *rc::gen::element(rupees(101), paise(10'150));
    }
    return r;
  }
  void approve() {
    d_.ctx.accounts.find(kAccount)->ops = {};  // the gate's own budget isn't the point here
    ModifyDecision decision = d_.gate.evaluate_modify(d_.ctx, d_.oms.order(h_), random_request());
    if (decision.approved.has_value()) {
      judged_[decision.approved->stamp().monotonic] = model_;
      held_.push_back(std::move(*decision.approved));
    }
  }
  void send() {
    const auto i = *rc::gen::inRange<std::size_t>(0, held_.size());
    ApprovedModify approval = std::move(held_[i]);
    held_.erase(held_.begin() + static_cast<std::ptrdiff_t>(i));
    const Terms judged = judged_.at(approval.stamp().monotonic);
    const auto result = d_.router.modify(h_, std::move(approval));
    if (!result.has_value()) {
      const bool as_changed = result.error().detail == oms::kModifyOrderChanged;
      RC_ASSERT(result.error().detail != "router: the modify approval is for another order");
      RC_ASSERT(!as_changed || judged != model_);  // never refused as changed when it isn't
      totals_->refused += as_changed ? 1 : 0;
    } else if (d_.oms.order(h_).status == OrderStatus::kSent) {
      waiting_ = judged;  // held for the ack
    }
  }
  void poll() {
    const std::uint64_t before = d_.router.changed_modify_approvals();
    const std::uint64_t sent = d_.router.modifies_sent();
    d_.router.poll();
    // What went out is still unanswered: the broker's own answers are only applied by pump().
    RC_ASSERT(d_.router.modifies_sent() == sent || d_.oms.order(h_).modify_out);
    if (d_.router.changed_modify_approvals() != before) {
      RC_ASSERT(waiting_.has_value() && *waiting_ != model_);
      ++totals_->dropped;
    }
    if (d_.oms.order(h_).status != OrderStatus::kSent) {
      waiting_.reset();  // recorded or dropped
    }
  }
  void change() {
    const oms::Order& o = d_.oms.order(h_);
    const std::int32_t qty = o.filled_qty + *rc::gen::inRange<std::int32_t>(1, 10);
    if (o.status == OrderStatus::kOpen && !o.modify_out) {
      ASSERT_NO_FATAL_FAILURE(change_behind_the_router(d_, h_, {.qty = qty}));
    }
  }
  // An answer the OMS takes for the modify that is out, sent or not: a late or repeated one, or a recover().
  void stray_answer() {
    if (!d_.oms.order(h_).modify_out) {
      return;
    }
    const bool confirmed = *rc::gen::arbitrary<bool>();
    const auto qty = *rc::gen::inRange<std::int32_t>(1, 20);
    const auto applied = confirmed
                             ? d_.oms.apply(h_, oms::OrderEvent::kModifyConfirm, {.modified_qty = qty})
                             : d_.oms.apply(h_, oms::OrderEvent::kModifyReject, {.reason_code = "STRAY"});
    RC_ASSERT(applied.has_value());
    ++totals_->strays;
  }
  // Every request recorded since the last look, against the order's values just before it.
  void check_events() {
    for (; seen_ < d_.sink.events.size(); ++seen_) {
      const oms::OrderEventRecord& e = d_.sink.events[seen_];
      if (e.to == OrderStatus::kModifyPending && e.gate.has_value()) {
        RC_ASSERT(judged_.at(e.gate->monotonic) == model_);
        ++totals_->recorded;
      }
      if (e.modify.applied) {
        model_.qty = e.modify.row_qty != 0 ? e.modify.row_qty : model_.qty;
        model_.price = e.modify.price.has_value() ? e.modify.price : model_.price;
        model_.trigger = e.modify.trigger.has_value() ? e.modify.trigger : model_.trigger;
      }
    }
  }

  Totals* totals_;
  ReplayDesk d_;
  oms::OrderHandle h_{0};
  Terms model_{kFirst};
  std::map<Nanos, Terms> judged_;
  std::vector<ApprovedModify> held_;
  std::size_t seen_{0};
  std::optional<Terms> waiting_;  // what the held modify was judged against
};

TEST(ModifyEndToEnd, NoModifyIsEverRecordedThatWasJudgedAgainstOtherValues) {
  ReplaySequence::Totals totals;
  const bool ok = rc::check([&] {
    ReplaySequence run(totals);
    if (*rc::gen::arbitrary<bool>()) {
      run.hold_then_change();
    }
    const auto steps = *rc::gen::inRange(60, 150);
    for (int i = 0; i < steps && run.working(); ++i) {
      run.step();
    }
    run.finish();
  });
  EXPECT_TRUE(ok);
  // Not vacuous: far above these in practice.
  EXPECT_GT(totals.recorded, 100);
  EXPECT_GT(totals.refused, 20);
  EXPECT_GT(totals.dropped, 0);
  EXPECT_GT(totals.filled, 0);
  EXPECT_GT(totals.strays, 0);
}

}  // namespace
}  // namespace vyuha::risk
// NOLINTEND(bugprone-unchecked-optional-access)
