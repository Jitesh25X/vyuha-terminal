// The gate framework's own cost: the full 22-rule chain with rules that only pass, so the number is the
// table walk, the stamp and building the ApprovedOrder. M2.3 adds an entry per rule (target: p99 < 20 µs).
// Run from the release preset: ./build/release/bench/vyuha_bench --benchmark_filter=RiskGate

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>

#include "vyuha/core/clock.h"
#include "vyuha/md/session.h"
#include "vyuha/risk/discipline_table.h"
#include "vyuha/risk/margin_cache.h"
#include "vyuha/risk/risk_gate.h"
#include "vyuha/risk/rules.h"
#include "vyuha/risk/scope_book.h"

namespace {

using vyuha::risk::GateContext;
using vyuha::risk::GateFacts;
using vyuha::risk::Outcome;
using vyuha::risk::Rule;
using vyuha::risk::RuleCode;

Outcome pass(const GateContext& /*ctx*/, const vyuha::oms::OrderDetails& order,
             const GateFacts& /*facts*/) noexcept {
  return {.current = order.qty};
}

template <std::size_t... I>
constexpr std::array<Rule, vyuha::risk::kRuleCount> all_pass(std::index_sequence<I...> /*seq*/) {
  return {Rule{.code = static_cast<RuleCode>(I + 1), .eval = &pass}...};
}
constexpr auto kChain = all_pass(std::make_index_sequence<vyuha::risk::kRuleCount>{});

void BM_RiskGateFullChainPasses(benchmark::State& state) {
  const vyuha::WallClock clock;
  const auto gate = vyuha::risk::RiskGate::create(kChain, clock).value();
  GateContext ctx{};
  vyuha::oms::OrderDetails order{.is_paper = vyuha::oms::kPaperOrder};
  order.qty = 50;
  order.price = vyuha::Price::from_units(1'000'000);
  for (auto _ : state) {
    auto decision = gate.evaluate(ctx, order);
    benchmark::DoNotOptimize(decision);
  }
}
BENCHMARK(BM_RiskGateFullChainPasses);

// The NFR is a percentile (PRD §10: gate p99 < 20 µs), so this times every evaluation and reports p50, p99
// and p99.9 as counters. Each sample includes one steady_clock read pair (tens of ns), so it overstates a
// little. Local numbers are for comparison within one machine; the official ones come from the staging VM.
void BM_RiskGateFullChainPercentiles(benchmark::State& state) {
  const vyuha::WallClock clock;
  const auto gate = vyuha::risk::RiskGate::create(kChain, clock).value();
  GateContext ctx{};
  vyuha::oms::OrderDetails order{.is_paper = vyuha::oms::kPaperOrder};
  order.qty = 50;
  order.price = vyuha::Price::from_units(1'000'000);
  std::vector<std::int64_t> samples;
  samples.reserve(static_cast<std::size_t>(state.max_iterations));
  for (auto _ : state) {
    const auto start = std::chrono::steady_clock::now();
    auto decision = gate.evaluate(ctx, order);
    benchmark::DoNotOptimize(decision);
    const auto end = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
  }
  std::ranges::sort(samples);
  const auto at = [&](double q) {
    const auto i = static_cast<std::size_t>(q * static_cast<double>(samples.size() - 1));
    return static_cast<double>(samples.at(i));
  };
  state.counters["p50_ns"] = at(0.50);
  state.counters["p99_ns"] = at(0.99);
  state.counters["p999_ns"] = at(0.999);
  state.counters["max_ns"] = static_cast<double>(samples.back());
}
BENCHMARK(BM_RiskGateFullChainPercentiles)->Iterations(1'000'000);

// The real rules from here on. Every lookup hits, so nothing is cut short before the rule being timed.
struct BenchDesk {
  static constexpr vyuha::Nanos kNow = (vyuha::Nanos{20'766} * vyuha::Nanos{1'440} * vyuha::kNanosPerMinute) -
                                       vyuha::md::kIstOffset + (vyuha::Nanos{600} * vyuha::kNanosPerMinute);
  static constexpr std::int64_t kScale = vyuha::risk::kLimitScale;

  vyuha::SimClock clock{kNow};
  vyuha::risk::InstrumentTable instruments{70'000};
  vyuha::md::LastValueBook book{70'000};
  std::unique_ptr<GateContext> ctx{std::make_unique<GateContext>()};
  vyuha::oms::Uuid account;
  vyuha::oms::Uuid user;

  BenchDesk() {
    using vyuha::risk::LimitKey;
    account.bytes.fill(1);
    user.bytes.fill(2);
    ctx->instruments = &instruments;
    ctx->book = &book;
    ctx->calendar.set_covered_until(kNow + (vyuha::Nanos{1'440} * vyuha::kNanosPerMinute));
    for (std::int64_t id = 1; id <= 65'000; ++id) {
      static_cast<void>(instruments.put(id, {.lot_size = 1,
                                             .tick_size = vyuha::Price::from_units(500),
                                             .exchange = vyuha::risk::Exchange::kNse}));
      vyuha::md::Tick tick;
      tick.instrument_id = static_cast<vyuha::md::InstrumentId>(id);
      tick.ltp = vyuha::Price::from_units(1'000'000);
      tick.recv_ts = kNow;
      tick.recv_mono = kNow;
      static_cast<void>(book.update(tick));
    }
    static_cast<void>(ctx->accounts.put({.id = account,
                                         .session_connected = true,
                                         .token_expires_at = kNow + vyuha::kNanosPerSecond,
                                         .ops_cap = 10}));
    static_cast<void>(
        ctx->entitlements.put({.user = user, .account = account, .can_trade = true, .can_live = true}));
    const auto limit = [this](LimitKey key, std::int64_t value) {
      static_cast<void>(ctx->limits.add(key, {.value = value}));
    };
    limit(LimitKey::kMaxOrderValue, 500'000 * kScale);
    limit(LimitKey::kMaxOrderQtyLots, 100'000 * kScale);
    limit(LimitKey::kFatFingerPct, 5 * kScale);
    limit(LimitKey::kFatFingerPctOpt, 30 * kScale);
    limit(LimitKey::kDupWindowMs, 1'500 * kScale);
    limit(LimitKey::kAllowMarketOrders, 1 * kScale);
    limit(LimitKey::kAllowMisAfter, 1510 * kScale);
    limit(LimitKey::kTradingWindowStart, 915 * kScale);
    limit(LimitKey::kTradingWindowEnd, 1530 * kScale);
  }

  [[nodiscard]] vyuha::oms::OrderDetails order() const {
    vyuha::oms::OrderDetails o{.is_paper = vyuha::oms::kPaperOrder};
    o.account_id = account;
    o.user_id = user;
    o.instrument_id = 42;
    o.qty = 10;
    o.price = vyuha::Price::from_units(1'000'000);
    return o;
  }

  // Leaves room for one more, with every entry live: the longest scan R-DUP can make.
  void fill_duplicate_table() {
    for (std::size_t i = 0; i + 1 < vyuha::risk::DupTable::kCapacity; ++i) {
      ctx->dup.entries.at(i) = vyuha::risk::DupEntry{.account = account,
                                                     .instrument_id = 42,
                                                     .qty = 1'000'000 + static_cast<std::int32_t>(i),
                                                     .ts = kNow,
                                                     .keep = 3'600 * vyuha::kNanosPerSecond};
    }
    ctx->dup.count = vyuha::risk::DupTable::kCapacity - 1;
  }
};

void record_percentiles(benchmark::State& state, std::vector<std::int64_t>& samples) {
  std::ranges::sort(samples);
  const auto at = [&](double q) {
    return static_cast<double>(
        samples.at(static_cast<std::size_t>(q * static_cast<double>(samples.size() - 1))));
  };
  state.counters["p50_ns"] = at(0.50);
  state.counters["p99_ns"] = at(0.99);
  state.counters["p999_ns"] = at(0.999);
  state.counters["max_ns"] = static_cast<double>(samples.back());
}

// A scope book with 500 instruments held at three scopes, and loose limits for the scope rules (M2.4a).
void prepare_scope_book(BenchDesk& desk, vyuha::risk::ScopeBook& book) {
  using vyuha::risk::LimitKey;
  constexpr std::int64_t kScale = BenchDesk::kScale;
  desk.ctx->scopes = &book;
  book.set_positions_loaded(true);
  book.set_pnl_loaded(true);
  const vyuha::risk::Attribution who{.account = desk.account, .trader = desk.user};
  for (std::int64_t id = 1; id <= 500; ++id) {
    static_cast<void>(book.set_mark(id, vyuha::Price::from_units(1'000'000), BenchDesk::kNow));
    static_cast<void>(book.apply_fill({.who = who,
                                       .instrument_id = id,
                                       .side = vyuha::oms::Side::kBuy,
                                       .qty = 100,
                                       .price = vyuha::Price::from_units(1'000'000)}));
  }
  static_cast<void>(book.add_open_orders(who, 5));
  const auto limit = [&desk](LimitKey key, std::int64_t value) {
    static_cast<void>(desk.ctx->limits.add(key, {.value = value}));
  };
  limit(LimitKey::kMaxOpenOrders, 1'000 * kScale);
  limit(LimitKey::kMaxPositionLots, 1'000'000 * kScale);
  limit(LimitKey::kMaxPositionNotional, 1'000'000'000'000'000);
  limit(LimitKey::kMaxGrossExposure, 1'000'000'000'000'000);
  limit(LimitKey::kMaxNetDeltaInr, 1'000'000'000'000'000);
  limit(LimitKey::kMaxNetVegaInr, 1'000'000'000'000'000);
  limit(LimitKey::kMaxDailyLoss, 1'000'000'000'000'000);
  limit(LimitKey::kMaxDrawdownFromPeak, 1'000'000'000'000'000);
  limit(LimitKey::kMaxShortOptionLots, 1'000'000 * kScale);
  limit(LimitKey::kMarginBufferPct, 10 * kScale);
  limit(LimitKey::kMinRewardRisk, 0);  // off, the desk default (D-33)
}

// The tables rules 21 and 22 read, loaded and fresh.
struct LateData {
  vyuha::risk::MarginCache margin;
  vyuha::risk::DisciplineTable discipline;
  void attach(BenchDesk& desk) {
    desk.ctx->margin = &margin;
    desk.ctx->discipline = &discipline;
    discipline.set_loaded(true);
    static_cast<void>(margin.set_available(desk.account, 1'000'000'000'000'000, BenchDesk::kNow));
  }
};

// One scope rule on its own, with a book of 1,500 positions.
void BM_ScopeRule(benchmark::State& state, RuleCode code) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::scope_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  const std::array<Rule, 1> one{*found};
  const auto gate = vyuha::risk::RiskGate::create(one, desk.clock).value();
  const vyuha::oms::OrderDetails order = desk.order();
  for (auto _ : state) {
    auto decision = gate.evaluate(*desk.ctx, order);
    benchmark::DoNotOptimize(decision);
  }
}
BENCHMARK_CAPTURE(BM_ScopeRule, open_orders, RuleCode::kOpenOrders);
BENCHMARK_CAPTURE(BM_ScopeRule, position, RuleCode::kPosition);
BENCHMARK_CAPTURE(BM_ScopeRule, exposure, RuleCode::kExposure);
BENCHMARK_CAPTURE(BM_ScopeRule, greeks, RuleCode::kGreeks);
BENCHMARK_CAPTURE(BM_ScopeRule, loss_daily, RuleCode::kLossDaily);
BENCHMARK_CAPTURE(BM_ScopeRule, drawdown, RuleCode::kDrawdown);

// Rules 18, 21 and 22 on their own, called directly so a live order isn't stopped by the incomplete-chain
// check.
void BM_LateRule(benchmark::State& state, RuleCode code, bool live) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::late_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  vyuha::oms::OrderDetails order = desk.order();
  order.is_paper = live ? vyuha::oms::kLiveOrder : vyuha::oms::kPaperOrder;
  const vyuha::risk::GateFacts facts{.now = BenchDesk::kNow,
                                     .monotonic = BenchDesk::kNow,
                                     .opening = true,
                                     .instrument = desk.instruments.find(order.instrument_id),
                                     .account = std::as_const(*desk.ctx).accounts.find(order.account_id)};
  for (auto _ : state) {
    auto outcome = found->eval(*desk.ctx, order, facts);
    benchmark::DoNotOptimize(outcome);
  }
}
BENCHMARK_CAPTURE(BM_LateRule, short_opt_equity_sell, RuleCode::kShortOpt, false);
BENCHMARK_CAPTURE(BM_LateRule, margin_paper, RuleCode::kMargin, false);
BENCHMARK_CAPTURE(BM_LateRule, margin_live, RuleCode::kMargin, true);
BENCHMARK_CAPTURE(BM_LateRule, discipline_live, RuleCode::kDiscipline, true);

// The worst case for the cover check: an account long 800 options of one underlying across 16 expiries, and a
// short call of its own to cover. The check walks that underlying's positions and nothing else.
void BM_ShortOptCover(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  const vyuha::risk::Attribution who{.account = desk.account, .trader = desk.user};
  const vyuha::Nanos expiry =
      BenchDesk::kNow + (vyuha::Nanos{3} * vyuha::Nanos{1'440} * vyuha::kNanosPerMinute);
  for (std::int64_t i = 0; i < 800; ++i) {
    const std::int64_t id = 66'000 + i;
    static_cast<void>(desk.instruments.put(
        id, {.lot_size = 65,
             .tick_size = vyuha::Price::from_units(500),
             .exchange = vyuha::risk::Exchange::kNfo,
             .segment = vyuha::risk::Segment::kOpt,
             .expires_at = expiry + (vyuha::Nanos{i % 16} * vyuha::Nanos{1'440} * vyuha::kNanosPerMinute),
             .underlying_id = 1,
             .option_kind = vyuha::risk::OptionKind::kCall,
             .freeze_qty = 1'000'000}));
    static_cast<void>(book.apply_fill({.who = who,
                                       .instrument_id = id,
                                       .side = vyuha::oms::Side::kBuy,
                                       .qty = 65,
                                       .price = vyuha::Price::from_units(1'000'000)}));
  }
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::late_rules()) {
    if (r.code == RuleCode::kShortOpt) {
      found = &r;
    }
  }
  vyuha::oms::OrderDetails order = desk.order();
  order.instrument_id = 66'000;
  order.side = vyuha::oms::Side::kSell;
  order.qty = 65;
  const vyuha::risk::GateFacts facts{.now = BenchDesk::kNow,
                                     .monotonic = BenchDesk::kNow,
                                     .opening = true,
                                     .instrument = desk.instruments.find(order.instrument_id),
                                     .account = std::as_const(*desk.ctx).accounts.find(order.account_id)};
  for (auto _ : state) {
    auto outcome = found->eval(*desk.ctx, order, facts);
    if (outcome.verdict != vyuha::risk::Verdict::kPass) {
      state.SkipWithError("the bench order wasn't covered, so this isn't timing the whole walk");
      break;
    }
    benchmark::DoNotOptimize(outcome);
  }
}
BENCHMARK(BM_ShortOptCover);

// The same rules for a LIVE order, which also reads the age of every held mark: the scan over the 500
// instruments held. Called directly so the incomplete-chain refusal doesn't stop a live order.
void BM_ScopeRuleLive(benchmark::State& state, RuleCode code) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::scope_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  vyuha::oms::OrderDetails order = desk.order();
  order.is_paper = vyuha::oms::kLiveOrder;
  const vyuha::risk::GateFacts facts{.now = BenchDesk::kNow,
                                     .monotonic = BenchDesk::kNow,
                                     .opening = true,
                                     .instrument = desk.instruments.find(order.instrument_id),
                                     .account = std::as_const(*desk.ctx).accounts.find(order.account_id)};
  for (auto _ : state) {
    auto outcome = found->eval(*desk.ctx, order, facts);
    if (outcome.verdict != vyuha::risk::Verdict::kPass) {
      state.SkipWithError("the live bench order was refused, so this isn't timing the mark scan");
      break;
    }
    benchmark::DoNotOptimize(outcome);
  }
}
BENCHMARK_CAPTURE(BM_ScopeRuleLive, position, RuleCode::kPosition);
BENCHMARK_CAPTURE(BM_ScopeRuleLive, exposure, RuleCode::kExposure);
BENCHMARK_CAPTURE(BM_ScopeRuleLive, loss_daily, RuleCode::kLossDaily);

// The mark check on its own: an order's instrument and its underlying (both held here, so the scan skips
// them) and every other instrument held (500 of them), each with a mark, so it walks the whole list.
void BM_StaleMark(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  const vyuha::risk::ScopeBook::MarkWindow window{.monotonic = BenchDesk::kNow,
                                                  .stale_before = 0,
                                                  .near_age = vyuha::risk::kMarkMaxAge,
                                                  .other_age = vyuha::risk::kDefaultMarkMaxAgeOther};
  for (auto _ : state) {
    auto stale = std::as_const(book).stale_mark(1, 2, window);
    benchmark::DoNotOptimize(stale);
    if (stale.has_value()) {
      state.SkipWithError("a mark was stale, so the scan stopped early");
      break;
    }
  }
}
BENCHMARK(BM_StaleMark);

// The worst case for the uncover check: an account holding 800 option positions of one underlying across 16
// expiries, a short of its own, and an order that sells one of the longs. The check walks every one of them.
void BM_ShortOptUncover(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  const vyuha::risk::Attribution who{.account = desk.account, .trader = desk.user};
  const vyuha::Nanos expiry =
      BenchDesk::kNow + (vyuha::Nanos{3} * vyuha::Nanos{1'440} * vyuha::kNanosPerMinute);
  for (std::int64_t i = 0; i < 800; ++i) {
    const std::int64_t id = 66'000 + i;
    static_cast<void>(desk.instruments.put(
        id, {.lot_size = 65,
             .tick_size = vyuha::Price::from_units(500),
             .exchange = vyuha::risk::Exchange::kNfo,
             .segment = vyuha::risk::Segment::kOpt,
             .expires_at = expiry + (vyuha::Nanos{i % 16} * vyuha::Nanos{1'440} * vyuha::kNanosPerMinute),
             .underlying_id = 1,
             .option_kind = vyuha::risk::OptionKind::kCall,
             .freeze_qty = 1'000'000}));
    // Longs everywhere but the last: that one is a short of the first expiry, which the longs there cover.
    static_cast<void>(book.apply_fill({.who = who,
                                       .instrument_id = id,
                                       .side = i == 799 ? vyuha::oms::Side::kSell : vyuha::oms::Side::kBuy,
                                       .qty = 65,
                                       .price = vyuha::Price::from_units(1'000'000)}));
  }
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::late_rules()) {
    if (r.code == RuleCode::kShortOpt) {
      found = &r;
    }
  }
  vyuha::oms::OrderDetails order = desk.order();
  order.instrument_id = 66'000;
  order.side = vyuha::oms::Side::kSell;
  order.qty = 65;
  const vyuha::risk::GateFacts facts{
      .now = BenchDesk::kNow,
      .monotonic = BenchDesk::kNow,
      .opening = false,  // it closes a long: rule 18 asks only whether it uncovers
      .instrument = desk.instruments.find(order.instrument_id),
      .account = std::as_const(*desk.ctx).accounts.find(order.account_id)};
  for (auto _ : state) {
    auto outcome = found->eval(*desk.ctx, order, facts);
    if (outcome.verdict != vyuha::risk::Verdict::kPass) {
      state.SkipWithError("the bench order was refused, so this isn't timing the whole walk");
      break;
    }
    benchmark::DoNotOptimize(outcome);
  }
}
BENCHMARK(BM_ShortOptUncover);

// The book's updates: a fill, and a mark that moves three positions' P&L.
void BM_ScopeBookFill(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  const vyuha::risk::Fill fill{.who = {.account = desk.account, .trader = desk.user},
                               .instrument_id = 42,
                               .side = vyuha::oms::Side::kBuy,
                               .qty = 1,
                               .price = vyuha::Price::from_units(1'000'000)};
  for (auto _ : state) {
    benchmark::DoNotOptimize(book.apply_fill(fill));
  }
}
BENCHMARK(BM_ScopeBookFill);

void BM_ScopeBookMark(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  std::int64_t i = 0;
  for (auto _ : state) {
    benchmark::DoNotOptimize(
        book.set_mark(42, vyuha::Price::from_units(1'000'000 + ((++i & 1) * 500)), BenchDesk::kNow));
  }
}
BENCHMARK(BM_ScopeBookMark);

// One real rule, on its own: the entry each rule ships with. An order that keeps passing would fill the
// stateful rules' tables, so each iteration starts them empty.
void BM_RiskRule(benchmark::State& state, RuleCode code) {
  BenchDesk desk;
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::pre_trade_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  const std::array<Rule, 1> one{*found};
  const auto gate = vyuha::risk::RiskGate::create(one, desk.clock).value();
  const vyuha::oms::OrderDetails order = desk.order();
  for (auto _ : state) {
    desk.ctx->dup.count = 0;
    desk.ctx->accounts.find(desk.account)->ops = {};  // the budget is not what is being timed
    auto decision = gate.evaluate(*desk.ctx, order);
    benchmark::DoNotOptimize(decision);
  }
}
BENCHMARK_CAPTURE(BM_RiskRule, kill, RuleCode::kKill);
BENCHMARK_CAPTURE(BM_RiskRule, live_disabled, RuleCode::kLiveDisabled);
BENCHMARK_CAPTURE(BM_RiskRule, entitle, RuleCode::kEntitle);
BENCHMARK_CAPTURE(BM_RiskRule, session, RuleCode::kSession);
BENCHMARK_CAPTURE(BM_RiskRule, mkt_hours, RuleCode::kMktHours);
BENCHMARK_CAPTURE(BM_RiskRule, instr_ban, RuleCode::kInstrBan);
BENCHMARK_CAPTURE(BM_RiskRule, instr_restricted, RuleCode::kInstrRestricted);
BENCHMARK_CAPTURE(BM_RiskRule, instr_expired, RuleCode::kInstrExpired);
BENCHMARK_CAPTURE(BM_RiskRule, order_shape, RuleCode::kOrderShape);
BENCHMARK_CAPTURE(BM_RiskRule, fat_finger, RuleCode::kFatFinger);
BENCHMARK_CAPTURE(BM_RiskRule, order_value, RuleCode::kOrderValue);
BENCHMARK_CAPTURE(BM_RiskRule, dup, RuleCode::kDup);
BENCHMARK_CAPTURE(BM_RiskRule, ops, RuleCode::kOps);

// A rule on a stop with a known circuit band, which takes the branches a plain LIMIT order skips (M2.3b).
void BM_RiskRuleStop(benchmark::State& state, RuleCode code, vyuha::oms::OrderType type) {
  BenchDesk desk;
  vyuha::risk::InstrumentRef banded = *desk.instruments.find(42);
  banded.lower_circuit = vyuha::Price::from_units(900'000);
  banded.upper_circuit = vyuha::Price::from_units(1'100'000);
  static_cast<void>(desk.instruments.put(42, banded));
  const Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::pre_trade_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  const std::array<Rule, 1> one{*found};
  const auto gate = vyuha::risk::RiskGate::create(one, desk.clock).value();
  vyuha::oms::OrderDetails order = desk.order();
  order.order_type = type;
  order.price =
      type == vyuha::oms::OrderType::kSl ? std::optional{vyuha::Price::from_units(1'020'000)} : std::nullopt;
  order.trigger_price = vyuha::Price::from_units(1'010'000);
  for (auto _ : state) {
    auto decision = gate.evaluate(*desk.ctx, order);
    benchmark::DoNotOptimize(decision);
  }
}
BENCHMARK_CAPTURE(BM_RiskRuleStop, fat_finger_stop_market, RuleCode::kFatFinger, vyuha::oms::OrderType::kSlM);

// M2.5c2: an entry with a bracket (stop-limit leg and target), on a banded instrument. R-ORDER-SHAPE checks
// the legs' grid, sides, the stop's band and the target's band (D-58 (5)) and the freeze test (D-58 (4));
// R-DISCIPLINE with min_reward_risk on works out the ratio (D-33). A MARKET entry takes its price from the
// quote (D-58 (6)). Called directly, so the rule's own cost is what is timed.
void BM_BracketRule(benchmark::State& state, RuleCode code, vyuha::oms::OrderType type) {
  using vyuha::Price;
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  desk.ctx->limits.counts.at(static_cast<std::size_t>(vyuha::risk::LimitKey::kMinRewardRisk)) = 0;
  static_cast<void>(desk.ctx->limits.add(vyuha::risk::LimitKey::kMinRewardRisk, {.value = 15'000}));  // 1.5
  vyuha::risk::InstrumentRef banded = *desk.instruments.find(42);
  banded.lower_circuit = Price::from_units(900'000);
  banded.upper_circuit = Price::from_units(1'100'000);
  static_cast<void>(desk.instruments.put(42, banded));
  vyuha::md::Tick tick;
  tick.instrument_id = 42;
  tick.ltp = Price::from_units(1'000'000);
  tick.bid = Price::from_units(999'500);
  tick.ask = Price::from_units(1'000'500);
  tick.recv_ts = BenchDesk::kNow;
  tick.recv_mono = BenchDesk::kNow;
  static_cast<void>(desk.book.update(tick));
  const vyuha::risk::Rule* found = nullptr;
  for (const Rule& r : vyuha::risk::all_rules()) {
    if (r.code == code) {
      found = &r;
    }
  }
  vyuha::oms::OrderDetails order = desk.order();
  order.order_type = type;
  if (type == vyuha::oms::OrderType::kMarket) {
    order.price.reset();
  }
  order.bracket = vyuha::oms::Bracket{.stop_trigger = Price::from_units(980'000),
                                      .stop_price = Price::from_units(979'500),
                                      .target_price = Price::from_units(1'040'000)};
  const vyuha::risk::GateFacts facts{.now = BenchDesk::kNow,
                                     .monotonic = BenchDesk::kNow,
                                     .opening = true,
                                     .instrument = desk.instruments.find(order.instrument_id),
                                     .account = std::as_const(*desk.ctx).accounts.find(order.account_id)};
  for (auto _ : state) {
    auto outcome = found->eval(*desk.ctx, order, facts);
    if (outcome.verdict != vyuha::risk::Verdict::kPass) {
      state.SkipWithError("the bracket was refused, so this isn't timing every check");
      break;
    }
    benchmark::DoNotOptimize(outcome);
  }
}
BENCHMARK_CAPTURE(BM_BracketRule, order_shape_limit, RuleCode::kOrderShape, vyuha::oms::OrderType::kLimit);
BENCHMARK_CAPTURE(BM_BracketRule, order_shape_market, RuleCode::kOrderShape, vyuha::oms::OrderType::kMarket);
BENCHMARK_CAPTURE(BM_BracketRule, discipline_limit, RuleCode::kDiscipline, vyuha::oms::OrderType::kLimit);
BENCHMARK_CAPTURE(BM_BracketRule, discipline_market, RuleCode::kDiscipline, vyuha::oms::OrderType::kMarket);
BENCHMARK_CAPTURE(BM_RiskRuleStop, order_shape_stop_limit, RuleCode::kOrderShape, vyuha::oms::OrderType::kSl);

// All 22 real rules, approving every order.
void BM_RiskGateRealRulesPercentiles(benchmark::State& state, bool full_duplicate_table, bool bracket) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  const std::span<const Rule> rules = vyuha::risk::all_rules();
  const auto gate = vyuha::risk::RiskGate::create(rules, desk.clock).value();
  vyuha::oms::OrderDetails order = desk.order();
  if (bracket) {  // M2.5c2: the bracket checks in rules 9 and 22, with the ratio on (1.5)
    desk.ctx->limits.counts.at(static_cast<std::size_t>(vyuha::risk::LimitKey::kMinRewardRisk)) = 0;
    static_cast<void>(desk.ctx->limits.add(vyuha::risk::LimitKey::kMinRewardRisk, {.value = 15'000}));
    order.bracket = vyuha::oms::Bracket{.stop_trigger = vyuha::Price::from_units(980'000),
                                        .target_price = vyuha::Price::from_units(1'040'000)};
  }
  std::vector<std::int64_t> samples;
  samples.reserve(static_cast<std::size_t>(state.max_iterations));
  for (auto _ : state) {
    if (full_duplicate_table) {
      desk.fill_duplicate_table();
    } else {
      desk.ctx->dup.count = 0;
    }
    desk.ctx->accounts.find(desk.account)->ops = {};  // the budget is not what is being timed
    const auto start = std::chrono::steady_clock::now();
    auto decision = gate.evaluate(*desk.ctx, order);
    benchmark::DoNotOptimize(decision);
    const auto end = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    if (decision.rejection.has_value()) {
      state.SkipWithError("the bench order was rejected, so this isn't timing the whole chain");
      break;
    }
  }
  if (!samples.empty() && !state.skipped()) {
    record_percentiles(state, samples);
  }
}
BENCHMARK_CAPTURE(BM_RiskGateRealRulesPercentiles, empty_duplicate_table, false, false)->Iterations(200'000);
BENCHMARK_CAPTURE(BM_RiskGateRealRulesPercentiles, bracketed, false, true)->Iterations(200'000);
// The worst the chain can do: R-DUP scans a nearly full table, then evicts from it and adds to it.
BENCHMARK_CAPTURE(BM_RiskGateRealRulesPercentiles, full_duplicate_table, true, false)->Iterations(20'000);

// A modify (M2.5c1, D-59) through all 22 real rules: the worst case, a qty increase together with a price
// change on an order that adds to the position, so rules 14-22 run on the whole post-modify order. Compare
// with the order benchmark above: evaluate_modify shares its chain.
void BM_RiskGateModifyRealRulesPercentiles(benchmark::State& state) {
  BenchDesk desk;
  vyuha::risk::ScopeBook book(desk.instruments);
  prepare_scope_book(desk, book);
  LateData late;
  late.attach(desk);
  const std::span<const Rule> rules = vyuha::risk::all_rules();
  const auto gate = vyuha::risk::RiskGate::create(rules, desk.clock).value();
  vyuha::oms::Order order{.details = desk.order()};
  order.status = vyuha::oms::OrderStatus::kOpen;
  static_cast<void>(book.add_working({.account = desk.account, .trader = desk.user},
                                     order.details.instrument_id, order.details.side, order.details.qty));
  const vyuha::risk::ModifyRequest request{.qty = 12, .price = vyuha::Price::from_units(1'000'500)};
  std::vector<std::int64_t> samples;
  samples.reserve(static_cast<std::size_t>(state.max_iterations));
  for (auto _ : state) {
    desk.ctx->dup.count = 0;
    desk.ctx->accounts.find(desk.account)->ops = {};  // the budget is not what is being timed
    const auto start = std::chrono::steady_clock::now();
    auto decision = gate.evaluate_modify(*desk.ctx, order, request);
    benchmark::DoNotOptimize(decision);
    const auto end = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    if (decision.rejection.has_value()) {
      state.SkipWithError("the bench modify was rejected, so this isn't timing the whole chain");
      break;
    }
  }
  if (!samples.empty() && !state.skipped()) {
    record_percentiles(state, samples);
  }
}
BENCHMARK(BM_RiskGateModifyRealRulesPercentiles)->Iterations(200'000);

}  // namespace
