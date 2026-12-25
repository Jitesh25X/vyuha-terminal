// The scope book (M2.4a): positions, P&L and exposure per scope, kept current by fills, marks and Greeks.

#include "vyuha/risk/scope_book.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include <gtest/gtest.h>

#include "vyuha/core/price.h"

// NOLINTBEGIN(bugprone-unchecked-optional-access): the tests that read a stale mark say it is there first
namespace vyuha::risk {
namespace {

using oms::Side;
using oms::Uuid;

constexpr std::int64_t kEquity = 1;
constexpr std::int64_t kOption = 2;
constexpr std::int64_t kFuture = 3;
constexpr std::int64_t kOption2 = 5;
constexpr std::int64_t kOption3 = 6;
constexpr Price rupees(std::int64_t r) { return Price::from_units(r * Price::kUnitsPerRupee); }
constexpr std::int64_t kRupee = Price::kUnitsPerRupee;

constexpr Uuid id_of(std::uint8_t b) {
  Uuid id;
  id.bytes.fill(b);
  return id;
}
constexpr Uuid kAccount = id_of(1);
constexpr Uuid kTrader = id_of(2);
constexpr Uuid kStrategy = id_of(3);
constexpr Uuid kOtherAccount = id_of(4);

struct Book {
  InstrumentTable instruments{16};
  ScopeBook book;

  explicit Book(std::size_t capacity = 256) : book(instruments, capacity) {
    EXPECT_TRUE(instruments.put(kEquity, {.lot_size = 1, .tick_size = Price::from_units(500)}));
    EXPECT_TRUE(instruments.put(kFuture, {.lot_size = 1,
                                          .tick_size = Price::from_units(500),
                                          .exchange = Exchange::kNfo,
                                          .segment = Segment::kFut,
                                          .underlying_id = kEquity}));
    EXPECT_TRUE(instruments.put(kOption3, {.lot_size = 65,
                                           .tick_size = Price::from_units(500),
                                           .exchange = Exchange::kNfo,
                                           .segment = Segment::kOpt,
                                           .underlying_id = kEquity}));
    EXPECT_TRUE(instruments.put(kOption2, {.lot_size = 65,
                                           .tick_size = Price::from_units(500),
                                           .exchange = Exchange::kNfo,
                                           .segment = Segment::kOpt,
                                           .underlying_id = kEquity}));
    EXPECT_TRUE(instruments.put(kOption, {.lot_size = 65,
                                          .tick_size = Price::from_units(500),
                                          .exchange = Exchange::kNfo,
                                          .segment = Segment::kOpt,
                                          .underlying_id = kEquity}));
  }
  static Attribution all() { return {.account = kAccount, .trader = kTrader, .strategy = kStrategy}; }
  bool fill(Side side, std::int64_t qty, Price price, std::int64_t instrument = kEquity,
            const Attribution& who = all(), std::int64_t cost = 0) {
    return book.apply_fill(
        {.who = who, .instrument_id = instrument, .side = side, .qty = qty, .price = price, .cost = cost});
  }
  [[nodiscard]] const Position* at(LimitScope kind, const Uuid& id, std::int64_t instrument = kEquity) const {
    return book.position(kind, id, instrument);
  }
};

TEST(ScopeBook, AFillOpensAPositionAtEveryScopeItIsCountedAt) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  for (const auto& [kind, id] :
       {std::pair{LimitScope::kDesk, Uuid{}}, std::pair{LimitScope::kAccount, kAccount},
        std::pair{LimitScope::kTrader, kTrader}, std::pair{LimitScope::kStrategy, kStrategy}}) {
    const Position* p = b.at(kind, id);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->net_qty, 10);
    EXPECT_EQ(p->avg_price, rupees(100));
  }
  EXPECT_EQ(b.at(LimitScope::kAccount, kOtherAccount), nullptr);
}

// D-35: an order placed in the broker's own app has no trader or strategy.
TEST(ScopeBook, AReconciledFillCountsOnlyAtAccountAndDeskScope) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kEquity, {.account = kAccount}));
  EXPECT_NE(b.at(LimitScope::kDesk, Uuid{}), nullptr);
  EXPECT_NE(b.at(LimitScope::kAccount, kAccount), nullptr);
  EXPECT_EQ(b.at(LimitScope::kTrader, kTrader), nullptr);
  EXPECT_EQ(b.at(LimitScope::kStrategy, kStrategy), nullptr);
  EXPECT_EQ(b.book.agg(LimitScope::kTrader, kTrader), nullptr);
}

TEST(ScopeBook, TheDeskAddsUpEveryAccount) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.fill(Side::kBuy, 5, rupees(100), kEquity, {.account = kOtherAccount}));
  EXPECT_EQ(b.at(LimitScope::kDesk, Uuid{})->net_qty, 15);
  EXPECT_EQ(b.at(LimitScope::kAccount, kAccount)->net_qty, 10);
  EXPECT_EQ(b.at(LimitScope::kAccount, kOtherAccount)->net_qty, 5);
}

TEST(ScopeBook, TheAveragePriceIsWeightedByQuantity) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.fill(Side::kBuy, 30, rupees(120)));
  EXPECT_EQ(b.at(LimitScope::kAccount, kAccount)->net_qty, 40);
  EXPECT_EQ(b.at(LimitScope::kAccount, kAccount)->avg_price, rupees(115));
}

TEST(ScopeBook, ReducingRealisesTheDifferenceAndKeepsTheAverage) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.fill(Side::kSell, 4, rupees(110)));
  const Position* p = b.at(LimitScope::kAccount, kAccount);
  EXPECT_EQ(p->net_qty, 6);
  EXPECT_EQ(p->avg_price, rupees(100));
  EXPECT_EQ(p->realised, Wide{4} * 10 * kRupee);
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{})->realised, Wide{4} * 10 * kRupee);
}

TEST(ScopeBook, AFlipRealisesTheClosedPartAndReopensTheRestAtTheFillPrice) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.fill(Side::kSell, 25, rupees(110)));
  const Position* p = b.at(LimitScope::kAccount, kAccount);
  EXPECT_EQ(p->net_qty, -15);
  EXPECT_EQ(p->avg_price, rupees(110));
  EXPECT_EQ(p->realised, Wide{10} * 10 * kRupee);
}

TEST(ScopeBook, AShortGainsWhenThePriceFalls) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(100)));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(90)));
  const Position* p = b.at(LimitScope::kAccount, kAccount);
  EXPECT_EQ(p->net_qty, 0);
  EXPECT_EQ(p->avg_price, Price{});
  EXPECT_EQ(p->realised, Wide{10} * 10 * kRupee);
}

TEST(ScopeBook, AMarkMovesUnrealisedAtEveryScopeWithoutWalkingThePositions) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(105), 1));
  EXPECT_EQ(b.book.agg(LimitScope::kTrader, kTrader)->unrealised, Wide{10} * 5 * kRupee);
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{})->unrealised, Wide{10} * 5 * kRupee);
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(95), 1));
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{})->unrealised, Wide{-10} * 5 * kRupee);
  // Not added twice: the same mark again changes nothing.
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(95), 1));
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{})->unrealised, Wide{-10} * 5 * kRupee);
}

TEST(ScopeBook, AMarkThatArrivedBeforeThePositionIsUsedByIt) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(105), 1));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->unrealised, Wide{10} * 5 * kRupee);
}

TEST(ScopeBook, PnlIsRealisedPlusUnrealisedMinusCosts) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kEquity, Book::all(), 50 * kRupee));
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(103), kEquity, Book::all(), 40 * kRupee));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->pnl(), Wide{10} * 3 * kRupee - Wide{90} * kRupee);
}

TEST(ScopeBook, ThePeakIsTheBestDayPnlAndABeginSessionStartsTheDayAtNothing) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(110), 1));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(104), 1));
  const ScopeAgg* agg = b.book.agg(LimitScope::kDesk, Uuid{});
  EXPECT_EQ(agg->peak_pnl, Wide{10} * 10 * kRupee);
  EXPECT_EQ(agg->pnl(), Wide{10} * 4 * kRupee);
  b.book.begin_session();
  EXPECT_EQ(agg->peak_pnl, 0);
  EXPECT_EQ(agg->day_pnl(), 0);
  EXPECT_EQ(agg->pnl(), Wide{10} * 4 * kRupee);  // what was carried over is still there, but isn't today's
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(102), 1));
  EXPECT_EQ(agg->day_pnl(), Wide{-10} * 2 * kRupee);
  EXPECT_EQ(agg->peak_pnl, 0);
}

TEST(ScopeBook, RepeatingAMarkChangesNeitherGrossNorTheUnderlyingNotional) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(105), 1));
  const Wide gross = b.book.agg(LimitScope::kDesk, Uuid{})->gross;
  const Wide underlying = b.book.underlying_notional(LimitScope::kDesk, Uuid{}, kEquity);
  EXPECT_EQ(gross, Wide{10} * 105 * kRupee);
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(105), 1));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(105), 1));
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{})->gross, gross);
  EXPECT_EQ(b.book.underlying_notional(LimitScope::kDesk, Uuid{}, kEquity), underlying);
}

TEST(ScopeBook, AFlatPositionNoLongerNeedsAMark) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  EXPECT_EQ(b.book.positions_without_mark(), 4);
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(100)));
  EXPECT_EQ(b.book.positions_without_mark(), 0);
}

// D-28: a held option's Greeks are in the totals, so they have to be fresh too.
TEST(ScopeBook, HeldGreeksAreFreshOnlyIfEveryOptionHeldHasRecentOnes) {
  Book b;
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));  // none held
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));  // none have arrived
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = 50 * kRupee, .vega = kRupee, .as_of = 1'000}));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'100, 100, 0));       // at the age
  EXPECT_FALSE(b.book.held_greeks_fresh(1'101, 100, 0));      // past it
  EXPECT_FALSE(b.book.held_greeks_fresh(999, 100, 0));        // from the future
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 1'000));  // at or before a pause
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 999));
}

TEST(ScopeBook, OnlyAnOptionStillHeldHasItsGreeksChecked) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption2));
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = kRupee, .vega = kRupee, .as_of = 100}));
  ASSERT_TRUE(b.book.set_greeks(kOption2, {.delta = kRupee, .vega = kRupee, .as_of = 1'000}));
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));     // the first is old
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption));  // flat: no longer held
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption2));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));  // held again, still old
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
}

// Offsetting positions leave the desk flat, but each side still has the option's Greeks in its totals.
TEST(ScopeBook, AnOptionIsHeldWhileAnyScopeHoldsItEvenIfTheDeskIsFlat) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption, {.account = kAccount}));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption, {.account = kOtherAccount}));
  EXPECT_EQ(b.at(LimitScope::kDesk, Uuid{}, kOption)->net_qty, 0);
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));  // no Greeks yet: it is held at two scopes
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = kRupee, .vega = kRupee, .as_of = 100}));
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));                             // and they are old
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption, {.account = kAccount}));  // this side is flat
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));  // the other still holds it
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption, {.account = kOtherAccount}));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));  // nobody does
}

TEST(ScopeBook, RemovingAHeldOptionThatIsNotTheLastKeepsTheOthersChecked) {
  Book b;
  for (const std::int64_t id : {kOption, kOption2, kOption3}) {
    ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), id));
    ASSERT_TRUE(b.book.set_greeks(id, {.delta = kRupee, .vega = kRupee, .as_of = 1'000}));
  }
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(
      b.book.set_greeks(kOption3, {.delta = kRupee, .vega = kRupee, .as_of = 10}));  // the last goes old
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption));  // the first, not the last, goes flat
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));     // the old one moved into its place
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption3));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption3));  // held again, and old
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption2));  // the last one that was added goes flat
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption2));
  ASSERT_TRUE(b.book.set_greeks(kOption3, {.delta = kRupee, .vega = kRupee, .as_of = 1'000}));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
}

// A share or a future has delta 1 and no vega by definition: held with no Greeks at all, it is still fresh.
TEST(ScopeBook, AHeldShareOrFutureNeedsNoGreeks) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kEquity));
  ASSERT_TRUE(b.fill(Side::kSell, 5, rupees(100), kFuture));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  EXPECT_EQ(b.book.options_without_greeks(), 0);
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));  // an option is another matter
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
}

// A position keeps what the instrument was when it was made: a master that later forgets it or calls it a
// share must not turn a held option into one (that would drop it out of the Greeks checks).
TEST(ScopeBook, AHeldOptionStaysAnOptionWhenTheMasterNowDescribesItAsAShare) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));
  EXPECT_EQ(b.book.options_without_greeks(), 4);  // one position at each of four scopes
  InstrumentRef share = *b.instruments.find(kOption);
  share.segment = Segment::kEq;
  ASSERT_TRUE(b.instruments.put(kOption, share));
  ASSERT_TRUE(b.book.set_mark(kOption, rupees(10), 1'000));
  EXPECT_EQ(b.book.options_without_greeks(), 4);  // still no Greeks, so still counted
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = 50 * kRupee, .vega = 2 * kRupee, .as_of = 10}));
  EXPECT_EQ(b.book.options_without_greeks(), 0);
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));  // its Greeks are stale
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->delta, Wide{-65} * 50 * kRupee);  // not the mark's
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = 50 * kRupee, .vega = 2 * kRupee, .as_of = 1'000}));
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
}

// ---- marks have an age (owner, 2026-11-15 and 2026-11-16) ----

// The window the tests use: marks of the order's own instrument and its underlying may be 100 old, any other
// held instrument's 1,000.
ScopeBook::MarkWindow window(Nanos now, Nanos stale_before = 0) {
  return {.monotonic = now, .stale_before = stale_before, .near_age = 100, .other_age = 1'000};
}

TEST(ScopeBook, TheOrdersOwnInstrumentNeedsAMarkWhetherHeldOrNot) {
  Book b;
  const auto none = b.book.stale_mark(kEquity, 0, window(1'000));
  ASSERT_TRUE(none.has_value());
  EXPECT_EQ(none->instrument_id, kEquity);
  EXPECT_EQ(none->max_age, 100);
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());  // nobody holds it
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());  // and held
}

TEST(ScopeBook, AMarkIsFreshAtExactlyTheMaximumAgeAndStaleOneNanosecondOver) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'100)).has_value());
  const auto stale = b.book.stale_mark(kEquity, 0, window(1'101));
  ASSERT_TRUE(stale.has_value());
  EXPECT_EQ(stale->instrument_id, kEquity);
}

TEST(ScopeBook, AMarkFromBeforeAPauseOrStampedInTheFutureIsNotFresh) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'050, 999)).has_value());
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(1'050, 1'000)).has_value());  // at the pause: not after it
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(999)).has_value());           // from the future
}

TEST(ScopeBook, TheUnderlyingIsJudgedLikeTheOwnInstrumentWhetherHeldOrNotAndNeedNotBeInTheTable) {
  Book b;
  constexpr std::int64_t kIndex = 900;  // not in the instrument table
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(100), 1'000));
  const auto none = b.book.stale_mark(kFuture, kIndex, window(1'000));
  ASSERT_TRUE(none.has_value());
  EXPECT_EQ(none->instrument_id, kIndex);
  EXPECT_EQ(none->max_age, 100);
  ASSERT_TRUE(b.book.set_mark(kIndex, rupees(100), 900));
  EXPECT_FALSE(b.book.stale_mark(kFuture, kIndex, window(1'000)).has_value());
  EXPECT_TRUE(b.book.stale_mark(kFuture, kIndex, window(1'001)).has_value());
  EXPECT_FALSE(b.book.stale_mark(kFuture, kFuture, window(1'000)).has_value());  // its own underlying: once
}

TEST(ScopeBook, OwnIsJudgedBeforeTheUnderlyingAndThatBeforeTheOthersHeld) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kOption2));
  EXPECT_EQ(b.book.stale_mark(kFuture, kEquity, window(1'000))->instrument_id, kFuture);
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(100), 1'000));
  EXPECT_EQ(b.book.stale_mark(kFuture, kEquity, window(1'000))->instrument_id, kEquity);
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  const auto other = b.book.stale_mark(kFuture, kEquity, window(1'000));
  ASSERT_TRUE(other.has_value());
  EXPECT_EQ(other->instrument_id, kOption2);
  EXPECT_EQ(other->max_age, 1'000);
}

TEST(ScopeBook, AnotherHeldInstrumentMayBeOlderButNotMissingOrFromBeforeAPauseOrFromTheFuture) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kFuture));
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());  // no mark at all
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(100), 1'000));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 2'000));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(2'000)).has_value());  // 1,000 old: at the age
  const auto old = b.book.stale_mark(kEquity, 0, window(2'001));
  ASSERT_TRUE(old.has_value());
  EXPECT_EQ(old->instrument_id, kFuture);
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(2'000, 1'000)).has_value());  // pause at its stamp
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(100), 2'001));
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(2'000)).has_value());  // stamped in the future
}

TEST(ScopeBook, AnOtherAgeShorterThanTheNearAgeNeverJudgesTheOwnInstrumentOrItsUnderlying) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kEquity));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kFuture));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kOption2));
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 950));
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(100), 950));
  ASSERT_TRUE(b.book.set_mark(kOption2, rupees(100), 995));
  ScopeBook::MarkWindow w = window(1'000);
  w.other_age = 10;                                                  // shorter than the near age of 100
  EXPECT_FALSE(b.book.stale_mark(kFuture, kEquity, w).has_value());  // 50 old, each at the near age
  w.monotonic = 1'005;
  EXPECT_FALSE(b.book.stale_mark(kFuture, kEquity, w).has_value());  // the other one is 10 old: at the age
  w.monotonic = 1'006;
  const auto other = b.book.stale_mark(kFuture, kEquity, w);
  ASSERT_TRUE(other.has_value());
  EXPECT_EQ(other->instrument_id, kOption2);
  EXPECT_EQ(other->max_age, 10);
}

TEST(ScopeBook, AFlatInstrumentIsNotCountedAndOneHeldInAnyScopeIs) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1'000));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kFuture, {.account = kAccount}));
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(100), kFuture, {.account = kOtherAccount}));  // the desk is flat
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(100), kFuture, {.account = kAccount}));
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());  // the other account still holds it
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kFuture, {.account = kOtherAccount}));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());
}

TEST(ScopeBook, ANewMarkRefreshesTheAge) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 10));
  EXPECT_TRUE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(101), 950));
  EXPECT_FALSE(b.book.stale_mark(kEquity, 0, window(1'000)).has_value());
}

TEST(ScopeBook, AnOptionClosedAndHeldAgainIsCheckedAgain) {
  Book b;
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = kRupee, .vega = kRupee, .as_of = 10}));
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kBuy, 65, rupees(10), kOption));  // closed: the only entry, and the last, goes
  EXPECT_TRUE(b.book.held_greeks_fresh(1'000, 100, 0));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));  // held again, with the same old Greeks
  EXPECT_FALSE(b.book.held_greeks_fresh(1'000, 100, 0));
}

TEST(ScopeBook, TheDataOnlyShareOfTheInstrumentTableIsExactlyHalf) {
  Book b;
  std::int64_t accepted = 0;
  for (std::int64_t id = 100'000; id < 110'000; ++id) {
    accepted += b.book.set_mark(id, rupees(100), 1) ? 1 : 0;
  }
  EXPECT_EQ(accepted, 4'096);  // half of 8,192
}

TEST(ScopeBook, AMarkForAnInstrumentNobodyHoldsIsDroppedOnceHalfTheTableIsUsedAndIsNotAnError) {
  Book b;
  std::int64_t refused = 0;
  for (std::int64_t id = 10'000; id < 15'000; ++id) {
    refused += b.book.set_mark(id, rupees(100), 1) ? 0 : 1;
  }
  EXPECT_GT(refused, 0);
  EXPECT_TRUE(b.book.healthy());
  EXPECT_TRUE(b.fill(Side::kBuy, 1, rupees(100)));  // the other half is kept for what is held
  EXPECT_TRUE(b.book.set_mark(kEquity, rupees(101), 1));
}

TEST(ScopeBook, OverflowOrClippingMakesTheBookUnhealthy) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  Book a;
  EXPECT_TRUE(a.book.add_open_orders(Book::all(), kMax));
  EXPECT_FALSE(a.book.add_open_orders(Book::all(), 1));
  EXPECT_FALSE(a.book.healthy());
  Book w;
  EXPECT_TRUE(w.book.add_working(Book::all(), kEquity, Side::kBuy, kMax));
  EXPECT_FALSE(w.book.add_working(Book::all(), kEquity, Side::kBuy, 1));
  EXPECT_FALSE(w.book.healthy());
  Book f;
  EXPECT_TRUE(f.fill(Side::kBuy, kMax, rupees(1)));
  EXPECT_TRUE(f.book.healthy());
  EXPECT_TRUE(f.fill(Side::kBuy, kMax, rupees(1)));  // the position can't be counted any more
  EXPECT_FALSE(f.book.healthy());
}

TEST(ScopeBook, PnlNeedsEveryOpenPositionToHaveAMark) {
  Book b;
  b.book.set_pnl_loaded(true);
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100)));
  EXPECT_EQ(b.book.positions_without_mark(), 4);  // desk, account, trader, strategy
  EXPECT_FALSE(b.book.pnl_loaded());
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1));
  EXPECT_EQ(b.book.positions_without_mark(), 0);
  EXPECT_TRUE(b.book.pnl_loaded());
  ASSERT_TRUE(b.fill(Side::kSell, 10, rupees(100)));  // flat again: nothing to mark
  EXPECT_TRUE(b.book.pnl_loaded());
}

TEST(ScopeBook, WorkingOrdersAndTheOpenOrderCountAreKeptPerScope) {
  Book b;
  ASSERT_TRUE(b.book.add_working(Book::all(), kEquity, Side::kBuy, 7));
  ASSERT_TRUE(b.book.add_open_orders(Book::all(), 1));
  EXPECT_EQ(b.at(LimitScope::kTrader, kTrader)->working_buy, 7);
  EXPECT_EQ(b.at(LimitScope::kTrader, kTrader)->working_sell, 0);
  EXPECT_EQ(b.book.agg(LimitScope::kStrategy, kStrategy)->open_orders, 1);
  ASSERT_TRUE(b.book.add_working(Book::all(), kEquity, Side::kBuy, -7));
  ASSERT_TRUE(b.book.add_open_orders(Book::all(), -1));
  EXPECT_EQ(b.at(LimitScope::kDesk, Uuid{})->working_buy, 0);
  EXPECT_TRUE(b.book.healthy());
}

TEST(ScopeBook, TakingOffMoreThanWasPutOnMakesTheBookUnhealthy) {
  Book b;
  b.book.set_positions_loaded(true);
  EXPECT_TRUE(b.book.positions_loaded());
  EXPECT_FALSE(b.book.add_working(Book::all(), kEquity, Side::kSell, -1));
  EXPECT_FALSE(b.book.healthy());
  EXPECT_FALSE(b.book.positions_loaded());
  Book c;
  EXPECT_FALSE(c.book.add_open_orders(Book::all(), -1));
  EXPECT_FALSE(c.book.healthy());
}

TEST(ScopeBook, ExposureAndTheUnderlyingNotionalAddUpAcrossInstruments) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(100), 1));
  ASSERT_TRUE(b.book.set_mark(kFuture, rupees(101), 1));
  ASSERT_TRUE(b.fill(Side::kBuy, 10, rupees(100), kEquity));
  ASSERT_TRUE(b.fill(Side::kSell, 5, rupees(101), kFuture));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->gross, Wide{1000 + 505} * kRupee);
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->delta, Wide{1000 - 505} * kRupee);
  EXPECT_EQ(b.book.underlying_notional(LimitScope::kAccount, kAccount, kEquity), Wide{1000 + 505} * kRupee);
  EXPECT_EQ(b.book.underlying_notional(LimitScope::kAccount, kAccount, 99), 0);
}

TEST(ScopeBook, AnOptionCountsForItsDeltaNotionalAndVegaOnceItHasGreeks) {
  Book b;
  ASSERT_TRUE(b.book.set_mark(kOption, rupees(10), 1));
  ASSERT_TRUE(b.fill(Side::kSell, 65, rupees(10), kOption));
  EXPECT_EQ(b.book.options_without_greeks(), 4);
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->delta, 0);
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = 50 * kRupee, .vega = 2 * kRupee, .as_of = 5}));
  EXPECT_EQ(b.book.options_without_greeks(), 0);
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->delta, Wide{-65} * 50 * kRupee);
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->vega, Wide{-65} * 2 * kRupee);
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->gross, Wide{65} * 50 * kRupee);  // delta-notional
  ASSERT_NE(b.book.greeks(kOption), nullptr);
  EXPECT_EQ(b.book.greeks(kOption)->as_of, 5);
  EXPECT_EQ(b.book.greeks(kEquity), nullptr);
  // New Greeks replace the old contribution, not add to it.
  ASSERT_TRUE(b.book.set_greeks(kOption, {.delta = 40 * kRupee, .vega = 2 * kRupee, .as_of = 6}));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->delta, Wide{-65} * 40 * kRupee);
}

TEST(ScopeBook, AFullTableMakesTheBookUnhealthyAndRefusesFurtherFills) {
  Book b(4);  // four positions: one fill at four scopes fills it
  b.book.set_positions_loaded(true);
  ASSERT_TRUE(b.fill(Side::kBuy, 1, rupees(100)));
  EXPECT_FALSE(b.fill(Side::kBuy, 1, rupees(100), kFuture));
  EXPECT_FALSE(b.book.healthy());
  EXPECT_FALSE(b.book.positions_loaded());
  EXPECT_FALSE(b.book.pnl_loaded());
}

TEST(ScopeBook, UnusableFillsAreRefusedAndLeaveNothing) {
  Book b;
  EXPECT_FALSE(b.fill(Side::kBuy, 0, rupees(100)));
  EXPECT_FALSE(b.fill(Side::kBuy, 5, Price{}));
  EXPECT_FALSE(b.fill(Side::kBuy, 5, rupees(100), 99));  // not in the instrument master
  EXPECT_EQ(b.book.agg(LimitScope::kDesk, Uuid{}), nullptr);
  EXPECT_TRUE(b.book.healthy());
}

TEST(ScopeBook, ManyScopesAndInstrumentsDontCollide) {
  Book b(4'096);
  for (std::uint8_t a = 1; a < 100; ++a) {
    ASSERT_TRUE(b.fill(Side::kBuy, a, rupees(100), kEquity, {.account = id_of(a)}));
  }
  for (std::uint8_t a = 1; a < 100; ++a) {
    ASSERT_NE(b.at(LimitScope::kAccount, id_of(a)), nullptr);
    EXPECT_EQ(b.at(LimitScope::kAccount, id_of(a))->net_qty, a);
  }
  EXPECT_EQ(b.at(LimitScope::kDesk, Uuid{})->net_qty, 99 * 100 / 2);
}

// ---- OCO bracket pairs in the working totals (D-43, D-58 (10)); M2.6 wires them from the OMS ----

constexpr Uuid kPair = id_of(40);
constexpr Uuid kOtherPair = id_of(41);

// The working sell quantity on the equity at every scope the pair counts at.
void expect_working_sell(const Book& b, std::int64_t qty) {
  for (const auto& [kind, id] :
       {std::pair{LimitScope::kDesk, Uuid{}}, std::pair{LimitScope::kAccount, kAccount},
        std::pair{LimitScope::kTrader, kTrader}, std::pair{LimitScope::kStrategy, kStrategy}}) {
    const Position* p = b.at(kind, id);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->working_sell, qty);
    EXPECT_EQ(p->working_buy, 0);
  }
}

TEST(ScopeBookOco, APairCountsOnceAsItsLargerLeg) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 10));
  expect_working_sell(b, 10);  // not 20: only one leg can fill
  EXPECT_EQ(b.book.oco_working(kPair), 10);
  ASSERT_TRUE(b.book.add_oco_pair(kOtherPair, Book::all(), kEquity, Side::kSell, 4, 7));
  expect_working_sell(b, 17);
  EXPECT_EQ(b.book.oco_working(kOtherPair), 7);
  EXPECT_TRUE(b.book.healthy());
}

TEST(ScopeBookOco, APairAddsToOrdinaryWorkingOrders) {
  Book b;
  ASSERT_TRUE(b.book.add_working(Book::all(), kEquity, Side::kSell, 5));
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 10));
  expect_working_sell(b, 15);
  ASSERT_TRUE(b.book.remove_oco_pair(kPair));
  expect_working_sell(b, 5);
}

TEST(ScopeBookOco, AFillOrCancelOfEitherLegTakesThePairOffTogether) {
  for (const bool stop_leg : {true, false}) {
    Book b;
    ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 10));
    // A partial fill of one leg: its remainder is set, and the other still counts the pair at 10.
    ASSERT_TRUE(
        b.book.set_oco_leg(kPair, stop_leg ? ScopeBook::OcoLeg::kStop : ScopeBook::OcoLeg::kTarget, 6));
    expect_working_sell(b, 10);
    // The other leg shrinks to match (D-58 (3)): the pair is now 6.
    ASSERT_TRUE(
        b.book.set_oco_leg(kPair, stop_leg ? ScopeBook::OcoLeg::kTarget : ScopeBook::OcoLeg::kStop, 6));
    expect_working_sell(b, 6);
    // The leg fills completely, or is cancelled: both come off.
    ASSERT_TRUE(b.book.remove_oco_pair(kPair));
    expect_working_sell(b, 0);
    EXPECT_FALSE(b.book.oco_working(kPair).has_value());
    EXPECT_TRUE(b.book.healthy());
  }
}

TEST(ScopeBookOco, AModifyMovesTheLargerLeg) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 6));
  expect_working_sell(b, 10);
  ASSERT_TRUE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kTarget, 12));  // the target grows past the stop
  expect_working_sell(b, 12);
  ASSERT_TRUE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kStop, 4));  // the smaller leg moves: no change
  expect_working_sell(b, 12);
  ASSERT_TRUE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kTarget, 3));  // now the stop is the larger
  expect_working_sell(b, 4);
  EXPECT_EQ(b.book.oco_working(kPair), 4);
  // Both legs at nothing takes the pair off.
  ASSERT_TRUE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kStop, 0));
  expect_working_sell(b, 3);
  ASSERT_TRUE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kTarget, 0));
  expect_working_sell(b, 0);
  EXPECT_FALSE(b.book.oco_working(kPair).has_value());
}

TEST(ScopeBookOco, ABuyPairCountsOnTheBuySide) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kBuy, 8, 5));
  EXPECT_EQ(b.at(LimitScope::kAccount, kAccount)->working_buy, 8);
  EXPECT_EQ(b.at(LimitScope::kAccount, kAccount)->working_sell, 0);
}

TEST(ScopeBookOco, AnOptionPairCountsItsShortLotsOnce) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kOption, Side::kSell, 130, 130));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->working_short_lots, 2 * kLimitScale);
  ASSERT_TRUE(b.book.remove_oco_pair(kPair));
  EXPECT_EQ(b.book.agg(LimitScope::kAccount, kAccount)->working_short_lots, 0);
}

TEST(ScopeBookOco, MisuseIsRefusedAndChangesNothing) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 10));
  EXPECT_FALSE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 3, 3));  // already there
  EXPECT_FALSE(b.book.set_oco_leg(kOtherPair, ScopeBook::OcoLeg::kStop, 3));          // unknown
  EXPECT_FALSE(b.book.remove_oco_pair(kOtherPair));
  EXPECT_FALSE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kStop, -1));  // negative
  EXPECT_FALSE(b.book.add_oco_pair(kOtherPair, Book::all(), kEquity, Side::kSell, -1, 5));
  EXPECT_FALSE(b.book.add_oco_pair(kOtherPair, Book::all(), kEquity, Side::kSell, 0, 0));  // nothing working
  expect_working_sell(b, 10);
  EXPECT_TRUE(b.book.healthy());
}

// The legs exist at the broker whether or not the book can count them, so a pair that can't be counted leaves
// the working totals short: the book is then unhealthy and refuses everything.
TEST(ScopeBookOco, APairOnAnInstrumentTheBookCantCountMarksItUnhealthy) {
  Book b;
  EXPECT_FALSE(b.book.add_oco_pair(kOtherPair, Book::all(), 999, Side::kSell, 1, 1));
  EXPECT_FALSE(b.book.oco_working(kOtherPair).has_value());
  EXPECT_FALSE(b.book.healthy());
}

// An instrument whose master row lost its lot size after the pair was counted (bad data on a reload): the
// update can't be applied, so the leg keeps its old quantity, the totals stay as they were, and the book is
// unhealthy.
TEST(ScopeBookOco, AFailedUpdateLeavesThePairAndTheTotalsAsTheyWere) {
  for (const bool remove : {false, true}) {
    Book b;
    ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kOption, Side::kSell, 130, 65));
    InstrumentRef broken = *b.instruments.find(kOption);
    broken.lot_size = 0;
    ASSERT_TRUE(b.instruments.put(kOption, broken));
    if (remove) {
      EXPECT_FALSE(b.book.remove_oco_pair(kPair));
    } else {
      EXPECT_FALSE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kStop, 260));
    }
    EXPECT_EQ(b.book.oco_working(kPair), 130);
    EXPECT_EQ(b.at(LimitScope::kAccount, kAccount, kOption)->working_sell, 130);
    EXPECT_FALSE(b.book.healthy());
  }
}

// Once the book is unhealthy (everything is refused until it is rebuilt) the pair calls change nothing.
TEST(ScopeBookOco, AnUnhealthyBookTakesNoPairChanges) {
  Book b;
  ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 10, 6));
  InstrumentRef broken = *b.instruments.find(kOption2);
  broken.lot_size = 0;
  ASSERT_TRUE(b.instruments.put(kOption2, broken));
  EXPECT_FALSE(b.book.add_working(Book::all(), kOption2, Side::kBuy, 65));
  ASSERT_FALSE(b.book.healthy());
  EXPECT_FALSE(b.book.add_oco_pair(kOtherPair, Book::all(), kEquity, Side::kSell, 3, 3));
  EXPECT_FALSE(b.book.set_oco_leg(kPair, ScopeBook::OcoLeg::kStop, 20));
  EXPECT_FALSE(b.book.remove_oco_pair(kPair));
  EXPECT_FALSE(b.book.oco_working(kOtherPair).has_value());
  EXPECT_EQ(b.book.oco_working(kPair), 10);
  expect_working_sell(b, 10);
}

TEST(ScopeBookOco, AFullPairTableMarksTheBookUnhealthy) {
  Book b;
  for (std::size_t i = 0; i < ScopeBook::kMaxOcoPairs; ++i) {
    Uuid id;
    id.bytes.at(0) = static_cast<std::uint8_t>(i & 0xffU);
    id.bytes.at(1) = static_cast<std::uint8_t>(i >> 8U);
    id.bytes.at(15) = 0xee;
    ASSERT_TRUE(b.book.add_oco_pair(id, Book::all(), kEquity, Side::kSell, 1, 1));
  }
  EXPECT_FALSE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 1, 1));
  EXPECT_FALSE(b.book.healthy());  // the working total would be short, so refuse everything
}

TEST(ScopeBookOco, ARemovedPairsSlotIsUsedAgain) {
  Book b;
  for (std::size_t round = 0; round < ScopeBook::kMaxOcoPairs + 5; ++round) {
    ASSERT_TRUE(b.book.add_oco_pair(kPair, Book::all(), kEquity, Side::kSell, 2, 1));
    ASSERT_TRUE(b.book.remove_oco_pair(kPair));
  }
  expect_working_sell(b, 0);
  EXPECT_TRUE(b.book.healthy());
}

// ---- the mark a MARKET bracket entry is priced from (D-58 (6)) ----

TEST(ScopeBook, AUsableMarkIsFreshAfterAnyPauseAndNotFromTheFuture) {
  Book b;
  const Nanos now = 100 * kNanosPerSecond;
  ASSERT_TRUE(b.book.set_mark(kEquity, rupees(101), now));
  const ScopeBook::MarkWindow window{.monotonic = now + kNanosPerSecond, .near_age = 3 * kNanosPerSecond};
  EXPECT_EQ(b.book.usable_mark(kEquity, window), rupees(101));
  EXPECT_FALSE(b.book.usable_mark(kFuture, window).has_value());  // no mark
  ScopeBook::MarkWindow edge = window;
  edge.monotonic = now + (3 * kNanosPerSecond);  // exactly the age allowed: still usable
  EXPECT_EQ(b.book.usable_mark(kEquity, edge), rupees(101));
  ScopeBook::MarkWindow old = window;
  old.monotonic = now + (3 * kNanosPerSecond) + 1;
  EXPECT_FALSE(b.book.usable_mark(kEquity, old).has_value());
  ScopeBook::MarkWindow paused = window;
  paused.stale_before = now;
  EXPECT_FALSE(b.book.usable_mark(kEquity, paused).has_value());
  ScopeBook::MarkWindow early = window;
  early.monotonic = now - 1;
  EXPECT_FALSE(b.book.usable_mark(kEquity, early).has_value());
}

}  // namespace
}  // namespace vyuha::risk
// NOLINTEND(bugprone-unchecked-optional-access)
