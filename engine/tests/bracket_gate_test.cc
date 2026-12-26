// Bracket checks in the gate (M2.5c2 phase 1): R-ORDER-SHAPE's bracket prices and freeze refusal (D-58 (4),
// (5)), the entry price they are judged against (D-58 (6)), and R-DISCIPLINE's reward:risk (D-33).

#include <cstdint>
#include <exception>  // rapidcheck's headers use std::exception_ptr without including it
#include <limits>
#include <optional>
#include <utility>

#include <gtest/gtest.h>

#include "desk_fixture.h"
#include "scope_desk.h"
#include "vyuha/oms/freeze_slicer.h"
#include "vyuha/risk/risk_gate.h"
#include "vyuha/risk/rules.h"

// NOLINTBEGIN(bugprone-unchecked-optional-access): every test does ASSERT_TRUE(has_value()) first
namespace vyuha::risk {
namespace {

using oms::Bracket;
using oms::OrderStatus;

constexpr Price paise(std::int64_t p) { return Price::from_paise(p); }

// A future with a lot of 25 and a freeze quantity of 100: the largest child is 75 (D-52).
constexpr std::int64_t kSmallFreezeFut = 20;
// The same with no freeze quantity (D-51).
constexpr std::int64_t kNoFreezeFut = 21;

struct BracketDesk : ScopeDesk {
  BracketDesk() {
    InstrumentRef fut{.lot_size = 25,
                      .tick_size = Price::from_units(500),
                      .exchange = Exchange::kNfo,
                      .segment = Segment::kFut,
                      .underlying_id = kEquity,
                      .lower_circuit = rupees(1),
                      .upper_circuit = rupees(1'000),
                      .freeze_qty = 100};
    EXPECT_TRUE(instruments.put(kSmallFreezeFut, fut));
    fut.freeze_qty = 0;
    EXPECT_TRUE(instruments.put(kNoFreezeFut, fut));
    for (const std::int64_t id : {kSmallFreezeFut, kNoFreezeFut}) {
      tick(id, rupees(100));
      mark(id, rupees(100));
    }
  }

  // A tick with a quote, stamped now.
  void quote(std::int64_t id, Price ltp, Price bid, Price ask) {
    md::Tick t;
    t.instrument_id = static_cast<md::InstrumentId>(id);
    t.ltp = ltp;
    t.bid = bid;
    t.ask = ask;
    t.recv_ts = clock.now();
    t.recv_mono = clock.monotonic();
    ASSERT_TRUE(book.update(t));
  }

  // A buy LIMIT at 100 (LTP 100, band 90-110, fat finger 5 %) with a bracket.
  [[nodiscard]] OrderDetails bracketed(Side side, Price stop, std::optional<Price> target,
                                       std::optional<Price> stop_price = std::nullopt) const {
    OrderDetails o = order();
    o.side = side;
    o.bracket = Bracket{.stop_trigger = stop, .stop_price = stop_price, .target_price = target};
    return o;
  }

  void min_reward_risk(std::int64_t scaled, bool hard = true) {
    clear_limits(LimitKey::kMinRewardRisk);
    limit(LimitKey::kMinRewardRisk, scaled, LimitScope::kDesk, hard);
  }
};

void expect_reason(const Outcome& out, Verdict verdict, RuleReason reason) {
  EXPECT_EQ(out.verdict, verdict);
  EXPECT_EQ(out.reason, reason);
}

// ---- R-ORDER-SHAPE: direction (D-58 (5)) ----

TEST(BracketShape, ABuysStopBelowAndTargetAboveTheEntryPass) {
  const BracketDesk d;
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104)));
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(97), std::nullopt));  // no target
}

TEST(BracketShape, ABuysStopAtOrAboveTheEntryIsRefused) {
  const BracketDesk d;
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(100), rupees(104))),
                Verdict::kReject, RuleReason::kBracketSide);
  const Outcome above = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(101), rupees(104)));
  expect_reason(above, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(above.limit, rupees(100).units());  // the entry
  EXPECT_EQ(above.current, rupees(101).units());
}

TEST(BracketShape, ABuysTargetAtOrBelowTheEntryIsRefused) {
  const BracketDesk d;
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(100))),
                Verdict::kReject, RuleReason::kBracketSide);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(99))),
                Verdict::kReject, RuleReason::kBracketSide);
}

TEST(BracketShape, ASellIsTheMirror) {
  const BracketDesk d;
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(96)));
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(97), rupees(96))),
                Verdict::kReject, RuleReason::kBracketSide);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(104))),
                Verdict::kReject, RuleReason::kBracketSide);
}

TEST(BracketShape, AStopLimitMustBeAtOrBeyondItsTriggerInTheDirectionTheStopTrades) {
  const BracketDesk d;
  // A buy's stop sells: its limit at or below its trigger.
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104), paise(9650)));
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104), rupees(97)));
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104), paise(9750))),
                Verdict::kReject, RuleReason::kBracketSide);
  // A sell's stop buys: at or above.
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(96), paise(10350)));
  expect_reason(
      d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(96), paise(10250))),
      Verdict::kReject, RuleReason::kBracketSide);
}

// ---- tick grid ----

TEST(BracketShape, EveryBracketPriceMustBeOnTheTickGridAndAboveZero) {
  const BracketDesk d;
  const Price off = Price::from_units(970'100);  // 97.01, the tick is 0.05
  const Outcome stop = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, off, rupees(104)));
  expect_reason(stop, Verdict::kReject, RuleReason::kBracketTick);
  EXPECT_EQ(stop.limit, 500);
  EXPECT_EQ(stop.current, off.units());
  expect_reason(
      d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), Price::from_units(1'040'100))),
      Verdict::kReject, RuleReason::kBracketTick);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104), off)),
                Verdict::kReject, RuleReason::kBracketTick);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, Price{}, rupees(96))),
                Verdict::kReject, RuleReason::kBracketTick);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, -rupees(5), rupees(104))),
                Verdict::kReject, RuleReason::kBracketTick);
}

// ---- the stop's trigger band, and the target's circuit warning ----

TEST(BracketShape, TheStopsTriggerMustBeWithinTheFatFingerPercentOfTheLtp) {
  const BracketDesk d;  // LTP 100, 5 %
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(95), rupees(104)));
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, paise(9495), rupees(104))),
                Verdict::kReject, RuleReason::kBracketBand);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, paise(10505), rupees(96))),
                Verdict::kReject, RuleReason::kBracketBand);
}

TEST(BracketShape, TheStopsTriggerMustBeInsideAKnownCircuitBand) {
  BracketDesk d;
  InstrumentRef narrow = *d.instruments.find(kEquity);
  narrow.lower_circuit = rupees(97);
  ASSERT_TRUE(d.instruments.put(kEquity, narrow));
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(96), rupees(104)));
  expect_reason(out, Verdict::kReject, RuleReason::kBracketBand);
  EXPECT_EQ(out.limit, rupees(97).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104)));
}

TEST(BracketShape, WithNoFreshLtpTheStopsTriggerCantBeCheckedSoItIsRefused) {
  BracketDesk d;
  d.clock.advance(4 * kNanosPerSecond);  // the LTP is now 4 s old (D-22: 3 s)
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104))),
                Verdict::kReject, RuleReason::kBracketBand);
  EXPECT_PASS(d, kOrderShape, d.order());  // an order with no bracket doesn't read the LTP here
}

TEST(BracketShape, ATargetOutsideTheCircuitBandIsAWarningNotARefusal) {
  BracketDesk d;  // band 90-110
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(111)));
  expect_reason(out, Verdict::kWarn, RuleReason::kBracketTargetBand);
  EXPECT_EQ(out.limit, rupees(110).units());
  EXPECT_EQ(out.current, rupees(111).units());
  // Through the whole chain the order is approved, with the warning on it.
  const GateDecision all = d.run_all(d.bracketed(Side::kBuy, rupees(97), rupees(111)));
  ASSERT_TRUE(all.approved.has_value()) << (all.rejection ? reason_text(*all.rejection) : "");
  ASSERT_EQ(all.warning_count, 1U);
  EXPECT_EQ(reason_text(all.warning_list()[0]), "R-ORDER-SHAPE:bracket-target");
  // A sell's target below the band likewise.
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(89))),
                Verdict::kWarn, RuleReason::kBracketTargetBand);
}

TEST(BracketShape, ARefusalOfTheOrderItselfComesBeforeAnyBracketWarning) {
  const BracketDesk d;
  OrderDetails o = d.bracketed(Side::kBuy, rupees(97), rupees(111));
  o.qty = 0;
  EXPECT_REJECT(d, kOrderShape, o);
}

// ---- the entry price (D-58 (6)) ----

TEST(BracketEntry, AMarketBuyIsJudgedAgainstTheBestAskAndASellAgainstTheBestBid) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), rupees(99), rupees(101));
  // A target above the LTP but not above the ask: refused, so the ask is the entry.
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(98), paise(10050));
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  const Outcome at_ask = d.check(RuleCode::kOrderShape, buy);
  expect_reason(at_ask, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(at_ask.limit, rupees(101).units());
  buy.bracket->target_price = paise(10150);
  EXPECT_PASS(d, kOrderShape, buy);
  OrderDetails sell = d.bracketed(Side::kSell, rupees(102), paise(9950));
  sell.order_type = OrderType::kMarket;
  sell.price.reset();
  const Outcome at_bid = d.check(RuleCode::kOrderShape, sell);
  expect_reason(at_bid, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(at_bid.limit, rupees(99).units());
  sell.bracket->target_price = paise(9850);
  EXPECT_PASS(d, kOrderShape, sell);
}

TEST(BracketEntry, AMarketOrderWithNoQuoteUsesTheMarkAndWithNoMarkIsRefusedDataMissing) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), Price{}, Price{});  // a fresh LTP, no quote
  d.mark(kEquity, rupees(98));
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(97), paise(9850));  // above the mark, below the LTP
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  EXPECT_PASS(d, kOrderShape, buy);
  // The mark goes stale (3 s) while the LTP stays fresh: nothing to judge the entry by.
  d.clock.advance(4 * kNanosPerSecond);
  d.quote(kEquity, rupees(100), Price{}, Price{});
  const Outcome out = d.check(RuleCode::kOrderShape, buy);
  EXPECT_TRUE(names(out, DataSource::kMark));
  EXPECT_EQ(
      reason_text(RuleResult{
          .code = RuleCode::kOrderShape, .verdict = out.verdict, .reason = out.reason, .source = out.source}),
      "R-DATA-MISSING:mark");
}

TEST(BracketEntry, AStopMarketEntryIsJudgedAtItsTriggerAndAStopLimitAtItsPrice) {
  const BracketDesk d;                                                   // LTP 100
  OrderDetails slm = d.bracketed(Side::kBuy, rupees(99), paise(10050));  // above the LTP, not above 101
  slm.order_type = OrderType::kSlM;
  slm.price.reset();
  slm.trigger_price = rupees(101);
  expect_reason(d.check(RuleCode::kOrderShape, slm), Verdict::kReject, RuleReason::kBracketSide);
  slm.bracket->target_price = paise(10150);
  EXPECT_PASS(d, kOrderShape, slm);
  OrderDetails sl = d.bracketed(Side::kBuy, rupees(99), paise(10125));  // above the trigger, below the price
  sl.order_type = OrderType::kSl;
  sl.trigger_price = rupees(101);
  sl.price = paise(10150);
  expect_reason(d.check(RuleCode::kOrderShape, sl), Verdict::kReject, RuleReason::kBracketSide);
  sl.bracket->target_price = paise(10175);
  EXPECT_PASS(d, kOrderShape, sl);
}

TEST(BracketEntry, AQuoteFromBeforeAPauseIsNotUsedEvenIfItIsYoung) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), rupees(99), rupees(101));
  d.ctx.stale_before = d.clock.monotonic();  // D-36: a pause seen now
  d.clock.advance(kNanosPerSecond / 1'000);
  d.mark(kEquity, rupees(100));
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(97), paise(10050));
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  // At the ask (101) the target would be refused bracket-side; at the mark it passes the entry checks, and
  // with no fresh price for the market side it is refused as bracket-band.
  expect_reason(d.check(RuleCode::kOrderShape, buy), Verdict::kReject, RuleReason::kBracketBand);
}

TEST(BracketEntry, AQuoteAndAMarkExactlyThreeSecondsOldAreStillUsed) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), rupees(99), rupees(101));
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(97), paise(10050));
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  d.clock.advance(kLtpMaxAge);
  const Outcome at_ask = d.check(RuleCode::kOrderShape, buy);  // the ask, 101, so the target is short of it
  expect_reason(at_ask, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(at_ask.limit, rupees(101).units());
  d.clock.advance(1);
  EXPECT_TRUE(names(d.check(RuleCode::kOrderShape, buy), DataSource::kMark));  // quote and mark both stale

  BracketDesk m;
  m.quote(kEquity, rupees(100), Price{}, Price{});
  m.mark(kEquity, rupees(98));
  OrderDetails at_mark = m.bracketed(Side::kBuy, rupees(97), paise(9850));
  at_mark.order_type = OrderType::kMarket;
  at_mark.price.reset();
  m.clock.advance(kMarkMaxAge);
  EXPECT_PASS(m, kOrderShape, at_mark);
  m.clock.advance(1);
  EXPECT_TRUE(names(m.check(RuleCode::kOrderShape, at_mark), DataSource::kMark));
}

TEST(BracketEntry, AOneSidedQuoteGivesNoEntryFromTheMissingSide) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), Price{}, rupees(101));  // an ask, no bid
  d.mark(kEquity, rupees(102));
  // A sell's entry would be the bid: there is none, so the mark (102). Its stop must clear the ask (101).
  OrderDetails sell = d.bracketed(Side::kSell, paise(10250), rupees(99));
  sell.order_type = OrderType::kMarket;
  sell.price.reset();
  EXPECT_PASS(d, kOrderShape, sell);
  sell.bracket->stop_trigger = paise(10150);  // above the ask, not above the mark
  expect_reason(d.check(RuleCode::kOrderShape, sell), Verdict::kReject, RuleReason::kBracketSide);
  // A buy against a bid with no ask: the mark is its entry, the bid its market side.
  d.quote(kEquity, rupees(100), rupees(99), Price{});
  d.mark(kEquity, rupees(98));
  OrderDetails buy = d.bracketed(Side::kBuy, paise(9750), paise(9850));
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  EXPECT_PASS(d, kOrderShape, buy);
}

// ---- the stop beyond every price the entry can fill at (D-60 (6)) ----

TEST(BracketMarketSide, ABuysStopMustBeBelowTheMarketAsWellAsTheEntry) {
  BracketDesk d;
  // The reviewers' case: a buy LIMIT 100 with the market at 90 fills near 90, so a stop at 95 sits above it.
  d.tick(kEquity, rupees(90), d.clock.monotonic());
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(95), rupees(104)));
  expect_reason(out, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(out.limit, rupees(90).units());
  EXPECT_EQ(out.current, rupees(95).units());
  // Inside the fat-finger band as well: LTP 98, a stop at it or above is refused, one below passes.
  d.tick(kEquity, rupees(98), d.clock.monotonic());
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(98), rupees(104))),
                Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, paise(9750), rupees(104)));
}

TEST(BracketMarketSide, ASellsStopMustBeAboveTheMarketAsWellAsTheEntry) {
  BracketDesk d;
  d.tick(kEquity, rupees(110), d.clock.monotonic());  // a sell LIMIT 100 fills near 110
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(105), rupees(96)));
  expect_reason(out, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(out.limit, rupees(110).units());
  d.tick(kEquity, rupees(102), d.clock.monotonic());
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(102), rupees(96))),
                Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, paise(10250), rupees(96)));
}

TEST(BracketMarketSide, TheBestBidOrAskIsTheMarketWhenThereIsOne) {
  BracketDesk d;
  d.quote(kEquity, rupees(100), rupees(99), rupees(101));
  const Outcome buy = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, paise(9950), rupees(104)));
  expect_reason(buy, Verdict::kReject, RuleReason::kBracketSide);  // below the LTP, not below the bid
  EXPECT_EQ(buy.limit, rupees(99).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, paise(9850), rupees(104)));
  const Outcome sell = d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, paise(10050), rupees(96)));
  expect_reason(sell, Verdict::kReject, RuleReason::kBracketSide);  // above the LTP, not above the ask
  EXPECT_EQ(sell.limit, rupees(101).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, paise(10150), rupees(96)));
}

TEST(BracketMarketSide, AStopLimitEntrysStopMustBeBeyondItsTriggerAndItsLimit) {
  BracketDesk d;
  // The reviewers' case: a buy SL triggering at 100 with a limit of 105 can fill anywhere from 100 to 105.
  d.tick(kEquity, rupees(95), d.clock.monotonic());
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(102), rupees(106));
  buy.order_type = OrderType::kSl;
  buy.trigger_price = rupees(100);
  buy.price = rupees(105);
  const Outcome at_trigger = d.check(RuleCode::kOrderShape, buy);
  expect_reason(at_trigger, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(at_trigger.limit, rupees(100).units());
  // Below the trigger but above the market (95): a stop entry can't fill before its trigger, so the market
  // isn't the fill and isn't checked (D-60 (10)).
  buy.bracket->stop_trigger = rupees(99);
  EXPECT_PASS(d, kOrderShape, buy);
  // The mirror: a sell SL triggering at 100, limit 95, with the market at 105.
  d.tick(kEquity, rupees(105), d.clock.monotonic());
  OrderDetails sell = d.bracketed(Side::kSell, rupees(98), rupees(94));
  sell.order_type = OrderType::kSl;
  sell.trigger_price = rupees(100);
  sell.price = rupees(95);
  const Outcome sell_trigger = d.check(RuleCode::kOrderShape, sell);
  expect_reason(sell_trigger, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(sell_trigger.limit, rupees(100).units());
  sell.bracket->stop_trigger = rupees(101);  // above the trigger, below the market (105): passes
  EXPECT_PASS(d, kOrderShape, sell);
}

TEST(BracketMarketSide, AStopMarketBreakoutIsJudgedAtItsTriggerNotTheMarket) {
  BracketDesk d;
  // The reviewer's case: market 95, a buy SL-M triggering at 100 fills near 100, so a stop at 97 protects.
  d.tick(kEquity, rupees(95), d.clock.monotonic());
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(97), rupees(106));
  buy.order_type = OrderType::kSlM;
  buy.price.reset();
  buy.trigger_price = rupees(100);
  EXPECT_PASS(d, kOrderShape, buy);
  buy.bracket->stop_trigger = rupees(100);  // at the trigger, where it fills
  expect_reason(d.check(RuleCode::kOrderShape, buy), Verdict::kReject, RuleReason::kBracketSide);
  // The mirror: market 105, a sell SL-M triggering at 100, stop 103.
  d.tick(kEquity, rupees(105), d.clock.monotonic());
  OrderDetails sell = d.bracketed(Side::kSell, rupees(103), rupees(94));
  sell.order_type = OrderType::kSlM;
  sell.price.reset();
  sell.trigger_price = rupees(100);
  EXPECT_PASS(d, kOrderShape, sell);
  sell.bracket->stop_trigger = rupees(100);
  expect_reason(d.check(RuleCode::kOrderShape, sell), Verdict::kReject, RuleReason::kBracketSide);
}

TEST(BracketMarketSide, AStopLimitBreakoutWithTheMarketAcrossTheStopPasses) {
  BracketDesk d;
  // Market 105, a sell SL triggering at 100 (limit 99), stop 101: above every price it can fill at.
  d.tick(kEquity, rupees(105), d.clock.monotonic());
  OrderDetails sell = d.bracketed(Side::kSell, rupees(101), rupees(94));
  sell.order_type = OrderType::kSl;
  sell.trigger_price = rupees(100);
  sell.price = rupees(99);
  EXPECT_PASS(d, kOrderShape, sell);
}

// A bracketed SL or SL-M entry triggering at 100.
[[nodiscard]] OrderDetails stop_entry(const BracketDesk& d, Side side, OrderType type) {
  const bool buy = side == Side::kBuy;
  OrderDetails o = d.bracketed(side, buy ? rupees(97) : rupees(103), buy ? rupees(106) : rupees(94));
  o.order_type = type;
  o.trigger_price = rupees(100);
  o.price.reset();
  if (type == OrderType::kSl) {
    o.price = buy ? rupees(101) : rupees(99);
  }
  return o;
}

// D-60 (10) doesn't check a stop entry's bracket against the market, because rule 10 refuses one whose
// trigger the market has already passed: it would fire at once, at a price its stop was never judged against.
// Each order here passes R-ORDER-SHAPE, so only R-TRIGGER-SIDE stands in the way.
TEST(BracketMarketSide, AStopEntryTheMarketHasAlreadyTriggeredIsRefusedTriggerSide) {
  struct Case {
    const char* name{""};
    Side side{Side::kBuy};
    OrderType type{OrderType::kSl};
    Price ahead;  // the market before the trigger, and past it
    Price past;
  };
  for (const Case& c : {Case{"buy SL", Side::kBuy, OrderType::kSl, rupees(99), rupees(101)},
                        Case{"buy SL-M", Side::kBuy, OrderType::kSlM, rupees(99), rupees(101)},
                        Case{"sell SL", Side::kSell, OrderType::kSl, rupees(101), rupees(99)},
                        Case{"sell SL-M", Side::kSell, OrderType::kSlM, rupees(101), rupees(99)}}) {
    SCOPED_TRACE(c.name);
    BracketDesk d;
    const OrderDetails o = stop_entry(d, c.side, c.type);
    d.tick(kEquity, c.ahead, d.clock.monotonic());
    d.mark(kEquity, c.ahead);
    EXPECT_FALSE(d.run_all(o).rejection.has_value());  // still waiting for its trigger: the chain passes
    for (const Price market : {rupees(100), c.past}) {
      d.tick(kEquity, market, d.clock.monotonic());
      d.mark(kEquity, market);
      EXPECT_PASS(d, kOrderShape, o);
      const GateDecision out = d.run_all(o);
      ASSERT_TRUE(out.rejection.has_value());
      EXPECT_EQ(reason_text(*out.rejection), kTriggerSideReason);
    }
  }
}

// D-60 (11): the most conservative market price there is.
TEST(BracketMarketSide, WithNoBidABuysStopMustBeBelowTheAskAndTheLtp) {
  BracketDesk d;
  // The reviewer's case: no bid, ask 90, LTP 92: a buy LIMIT 100 fills near 90, so a stop at 91 is refused.
  d.quote(kEquity, rupees(92), Price{}, rupees(90));
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(91), rupees(104)));
  expect_reason(out, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(out.limit, rupees(90).units());
  d.quote(kEquity, rupees(93), Price{}, rupees(92));
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, paise(9250), rupees(104))),
                Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, paise(9150), rupees(104)));
}

TEST(BracketMarketSide, WithNoAskASellsStopMustBeAboveTheBidAndTheLtp) {
  BracketDesk d;
  d.quote(kEquity, rupees(106), rupees(108), Price{});
  const Outcome out = d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(107), rupees(96)));
  expect_reason(out, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(out.limit, rupees(108).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, paise(10850), rupees(96)));
}

TEST(BracketMarketSide, AnLtpBeyondTheBidOrAskIsTheMarket) {
  BracketDesk d;
  d.quote(kEquity, rupees(98), rupees(99), rupees(101));  // the LTP below the bid
  const Outcome buy = d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, paise(9850), rupees(104)));
  expect_reason(buy, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(buy.limit, rupees(98).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, paise(9750), rupees(104)));
  d.quote(kEquity, rupees(102), rupees(99), rupees(101));  // the LTP above the ask
  const Outcome sell = d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, paise(10150), rupees(96)));
  expect_reason(sell, Verdict::kReject, RuleReason::kBracketSide);
  EXPECT_EQ(sell.limit, rupees(102).units());
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kSell, paise(10250), rupees(96)));
  // With both sides there the ask doesn't count for a buy, nor the bid for a sell.
  d.quote(kEquity, rupees(100), rupees(99), rupees(95));
  EXPECT_PASS(d, kOrderShape, d.bracketed(Side::kBuy, paise(9850), rupees(104)));
}

TEST(BracketMarketSide, ASellsStopOrTargetAtTheEntryIsRefused) {
  const BracketDesk d;
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(100), rupees(96))),
                Verdict::kReject, RuleReason::kBracketSide);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(100))),
                Verdict::kReject, RuleReason::kBracketSide);
}

TEST(BracketMarketSide, WithNoFreshPriceTheStopCantBeJudgedAndIsRefusedBracketBand) {
  BracketDesk d;
  d.clock.advance(kLtpMaxAge + 1);
  d.restamp_marks();
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kBuy, rupees(97), rupees(104))),
                Verdict::kReject, RuleReason::kBracketBand);
  expect_reason(d.check(RuleCode::kOrderShape, d.bracketed(Side::kSell, rupees(103), rupees(96))),
                Verdict::kReject, RuleReason::kBracketBand);
}

TEST(BracketShape, ABracketWarningIsKeptOverAMarketOrderWarning) {
  BracketDesk d;
  d.clear_limits(LimitKey::kAllowMarketOrders);
  d.limit(LimitKey::kAllowMarketOrders, 1 * kFromScale);
  d.limit(LimitKey::kAllowMarketOrders, 0, LimitScope::kDesk, false);  // soft: MARKET orders warn
  d.quote(kEquity, rupees(100), paise(9950), paise(10050));
  OrderDetails o = d.order();
  o.order_type = OrderType::kMarket;
  o.price.reset();
  expect_reason(d.check(RuleCode::kOrderShape, o), Verdict::kWarn, RuleReason::kRule);
  o.bracket = Bracket{.stop_trigger = rupees(97), .target_price = rupees(111)};  // above the band
  const Outcome both = d.check(RuleCode::kOrderShape, o);
  expect_reason(both, Verdict::kWarn, RuleReason::kBracketTargetBand);
  o.bracket->target_price = rupees(104);  // no bracket warning: the market one stays
  expect_reason(d.check(RuleCode::kOrderShape, o), Verdict::kWarn, RuleReason::kRule);
}

// ---- brackets only on opening orders (D-60 (7)) ----

TEST(BracketReducing, ABracketOnAnOrderThatDoesntOpenIsRefusedBeforeAnyOtherBracketCheck) {
  const BracketDesk d;
  OrderDetails o = d.bracketed(Side::kSell, rupees(103), rupees(96));
  EXPECT_PASS(d, kOrderShape, o);  // as an opening order
  expect_reason(d.check_reducing(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kBracketReducing);
  o.bracket->stop_trigger = Price::from_units(1'030'100);  // off the grid too: reducing is what is reported
  expect_reason(d.check_reducing(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kBracketReducing);
  // A future with no freeze value, more than a lot, closing: refused as reducing, not as sliced.
  OrderDetails fut = d.bracketed(Side::kSell, rupees(103), rupees(96));
  fut.instrument_id = kNoFreezeFut;
  fut.qty = 50;
  expect_reason(d.check_reducing(RuleCode::kOrderShape, fut), Verdict::kReject, RuleReason::kBracketReducing);
  // A reducing order without a bracket is untouched.
  o.bracket.reset();
  EXPECT_PASS(d, kOrderShape, o);
  expect_reason(d.check_reducing(RuleCode::kOrderShape, o), Verdict::kPass, RuleReason::kRule);
}

TEST(BracketReducing, ThroughTheChainACloseWithABracketIsRefusedAndWithoutOneGoes) {
  BracketDesk d;
  d.fill(Side::kBuy, 10, rupees(100));
  OrderDetails close = d.bracketed(Side::kSell, rupees(103), rupees(96));
  close.qty = 5;
  const GateDecision refused = d.run_all(close);
  ASSERT_TRUE(refused.rejection.has_value());
  EXPECT_EQ(reason_text(*refused.rejection), "R-ORDER-SHAPE:bracket-reducing");
  close.bracket.reset();
  const GateDecision fine = d.run_all(close);
  EXPECT_TRUE(fine.approved.has_value()) << (fine.rejection ? reason_text(*fine.rejection) : "");
}

TEST(BracketReducing, ACutOfABracketedEntryIsAModifyAndIsNotRefusedAsReducing) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  oms::Order o{.details = d.bracketed(Side::kBuy, rupees(97), rupees(104))};
  o.status = OrderStatus::kOpen;
  ASSERT_TRUE(o.broker_order_id.assign("B1"));
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});  // a cut is reducing (D-59)
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
}

// ---- a bracket on an order that is itself a bracket's leg ----

TEST(BracketOnLeg, IsRefusedBeforeAnyOtherBracketCheck) {
  const BracketDesk d;
  for (const Side side : {Side::kBuy, Side::kSell}) {
    const bool buy = side == Side::kBuy;
    OrderDetails o = d.bracketed(side, buy ? rupees(97) : rupees(103), buy ? rupees(104) : rupees(96));
    EXPECT_PASS(d, kOrderShape, o);  // an entry
    o.parent_id = id_of(9);
    expect_reason(d.check(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kBracketOnLeg);
    // A leg closes, so it is reducing as well: being a leg is what is reported.
    expect_reason(d.check_reducing(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kBracketOnLeg);
    OrderDetails off_grid = o;
    off_grid.bracket->stop_trigger = Price::from_units(970'100);
    expect_reason(d.check(RuleCode::kOrderShape, off_grid), Verdict::kReject, RuleReason::kBracketOnLeg);
    OrderDetails sliced = o;
    sliced.instrument_id = kSmallFreezeFut;
    sliced.qty = 100;  // above the largest child, 75
    expect_reason(d.check(RuleCode::kOrderShape, sliced), Verdict::kReject, RuleReason::kBracketOnLeg);
    OrderDetails child = o;
    child.slice_parent = oms::SliceParent{.id = id_of(8), .qty = 20};
    expect_reason(d.check(RuleCode::kOrderShape, child), Verdict::kReject, RuleReason::kBracketOnLeg);
  }
}

TEST(BracketOnLeg, ALegWithoutABracketIsUnaffected) {
  const BracketDesk d;
  OrderDetails leg = d.order();
  leg.parent_id = id_of(9);
  EXPECT_PASS(d, kOrderShape, leg);
  EXPECT_EQ(d.check_reducing(RuleCode::kOrderShape, leg).verdict, Verdict::kPass);
}

// Through evaluate and check, for a leg that closes a position and for one with nothing to close.
TEST(BracketOnLeg, EvaluateAndCheckRefuseItAndLetTheSameLegWithoutABracketGo) {
  for (const bool closing : {true, false}) {
    SCOPED_TRACE(closing ? "closing" : "opening");
    BracketDesk d;
    if (closing) {
      d.fill(Side::kBuy, 10, rupees(100));
    }
    const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
    OrderDetails leg = d.bracketed(Side::kSell, rupees(103), rupees(96));
    leg.parent_id = id_of(9);
    const GateCheck checked = gate.check(d.ctx, leg);
    ASSERT_TRUE(checked.rejection.has_value());
    EXPECT_EQ(reason_text(*checked.rejection), "R-ORDER-SHAPE:bracket-on-leg");
    const GateDecision refused = gate.evaluate(d.ctx, leg);
    EXPECT_FALSE(refused.approved.has_value());
    ASSERT_TRUE(refused.rejection.has_value());
    EXPECT_EQ(reason_text(*refused.rejection), "R-ORDER-SHAPE:bracket-on-leg");
    leg.bracket.reset();
    const GateCheck plain = gate.check(d.ctx, leg);
    EXPECT_TRUE(plain.passed()) << (plain.rejection ? reason_text(*plain.rejection) : "");
    const GateDecision fine = gate.evaluate(d.ctx, leg);
    EXPECT_TRUE(fine.approved.has_value()) << (fine.rejection ? reason_text(*fine.rejection) : "");
  }
}

// ---- a bracket on an order the slicer would split (D-58 (4)) ----

TEST(BracketSliced, TheTestIsTheSlicersOwn) {
  using oms::FreezeSlicer;
  EXPECT_EQ(FreezeSlicer::cut_size(false, 1'000, 1, 10, false), 0);  // an equity is never cut
  EXPECT_EQ(FreezeSlicer::cut_size(true, 25, 25, 0, true), 0);       // one lot never is
  EXPECT_EQ(FreezeSlicer::cut_size(true, 75, 25, 100, false), 0);    // up to the largest child goes whole
  EXPECT_EQ(FreezeSlicer::cut_size(true, 100, 25, 100, false), 75);
  EXPECT_EQ(FreezeSlicer::cut_size(true, 50, 25, 0, true), 25);   // no freeze value: a close a lot at a time
  EXPECT_EQ(FreezeSlicer::cut_size(true, 50, 25, 0, false), 0);   // an opening one isn't cut
  EXPECT_EQ(FreezeSlicer::cut_size(true, 50, 25, 25, true), 25);  // no whole lot below the freeze value
  EXPECT_EQ(FreezeSlicer::cut_size(true, 50, 0, 100, true), 0);   // bad master data
}

TEST(BracketSliced, ABracketOnAnOrderAboveTheLargestChildIsRefused) {
  BracketDesk d;
  OrderDetails o = d.bracketed(Side::kBuy, rupees(97), rupees(104));
  o.instrument_id = kSmallFreezeFut;
  o.qty = 100;
  const Outcome out = d.check(RuleCode::kOrderShape, o);
  expect_reason(out, Verdict::kReject, RuleReason::kBracketSliced);
  EXPECT_EQ(out.limit, 75);
  EXPECT_EQ(out.current, 100);
  // The parent check before slicing (D-49) exempts the parent from R-FREEZE-EXCEEDED, but not a bracket.
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  const GateCheck parent = gate.check(d.ctx, o);
  ASSERT_FALSE(parent.passed());
  EXPECT_EQ(reason_text(*parent.rejection), "R-ORDER-SHAPE:bracket-sliced");
  // Without the bracket the parent passes rule 9; within the largest child the bracket is fine.
  o.bracket.reset();
  const GateCheck plain = gate.check(d.ctx, o);
  EXPECT_TRUE(!plain.rejection.has_value() || plain.rejection->code != RuleCode::kOrderShape);
  OrderDetails whole = d.bracketed(Side::kBuy, rupees(97), rupees(104));
  whole.instrument_id = kSmallFreezeFut;
  whole.qty = 75;
  EXPECT_PASS(d, kOrderShape, whole);
}

TEST(BracketSliced, AnOpeningOrderWithNoFreezeValueIsNotCutSoItGetsTheFreezeRefusal) {
  const BracketDesk d;
  OrderDetails o = d.bracketed(Side::kSell, rupees(103), rupees(96));
  o.instrument_id = kNoFreezeFut;
  o.qty = 50;
  expect_reason(d.check(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kFreezeUnknown);  // D-51
}

TEST(BracketSliced, ASliceChildCarryingABracketIsRefused) {
  const BracketDesk d;
  OrderDetails o = d.bracketed(Side::kBuy, rupees(97), rupees(104));
  o.slice_parent = oms::SliceParent{.id = id_of(9), .qty = 20};
  expect_reason(d.check(RuleCode::kOrderShape, o), Verdict::kReject, RuleReason::kBracketSliced);
}

// ---- R-DISCIPLINE: reward:risk (D-33, D-58 (6)) ----

TEST(RewardRisk, OffIsNoCheckAtAll) {
  const BracketDesk d;  // min_reward_risk 0
  EXPECT_PASS(d, kDiscipline, d.order());
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kBuy, rupees(97), rupees(101)));
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kBuy, rupees(97), std::nullopt));
}

TEST(RewardRisk, NoLimitRowRefusesAsForAnyKey) {
  BracketDesk d;
  d.clear_limits(LimitKey::kMinRewardRisk);
  EXPECT_REJECT(d, kDiscipline, d.order());
  EXPECT_REJECT(d, kDiscipline, d.bracketed(Side::kBuy, rupees(97), rupees(110)));
  d.min_reward_risk(-1);  // a negative limit would loosen nothing, but is not a value anyone set
  EXPECT_REJECT(d, kDiscipline, d.bracketed(Side::kBuy, rupees(97), rupees(110)));
}

TEST(RewardRisk, ABuyNeedsTargetMinusEntryOverEntryMinusStopAtLeastTheLimit) {
  BracketDesk d;
  d.min_reward_risk(2 * kFromScale);                                              // 2.0
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kBuy, rupees(98), rupees(104)));  // 4 / 2 = 2.0, equal
  const Outcome out = d.check(RuleCode::kDiscipline, d.bracketed(Side::kBuy, rupees(98), paise(10395)));
  expect_reason(out, Verdict::kReject, RuleReason::kRewardRisk);
  EXPECT_EQ(out.limit, 20'000);
  EXPECT_EQ(out.current, 19'750);  // 3.95 / 2, at the limit scale
}

TEST(RewardRisk, ASellIsTheMirror) {
  BracketDesk d;
  d.min_reward_risk(2 * kFromScale);
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kSell, rupees(102), rupees(96)));
  expect_reason(d.check(RuleCode::kDiscipline, d.bracketed(Side::kSell, rupees(102), paise(9605))),
                Verdict::kReject, RuleReason::kRewardRisk);
}

TEST(RewardRisk, AStopLimitIsJudgedAtItsLimitTheWorseOfItsTwoPrices) {
  BracketDesk d;
  d.min_reward_risk(2 * kFromScale);
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kBuy, rupees(98), rupees(104)));  // 4 / 2
  // The same trigger with a limit at 97.50: the stop can fill there, so the risk is 2.50 and 4 / 2.5 = 1.6.
  expect_reason(d.check(RuleCode::kDiscipline, d.bracketed(Side::kBuy, rupees(98), rupees(104), paise(9750))),
                Verdict::kReject, RuleReason::kRewardRisk);
}

TEST(RewardRisk, NoBracketOrNoTargetIsAllowedWithAWarning) {
  BracketDesk d;
  d.min_reward_risk(2 * kFromScale);
  expect_reason(d.check(RuleCode::kDiscipline, d.order()), Verdict::kWarn, RuleReason::kNoBracket);
  expect_reason(d.check(RuleCode::kDiscipline, d.bracketed(Side::kBuy, rupees(98), std::nullopt)),
                Verdict::kWarn, RuleReason::kNoTarget);
  const GateDecision all = d.run_all(d.order());
  ASSERT_TRUE(all.approved.has_value());
  ASSERT_EQ(all.warning_count, 1U);
  EXPECT_EQ(reason_text(all.warning_list()[0]), "R-DISCIPLINE:no-bracket");
}

TEST(RewardRisk, ASoftLimitWarnsAndAHardOneRefuses) {
  BracketDesk d;
  d.min_reward_risk(0);
  d.limit(LimitKey::kMinRewardRisk, 2 * kFromScale, LimitScope::kDesk, false);
  expect_reason(d.check(RuleCode::kDiscipline, d.bracketed(Side::kBuy, rupees(98), rupees(103))),
                Verdict::kWarn, RuleReason::kRewardRisk);
  // The strictest hard limit wins (the larger ratio).
  d.limit(LimitKey::kMinRewardRisk, 1 * kFromScale, LimitScope::kAccount, true, kAccount);
  d.limit(LimitKey::kMinRewardRisk, 3 * kFromScale, LimitScope::kTrader, true, kUser);
  expect_reason(d.check(RuleCode::kDiscipline, d.bracketed(Side::kBuy, rupees(98), paise(10595))),
                Verdict::kReject, RuleReason::kRewardRisk);
  EXPECT_PASS(d, kDiscipline, d.bracketed(Side::kBuy, rupees(98), rupees(106)));
}

TEST(RewardRisk, AReducingOrderIsNeverChecked) {
  BracketDesk d;
  d.min_reward_risk(100 * kFromScale);
  d.fill(Side::kBuy, 10, rupees(100));
  const OrderDetails close = d.sell(5);  // no bracket: checked, it would warn no-bracket
  const GateDecision out = d.run_all(close);
  ASSERT_TRUE(out.approved.has_value()) << (out.rejection ? reason_text(*out.rejection) : "");
  for (const RuleResult& w : out.warning_list()) {
    EXPECT_NE(w.code, RuleCode::kDiscipline);
  }
  // An opening order with a poor ratio is refused.
  OrderDetails open = d.bracketed(Side::kBuy, rupees(97), paise(10005));
  open.qty = 5;
  const GateDecision opening = d.run_all(open);
  ASSERT_TRUE(opening.rejection.has_value());
  EXPECT_EQ(reason_text(*opening.rejection), "R-DISCIPLINE:reward-risk");
}

TEST(RewardRisk, AMarketEntryWithNothingToPriceItIsRefusedDataMissing) {
  BracketDesk d;
  d.min_reward_risk(2 * kFromScale);
  d.clock.advance(4 * kNanosPerSecond);  // the mark is stale
  d.quote(kEquity, rupees(100), Price{}, Price{});
  OrderDetails buy = d.bracketed(Side::kBuy, rupees(98), rupees(104));
  buy.order_type = OrderType::kMarket;
  buy.price.reset();
  EXPECT_TRUE(names(d.check(RuleCode::kDiscipline, buy), DataSource::kMark));
}

TEST(RewardRisk, TheComparisonIsExactAndCantOverflow) {
  BracketDesk d;
  // Prices near the top of int64: reward 5e18, risk 4e18 - 500, so the ratio is a hair above 1.25.
  OrderDetails o = d.order();
  o.price = Price::from_units(4'000'000'000'000'000'000);
  o.bracket = Bracket{.stop_trigger = Price::from_units(500),
                      .target_price = Price::from_units(9'000'000'000'000'000'000)};
  d.min_reward_risk(12'500);
  EXPECT_PASS(d, kDiscipline, o);
  d.min_reward_risk(12'501);
  EXPECT_REJECT(d, kDiscipline, o);
  d.min_reward_risk(std::numeric_limits<std::int64_t>::max());
  const Outcome out = d.check(RuleCode::kDiscipline, o);
  EXPECT_EQ(out.verdict, Verdict::kReject);
  EXPECT_EQ(out.current, 12'500);  // the ratio itself fits
  // A risk of nothing (stop at the entry): refused, never a division by zero.
  d.min_reward_risk(1);
  o.bracket->stop_trigger = *o.price;
  EXPECT_REJECT(d, kDiscipline, o);
}

// ---- a modify of the entry re-runs the bracket checks (D-59, D-58 (5)) ----

TEST(BracketModify, ARepriceOfABracketedEntryIsCheckedAgainstItsBracket) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  oms::Order o{.details = d.bracketed(Side::kBuy, rupees(97), rupees(104))};
  o.status = OrderStatus::kOpen;
  ASSERT_TRUE(o.broker_order_id.assign("B1"));
  // Down to 96.50 puts the stop above the entry.
  const ModifyDecision refused = gate.evaluate_modify(d.ctx, o, {.price = paise(9650)});
  ASSERT_TRUE(refused.rejection.has_value());
  EXPECT_EQ(reason_text(*refused.rejection), "R-ORDER-SHAPE:bracket-side");
  const ModifyDecision fine = gate.evaluate_modify(d.ctx, o, {.price = rupees(101)});
  ASSERT_TRUE(fine.approved.has_value()) << (fine.rejection ? reason_text(*fine.rejection) : "");
  EXPECT_EQ(fine.approved->order().bracket, o.details.bracket);
  // And the ratio, at the new entry.
  d.min_reward_risk(2 * kFromScale);
  const ModifyDecision ratio = gate.evaluate_modify(d.ctx, o, {.price = rupees(99)});  // 5 / 2 passes
  EXPECT_TRUE(ratio.approved.has_value());
  const ModifyDecision poor = gate.evaluate_modify(d.ctx, o, {.price = paise(10050)});  // 3.5 / 3.5
  ASSERT_TRUE(poor.rejection.has_value());
  EXPECT_EQ(reason_text(*poor.rejection), "R-DISCIPLINE:reward-risk");
}

// ---- a pure quantity cut skips the bracket's price checks (D-60 (9)) ----

// One rule with the facts evaluate_modify gives a pure cut, so the rule's own skip is what is tested.
Outcome check_pure_cut(const BracketDesk& d, RuleCode code, const OrderDetails& o, bool pure_cut) {
  const Rule* found = nullptr;
  for (const Rule& r : all_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  EXPECT_NE(found, nullptr);
  const GateFacts facts{.now = d.clock.now(),
                        .monotonic = d.clock.monotonic(),
                        .opening = true,  // positions not loaded: a cut too is judged opening (D-27)
                        .instrument = d.instruments.find(o.instrument_id),
                        .account = std::as_const(d.ctx).accounts.find(o.account_id),
                        .modify = true,
                        .pure_cut = pure_cut};
  return found->eval(d.ctx, o, facts);
}

oms::Order resting(const BracketDesk& d) {
  oms::Order o{.details = d.bracketed(Side::kBuy, rupees(97), rupees(104))};
  o.status = OrderStatus::kOpen;
  EXPECT_TRUE(o.broker_order_id.assign("B1"));
  return o;
}

TEST(BracketPureCut, ACutPassesAfterTheMarketHasMovedThroughTheStop) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  const oms::Order o = resting(d);
  d.tick(kEquity, rupees(96), d.clock.monotonic());  // below the stop at 97
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
  // The same cut with a price, even the order's own, re-runs every bracket check.
  const ModifyDecision priced = gate.evaluate_modify(d.ctx, o, {.qty = 5, .price = rupees(100)});
  ASSERT_TRUE(priced.rejection.has_value());
  EXPECT_EQ(reason_text(*priced.rejection), "R-ORDER-SHAPE:bracket-side");
  const ModifyDecision triggered = gate.evaluate_modify(d.ctx, o, {.qty = 5, .trigger = rupees(100)});
  ASSERT_TRUE(triggered.rejection.has_value());
  EXPECT_EQ(reason_text(*triggered.rejection), "R-ORDER-SHAPE");  // a LIMIT order takes no trigger
}

TEST(BracketPureCut, ACutWithATriggerReRunsTheBracketChecks) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  oms::Order o = resting(d);  // stop 97
  o.details.order_type = OrderType::kSl;
  o.details.trigger_price = rupees(99);
  d.tick(kEquity, rupees(96), d.clock.monotonic());
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
  // A trigger at or below the stop puts the stop inside the entry's fills.
  const ModifyDecision triggered = gate.evaluate_modify(d.ctx, o, {.qty = 5, .trigger = paise(9650)});
  ASSERT_TRUE(triggered.rejection.has_value());
  EXPECT_EQ(reason_text(*triggered.rejection), "R-ORDER-SHAPE:bracket-side");
}

TEST(BracketPureCut, EndToEndACutPassesWithTheRatioOnAndTheMarketThroughTheStop) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  oms::Order o = resting(d);
  o.details.bracket->target_price = paise(10050);  // reward 0.5 for risk 3: far below the limit
  d.min_reward_risk(2 * kFromScale);
  d.tick(kEquity, rupees(96), d.clock.monotonic());  // below the stop at 97
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
  EXPECT_FALSE(cut.rejection.has_value());
  // A reprice re-runs it all: with the market back at 100 the stop's side is fine, the ratio isn't. (The
  // order's own price isn't a reprice (D-59), so the cut would stay reducing and skip rule 22.)
  d.tick(kEquity, rupees(100), d.clock.monotonic());
  const ModifyDecision priced = gate.evaluate_modify(d.ctx, o, {.qty = 5, .price = paise(9950)});
  ASSERT_TRUE(priced.rejection.has_value());
  EXPECT_EQ(reason_text(*priced.rejection), "R-DISCIPLINE:reward-risk");
}

TEST(BracketPureCut, TheBracketChecksAreSkippedWithAStaleLtpAndTheRatioToo) {
  BracketDesk d;
  d.clock.advance(kLtpMaxAge + 1);                                     // no fresh LTP or quote
  OrderDetails o = d.bracketed(Side::kBuy, rupees(97), paise(10050));  // a poor ratio as well
  d.min_reward_risk(2 * kFromScale);
  expect_reason(check_pure_cut(d, RuleCode::kOrderShape, o, false), Verdict::kReject,
                RuleReason::kBracketBand);
  EXPECT_EQ(check_pure_cut(d, RuleCode::kOrderShape, o, true).verdict, Verdict::kPass);
  d.restamp_marks();
  d.tick(kEquity, rupees(100), d.clock.monotonic());
  expect_reason(check_pure_cut(d, RuleCode::kDiscipline, o, false), Verdict::kReject,
                RuleReason::kRewardRisk);
  EXPECT_EQ(check_pure_cut(d, RuleCode::kDiscipline, o, true).verdict, Verdict::kPass);
  // A target outside the band isn't reported again either.
  o.bracket->target_price = rupees(111);
  expect_reason(check_pure_cut(d, RuleCode::kOrderShape, o, false), Verdict::kWarn,
                RuleReason::kBracketTargetBand);
  EXPECT_EQ(check_pure_cut(d, RuleCode::kOrderShape, o, true).verdict, Verdict::kPass);
}

// End to end with a stale LTP: neither the bracket checks nor R-FAT-FINGER (D-61) refuse the cut. The same
// cut with the order's own price is checked in full.
TEST(BracketPureCut, AStaleLtpDoesNotRefuseTheCut) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  const oms::Order o = resting(d);
  d.clock.advance(kLtpMaxAge + 1);
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
  const ModifyDecision priced = gate.evaluate_modify(d.ctx, o, {.qty = 5, .price = rupees(100)});
  ASSERT_TRUE(priced.rejection.has_value());
  EXPECT_EQ(reason_text(*priced.rejection), "R-ORDER-SHAPE:bracket-band");
}

// An order that somehow has both a parent_id and a bracket: every modify of it is refused, except a pure cut,
// which only reduces risk.
TEST(BracketOnLeg, AModifyIsRefusedButAPureCutGoes) {
  BracketDesk d;
  const RiskGate gate = RiskGate::create(d.chain, d.clock).value();
  oms::Order o = resting(d);  // 10 at 100, stop 97
  o.details.parent_id = id_of(9);
  const auto expect_refused = [&](const ModifyRequest& request) {
    const ModifyDecision out = gate.evaluate_modify(d.ctx, o, request);
    EXPECT_FALSE(out.approved.has_value());
    ASSERT_TRUE(out.rejection.has_value());
    EXPECT_EQ(reason_text(*out.rejection), "R-ORDER-SHAPE:bracket-on-leg");
  };
  {
    SCOPED_TRACE("reprice");
    expect_refused({.price = rupees(101)});
  }
  {
    SCOPED_TRACE("raise");
    expect_refused({.qty = 12});
  }
  {
    SCOPED_TRACE("a cut that names a price, even the order's own");
    expect_refused({.qty = 5, .price = rupees(100)});
  }
  {
    SCOPED_TRACE("a cut that names a trigger");
    expect_refused({.qty = 5, .trigger = rupees(99)});
  }
  const ModifyDecision cut = gate.evaluate_modify(d.ctx, o, {.qty = 5});
  EXPECT_TRUE(cut.approved.has_value()) << (cut.rejection ? reason_text(*cut.rejection) : "");
  // The same leg without a bracket is repriced as any order is.
  o.details.bracket.reset();
  const ModifyDecision plain = gate.evaluate_modify(d.ctx, o, {.price = rupees(101)});
  EXPECT_TRUE(plain.approved.has_value()) << (plain.rejection ? reason_text(*plain.rejection) : "");
}

TEST(BracketPureCut, TheSlicedCheckStillApplies) {
  const BracketDesk d;
  OrderDetails o = d.bracketed(Side::kBuy, rupees(97), rupees(104));
  o.instrument_id = kSmallFreezeFut;
  o.qty = 100;  // above the largest child, 75
  expect_reason(check_pure_cut(d, RuleCode::kOrderShape, o, true), Verdict::kReject,
                RuleReason::kBracketSliced);
}

TEST(BracketReasons, EachReasonHasAStableCode) {
  const auto text = [](RuleCode code, RuleReason reason) {
    return reason_text(RuleResult{.code = code, .reason = reason});
  };
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketOnLeg), "R-ORDER-SHAPE:bracket-on-leg");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketSliced), "R-ORDER-SHAPE:bracket-sliced");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketReducing), "R-ORDER-SHAPE:bracket-reducing");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketSide), "R-ORDER-SHAPE:bracket-side");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketTick), "R-ORDER-SHAPE:bracket-tick");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketBand), "R-ORDER-SHAPE:bracket-band");
  EXPECT_EQ(text(RuleCode::kOrderShape, RuleReason::kBracketTargetBand), "R-ORDER-SHAPE:bracket-target");
  EXPECT_EQ(text(RuleCode::kDiscipline, RuleReason::kRewardRisk), "R-DISCIPLINE:reward-risk");
  EXPECT_EQ(text(RuleCode::kDiscipline, RuleReason::kNoBracket), "R-DISCIPLINE:no-bracket");
  EXPECT_EQ(text(RuleCode::kDiscipline, RuleReason::kNoTarget), "R-DISCIPLINE:no-target");
}

}  // namespace
}  // namespace vyuha::risk
// NOLINTEND(bugprone-unchecked-optional-access)
