#include "vyuha/risk/rules.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>

#include "rule_support.h"
#include "vyuha/oms/freeze_slicer.h"
#include "vyuha/risk/scope_book.h"
#include "vyuha/risk/wide.h"

namespace vyuha::risk {

namespace {

using oms::OrderDetails;
using oms::OrderType;

using detail::bracket_entry;
using detail::bracket_market;
using detail::data_missing;
using detail::fresh_ltp;
using detail::reject;
using detail::warn;

// A hard limit that's breached rejects and a soft one warns. `over` says whether a limit value is breached.
template <class Over>
Outcome judge(const ResolvedLimit& limit, std::int64_t current, Over over) noexcept {
  if (!limit.any()) {
    return reject();  // no limit loaded for this: it can't be checked
  }
  if (limit.hard.has_value() && over(*limit.hard)) {
    return reject(*limit.hard, current);
  }
  if (limit.soft.has_value() && over(*limit.soft)) {
    return warn(*limit.soft, current);
  }
  return {.limit = limit.hard.has_value() ? *limit.hard : limit.soft.value_or(0), .current = current};
}

// HHMM at limit scale, as minutes since midnight. nullopt if it isn't a real time.
constexpr std::optional<std::int32_t> hhmm_minutes(std::int64_t scaled) noexcept {
  if (scaled < 0 || scaled % kLimitScale != 0) {
    return std::nullopt;
  }
  const std::int64_t hhmm = scaled / kLimitScale;
  const std::int64_t hours = hhmm / 100;
  const std::int64_t minutes = hhmm % 100;
  if (hours > 23 || minutes > 59) {
    return std::nullopt;
  }
  return static_cast<std::int32_t>((hours * 60) + minutes);
}

constexpr std::int32_t ist_minute(Nanos now) noexcept {
  return static_cast<std::int32_t>((now - md::ist_day_start(now)) / kNanosPerMinute);
}

// R-MKT-HOURS's check of one HHMM limit. `outside` says whether the minute breaks a limit at that minute.
template <class Outside>
Outcome judge_minute(const ResolvedLimit& limit, std::int32_t minute, Outside outside) noexcept {
  if (!limit.any()) {
    return reject();
  }
  const auto breaks = [&](std::int64_t scaled) noexcept {
    const std::optional<std::int32_t> at = hhmm_minutes(scaled);
    return !at.has_value() || outside(*at);
  };
  if (limit.hard.has_value() && breaks(*limit.hard)) {
    return reject(*limit.hard / kLimitScale, minute);
  }
  if (limit.soft.has_value() && breaks(*limit.soft)) {
    return warn(*limit.soft / kLimitScale, minute);
  }
  return {};
}

// ---- rules 1 to 9: who, when and what ----

Outcome kill(const GateContext& ctx, const OrderDetails& o, const GateFacts& /*f*/) noexcept {
  return ctx.kill.blocks(o) && !o.source.kill_generated() ? reject() : Outcome{};
}

Outcome live_disabled(const GateContext& ctx, const OrderDetails& o, const GateFacts& /*f*/) noexcept {
  if (o.is_paper.paper()) {
    return {};
  }
  if (!ctx.live_trading_enabled) {
    return reject();
  }
  if (o.strategy_id.has_value()) {
    return ctx.live_strategies.contains(*o.strategy_id) ? Outcome{} : reject();
  }
  return o.source == oms::Source::kStrategy ? reject()
                                            : Outcome{};  // a strategy order that names no strategy
}

Outcome entitle(const GateContext& ctx, const OrderDetails& o, const GateFacts& /*f*/) noexcept {
  const Entitlement* e = ctx.entitlements.find(o.user_id, o.account_id);
  if (e == nullptr || !e->can_trade || (o.is_paper.live() && !e->can_live)) {
    return reject();
  }
  return {};
}

Outcome session(const GateContext& /*ctx*/, const OrderDetails& o, const GateFacts& f) noexcept {
  if (o.is_paper.paper()) {
    return {};
  }
  return f.account != nullptr && f.account->session_connected && f.now < f.account->token_expires_at
             ? Outcome{}
             : reject();
}

Outcome mkt_hours(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  if (!f.opening || f.instrument == nullptr) {
    return {};  // an unknown instrument is R-INSTR-EXPIRED's to refuse
  }
  const SessionToday day = ctx.calendar.session(f.instrument->exchange, f.now);
  const std::int32_t minute = ist_minute(f.now);
  if (!day.known || !day.open) {
    return reject(0, minute);
  }
  if (minute < day.open_minute) {
    return reject(day.open_minute, minute);
  }
  if (minute >= day.close_minute) {
    return reject(day.close_minute, minute);
  }
  // A soft limit only warns, so it must not hide a hard check after it. The first warning is the one
  // reported.
  Outcome warned{};
  const auto note = [&warned](const Outcome& c) noexcept {
    if (c.verdict == Verdict::kWarn && warned.verdict == Verdict::kPass) {
      warned = c;
    }
  };
  // The desk window is about the regular session: a special session is open only for its own hours.
  if (!day.special) {
    const Outcome start =
        judge_minute(ctx.limits.resolve(LimitKey::kTradingWindowStart, o, Tightest::kLargest), minute,
                     [minute](std::int32_t at) noexcept { return minute < at; });
    if (start.verdict == Verdict::kReject) {
      return start;
    }
    note(start);
    const Outcome end = judge_minute(ctx.limits.resolve(LimitKey::kTradingWindowEnd, o, Tightest::kSmallest),
                                     minute, [minute](std::int32_t at) noexcept { return minute >= at; });
    if (end.verdict == Verdict::kReject) {
      return end;
    }
    note(end);
  }
  if (o.product == oms::Product::kMis) {
    const Outcome mis = judge_minute(ctx.limits.resolve(LimitKey::kAllowMisAfter, o, Tightest::kSmallest),
                                     minute, [minute](std::int32_t at) noexcept { return minute >= at; });
    if (mis.verdict == Verdict::kReject) {
      return mis;
    }
    note(mis);
  }
  return warned;
}

Outcome instr_ban(const GateContext& /*ctx*/, const OrderDetails& /*o*/, const GateFacts& f) noexcept {
  return f.opening && f.instrument != nullptr && f.instrument->fo_ban ? reject() : Outcome{};
}

Outcome instr_restricted(const GateContext& /*ctx*/, const OrderDetails& /*o*/, const GateFacts& f) noexcept {
  return f.instrument != nullptr && f.instrument->restricted ? reject() : Outcome{};
}

Outcome instr_expired(const GateContext& /*ctx*/, const OrderDetails& /*o*/, const GateFacts& f) noexcept {
  const InstrumentRef* i = f.instrument;
  if (i == nullptr || i->lot_size <= 0 || i->tick_size <= Price{}) {
    return reject();  // an unknown contract, or a master row that can't be checked against
  }
  return i->expires_at != 0 && f.now >= i->expires_at ? reject() : Outcome{};
}

constexpr bool on_grid(Price p, Price tick) noexcept { return p > Price{} && p.units() % tick.units() == 0; }

// A stop-limit's limit must be at or beyond its trigger, in the direction it trades.
[[nodiscard]] bool limit_short_of_trigger(const OrderDetails& o) noexcept {
  return o.price.has_value() && o.trigger_price.has_value() &&
         (o.side == oms::Side::kBuy ? *o.price < *o.trigger_price : *o.price > *o.trigger_price);
}

// An F&O order's size against the freeze quantity, for every order: paper and live, opening and reducing.
// Equities are never refused here. With none known, only one lot goes (D-51). Otherwise nothing above the
// largest child the slicer would cut, but never less than one lot, so bad master data still lets a trader
// exit (D-54). A parent about to be sliced is exempt from both when it only reduces, because it then goes as
// one-lot children (D-55), and otherwise only when a whole lot fits below the freeze value: with none (no
// value, or bad data) an opening parent is refused.
Outcome freeze_size(const InstrumentRef& i, std::int32_t qty, bool sliced_parent, bool opening) noexcept {
  if (i.segment == Segment::kEq) {
    return {};
  }
  const bool unknown = i.freeze_qty <= 0;
  const bool usable = oms::FreezeSlicer::largest_child(i.freeze_qty, i.lot_size) != 0;
  const std::int32_t most =
      unknown ? i.lot_size : std::max(oms::FreezeSlicer::largest_child(i.freeze_qty, i.lot_size), i.lot_size);
  if (qty <= most || (sliced_parent && (usable || !opening))) {
    return {};
  }
  Outcome out = reject(most, qty);
  out.reason = unknown ? RuleReason::kFreezeUnknown : RuleReason::kFreezeExceeded;
  return out;
}

Outcome percent_of_ltp(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i, Price value,
                       Price ltp) noexcept;

constexpr Outcome with_reason(Outcome out, RuleReason reason) noexcept {
  out.reason = reason;
  return out;
}

// D-58 (5): the bracket's prices, checked with the entry. Both on the tick grid; a stop-limit's limit at or
// beyond its trigger in the direction the stop trades; a buy's stop below and target above the entry (a
// sell's the other way); the stop's trigger inside the circuit band and the fat-finger percent of a fresh
// LTP, as a stop order's is (R-TRIGGER-BAND). A target outside the circuit band can never fill: a warning,
// since the stop still protects.
Outcome bracket_band(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i,
                     const GateFacts& f) noexcept;
Outcome bracket_fill_side(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept;

Outcome bracket_shape(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i,
                      const GateFacts& f) noexcept {
  // A pure quantity cut keeps the bracket's prices, which were judged when the entry was placed: the market
  // may since have moved through the stop or gone stale, and neither should block cutting the entry
  // (D-60 (9)). The tick check is skipped too, since a tick-size change in the master would refuse an
  // unchanged stop. The sliced check in bracket_allowed still runs: it reads only the quantity.
  if (f.pure_cut) {
    return {};
  }
  const oms::Bracket& b = *o.bracket;  // NOLINT(bugprone-unchecked-optional-access): the caller checked
  const bool buy = o.side == oms::Side::kBuy;
  for (const std::optional<Price> p : {std::optional{b.stop_trigger}, b.stop_price, b.target_price}) {
    if (p.has_value() && !on_grid(*p, i.tick_size)) {
      return with_reason(reject(i.tick_size.units(), p->units()), RuleReason::kBracketTick);
    }
  }
  // The stop trades the other way from the entry: a buy's stop sells, so its limit is at or below its
  // trigger.
  if (b.stop_price.has_value() && (buy ? *b.stop_price > b.stop_trigger : *b.stop_price < b.stop_trigger)) {
    return with_reason(reject(b.stop_trigger.units(), b.stop_price->units()), RuleReason::kBracketSide);
  }
  const std::optional<Price> entry = bracket_entry(ctx, o, f.monotonic);
  if (!entry.has_value()) {
    return data_missing(DataSource::kMark);
  }
  if (buy ? b.stop_trigger >= *entry : b.stop_trigger <= *entry) {
    return with_reason(reject(entry->units(), b.stop_trigger.units()), RuleReason::kBracketSide);
  }
  if (b.target_price.has_value() && (buy ? *b.target_price <= *entry : *b.target_price >= *entry)) {
    return with_reason(reject(entry->units(), b.target_price->units()), RuleReason::kBracketSide);
  }
  if (const Outcome fill = bracket_fill_side(ctx, o, f); fill.verdict != Verdict::kPass) {
    return fill;
  }
  return bracket_band(ctx, o, i, f);
}

// D-60 (6), (10): the stop beyond every price the entry can fill at, not just its price. An SL entry fills
// from its trigger to its limit, an SL-M one from its trigger (its entry price, checked by the caller), and
// neither before its trigger, so the market doesn't bound their fills. A LIMIT or MARKET entry fills at the
// market, which may be well inside its limit, so the stop must clear the most conservative market price
// there is (D-60 (11), bracket_market). With no fresh price the stop can't be judged, nor can the band
// after it: refused bracket-band, as bracket_band refuses a missing LTP.
Outcome bracket_fill_side(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  const Price stop =
      o.bracket->stop_trigger;  // NOLINT(bugprone-unchecked-optional-access): the caller checked
  const bool buy = o.side == oms::Side::kBuy;
  if (o.order_type == OrderType::kSl && o.trigger_price.has_value() &&
      (buy ? stop >= *o.trigger_price : stop <= *o.trigger_price)) {
    return with_reason(reject(o.trigger_price->units(), stop.units()), RuleReason::kBracketSide);
  }
  if (o.order_type == OrderType::kSl || o.order_type == OrderType::kSlM) {
    return {};
  }
  const std::optional<Price> market = bracket_market(ctx, o, f.monotonic);
  if (!market.has_value()) {
    return with_reason(reject(), RuleReason::kBracketBand);
  }
  if (buy ? stop >= *market : stop <= *market) {
    return with_reason(reject(market->units(), stop.units()), RuleReason::kBracketSide);
  }
  return {};
}

// The stop's trigger inside a known circuit band and the fat-finger percent of a fresh LTP; a warning for a
// target outside the band.
Outcome bracket_band(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i,
                     const GateFacts& f) noexcept {
  const oms::Bracket& b = *o.bracket;  // NOLINT(bugprone-unchecked-optional-access): the caller checked
  const std::optional<Price> ltp = fresh_ltp(ctx, o.instrument_id, f.monotonic);
  if (!ltp.has_value()) {
    return with_reason(reject(), RuleReason::kBracketBand);  // no LTP or a stale one (D-22)
  }
  const bool has_band = i.lower_circuit.has_value() && i.upper_circuit.has_value();
  if (has_band && (b.stop_trigger < *i.lower_circuit || b.stop_trigger > *i.upper_circuit)) {
    const Price edge = b.stop_trigger < *i.lower_circuit ? *i.lower_circuit : *i.upper_circuit;
    return with_reason(reject(edge.units(), b.stop_trigger.units()), RuleReason::kBracketBand);
  }
  const Outcome band = percent_of_ltp(ctx, o, i, b.stop_trigger, *ltp);
  if (band.verdict != Verdict::kPass) {
    return with_reason(band, RuleReason::kBracketBand);  // a soft limit's warning is kept as one
  }
  if (has_band && b.target_price.has_value() &&
      (*b.target_price < *i.lower_circuit || *b.target_price > *i.upper_circuit)) {
    const Price edge = *b.target_price < *i.lower_circuit ? *i.lower_circuit : *i.upper_circuit;
    return with_reason(warn(edge.units(), b.target_price->units()), RuleReason::kBracketTargetBand);
  }
  return {};
}

// Whether the order may carry its bracket at all, before the bracket's prices are looked at. Passes an order
// without one.
Outcome bracket_allowed(const OrderDetails& o, const InstrumentRef& i, const GateFacts& f) noexcept {
  if (!o.bracket.has_value()) {
    return {};
  }
  // A bracket on an order that is itself a bracket's leg: a leg has no legs of its own. First of the bracket
  // checks, so it is the reason given. A pure cut of an order that somehow has both only reduces risk, so
  // this never blocks it.
  if (o.parent_id.has_value() && !f.pure_cut) {
    return with_reason(reject(), RuleReason::kBracketOnLeg);
  }
  // D-60 (7): brackets only on opening orders; a close's legs would trade the other way and open a
  // position. Before the bracket checks that follow, so it is the reason given. A modify's direction is the
  // change's (D-59), so a cut reads as reducing; the entry was opening when the gate let its bracket through.
  // A flip (long 10, sell 15) is opening as a whole order (D-38), so its bracket is accepted here (D-60
  // (12)). Its legs must not cover the 10 that only close: phase 2's bracket manager sizes the legs on the
  // opening part of the fills only (D-60 (13), GateDecision::flip_close_qty), which also covers a modified
  // entry that has since become reducing.
  if (!f.opening && !f.modify) {
    return with_reason(reject(), RuleReason::kBracketReducing);
  }
  // D-58 (4): a bracket on an order the slicer would split, or on a slice. The slicer's own test, so the two
  // can't disagree; the leg quantities of a sliced entry are M3 backlog. A bracketed order opens, so it is
  // never cut as a close.
  const std::int32_t cut = oms::FreezeSlicer::cut_size(i.segment != Segment::kEq, o.qty, i.lot_size,
                                                       i.freeze_qty, /*reduces=*/false);
  if (cut != 0 || o.slice.sliced() || o.slice_parent.has_value()) {
    return with_reason(reject(cut, o.qty), RuleReason::kBracketSliced);
  }
  return {};
}

Outcome order_shape(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  const InstrumentRef* i = f.instrument;
  if (i == nullptr || i->lot_size <= 0 || i->tick_size <= Price{}) {
    return reject();
  }
  if (o.qty <= 0 || o.qty % i->lot_size != 0) {
    return reject(i->lot_size, o.qty);
  }
  if (const Outcome may = bracket_allowed(o, *i, f); may.verdict != Verdict::kPass) {
    return may;
  }
  if (const Outcome frozen = freeze_size(*i, o.qty, f.sliced_parent, f.opening);
      frozen.verdict != Verdict::kPass) {
    return frozen;
  }
  const bool wants_price = o.order_type == OrderType::kLimit || o.order_type == OrderType::kSl;
  const bool wants_trigger = o.order_type == OrderType::kSl || o.order_type == OrderType::kSlM;
  if (o.price.has_value() != wants_price || o.trigger_price.has_value() != wants_trigger) {
    return reject();
  }
  if (o.price.has_value() && !on_grid(*o.price, i->tick_size)) {
    return reject(i->tick_size.units(), o.price->units());
  }
  if (o.trigger_price.has_value() && !on_grid(*o.trigger_price, i->tick_size)) {
    return reject(i->tick_size.units(), o.trigger_price->units());
  }
  if (limit_short_of_trigger(o)) {
    return reject(o.trigger_price->units(), o.price->units());  // NOLINT(bugprone-unchecked-optional-access)
  }
  Outcome base{};
  if (o.order_type == OrderType::kMarket) {
    base = judge(ctx.limits.resolve(LimitKey::kAllowMarketOrders, o, Tightest::kSmallest), 1,
                 [](std::int64_t allowed) noexcept { return allowed <= 0; });
    if (base.verdict == Verdict::kReject) {
      return base;
    }
  }
  if (!o.bracket.has_value()) {
    return base;
  }
  const Outcome legs = bracket_shape(ctx, o, *i, f);
  // One outcome per rule: a refusal wins, then the bracket's warning (the target can't fill), then the
  // market-order one.
  return legs.verdict != Verdict::kPass ? legs : base;
}

// ---- rules 10 and 11: price and size ----

// Within the fat-finger percent of the LTP: |value - ltp| * 100 * scale compared with ltp * pct.
Outcome percent_of_ltp(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i, Price value,
                       Price ltp) noexcept {
  const LimitKey key = i.segment == Segment::kOpt ? LimitKey::kFatFingerPctOpt : LimitKey::kFatFingerPct;
  const Wide deviation = Wide{std::llabs(value.units() - ltp.units())} * 100 * kLimitScale;
  const Wide base = ltp.units();
  return judge(ctx.limits.resolve(key, o, Tightest::kSmallest), saturate(deviation / base),
               [deviation, base](std::int64_t pct) noexcept { return deviation > base * pct; });
}

// A stop with its trigger on the wrong side of the market fires at once, as a market order.
Outcome stop_trigger(const GateContext& ctx, const OrderDetails& o, const InstrumentRef& i,
                     Price ltp) noexcept {
  if (!o.trigger_price.has_value()) {
    return reject();
  }
  const Price trigger = *o.trigger_price;
  if (o.side == oms::Side::kBuy ? trigger <= ltp : trigger >= ltp) {
    Outcome wrong_side = reject(ltp.units(), trigger.units());
    wrong_side.reason = RuleReason::kTriggerSide;
    return wrong_side;
  }
  if (i.lower_circuit.has_value() && i.upper_circuit.has_value() &&
      (trigger < *i.lower_circuit || trigger > *i.upper_circuit)) {
    Outcome outside =
        reject((trigger < *i.lower_circuit ? *i.lower_circuit : *i.upper_circuit).units(), trigger.units());
    outside.reason = RuleReason::kTriggerBand;
    return outside;
  }
  return percent_of_ltp(ctx, o, i, trigger, ltp);
}

Outcome fat_finger(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  // A pure quantity cut changes no price and can only reduce the order's own size, and cancelling the order
  // outright is already ungated. So neither a feed outage nor a market or circuit band that has moved since
  // the order was placed may block it, a live order's included (D-61).
  if (f.pure_cut) {
    return {};
  }
  const InstrumentRef* known = f.instrument;
  const bool has_band =
      known != nullptr && known->lower_circuit.has_value() && known->upper_circuit.has_value();
  if (o.is_paper.live() && !has_band) {
    return reject();  // no live order of any type without a known band (D-22)
  }
  const bool is_stop = o.order_type == OrderType::kSl || o.order_type == OrderType::kSlM;
  if (!o.price.has_value() && !is_stop) {
    return {};
  }
  if (known == nullptr) {
    return reject();
  }
  const std::optional<Price> ltp = fresh_ltp(ctx, o.instrument_id, f.monotonic);
  if (!ltp.has_value()) {
    return reject();  // no LTP or a stale one (D-22)
  }
  const InstrumentRef& i = *known;
  const Outcome trigger = is_stop ? stop_trigger(ctx, o, i, *ltp) : Outcome{};
  if (trigger.verdict == Verdict::kReject || !o.price.has_value()) {
    return trigger;
  }
  if (has_band) {
    if (*o.price < *i.lower_circuit) {
      return reject(i.lower_circuit->units(), o.price->units());
    }
    if (*o.price > *i.upper_circuit) {
      return reject(i.upper_circuit->units(), o.price->units());
    }
  }
  const Outcome price = percent_of_ltp(ctx, o, i, *o.price, *ltp);
  // A hard refusal wins over any warning; a stop whose price passes still reports its trigger's warning.
  return price.verdict == Verdict::kPass && trigger.verdict == Verdict::kWarn ? trigger : price;
}

Outcome order_value(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  if (f.instrument == nullptr || f.instrument->lot_size <= 0) {
    return reject();
  }
  // A limit or stop-limit is valued at its price, a MARKET order at the LTP. A stop-market can fill at the
  // market, so it takes the higher of its trigger and the LTP: a low trigger can't understate it.
  std::optional<Price> at = o.price;
  const bool at_market = o.order_type == OrderType::kMarket || o.order_type == OrderType::kSlM;
  if (at_market) {
    at = fresh_ltp(ctx, o.instrument_id, f.monotonic);
    if (o.order_type == OrderType::kSlM && at.has_value() && o.trigger_price.has_value()) {
      at = std::max(*at, *o.trigger_price);
    }
  }
  if (!at.has_value()) {
    // No fresh LTP to value a MARKET or SL-M order at. A pure quantity cut can only reduce the order's own
    // size, so a feed outage must not leave cancelling as the only way to shrink it (D-62).
    return f.pure_cut && at_market ? Outcome{} : reject();
  }
  const Wide notional = Wide{o.qty} * at->units();
  const Outcome by_value =
      judge(ctx.limits.resolve(LimitKey::kMaxOrderValue, o, Tightest::kSmallest), saturate(notional),
            [notional](std::int64_t v) noexcept { return notional > v; });
  if (by_value.verdict == Verdict::kReject) {
    return by_value;
  }
  const Wide scaled_qty = Wide{o.qty} * kLimitScale;
  const Wide lot = f.instrument->lot_size;
  const Outcome by_lots = judge(ctx.limits.resolve(LimitKey::kMaxOrderQtyLots, o, Tightest::kSmallest),
                                saturate(scaled_qty / lot),
                                [scaled_qty, lot](std::int64_t v) noexcept { return scaled_qty > lot * v; });
  return by_lots.verdict != Verdict::kPass ? by_lots : by_value;
}

// ---- rules 12 and 13: stateful, so two-phase ----

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index): bounded by count and the venue is 0 or 1

constexpr Nanos kMaxDupWindow = Nanos{86'400} * kNanosPerSecond;

constexpr Nanos window_ns(std::optional<std::int64_t> scaled) noexcept {
  if (!scaled.has_value() || *scaled <= 0) {
    return 0;
  }
  const std::int64_t ms = *scaled / kLimitScale;
  return ms >= kMaxDupWindow / 1'000'000 ? kMaxDupWindow : ms * 1'000'000;
}

constexpr bool same_order(const DupEntry& e, const OrderDetails& o) noexcept {
  return e.instrument_id == o.instrument_id && e.qty == o.qty && e.side == o.side && e.price == o.price &&
         e.trigger == o.trigger_price && e.account == o.account_id;
}

Outcome dup_check(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  const ResolvedLimit window = ctx.limits.resolve(LimitKey::kDupWindowMs, o, Tightest::kLargest);
  if (!window.any()) {
    return reject();
  }
  const Nanos hard = window_ns(window.hard);
  const Nanos soft = window_ns(window.soft);
  bool warned = false;
  std::size_t live = 0;
  for (const DupEntry& e : std::span(ctx.dup.entries).first(ctx.dup.count)) {
    const Nanos age = f.monotonic - e.ts;
    if (age >= e.keep) {
      continue;  // gone as far as this order is concerned
    }
    ++live;
    if (!same_order(e, o) || (o.slice.sliced() && e.slice == o.slice)) {
      continue;  // not the same order, or slices of one intent (D-24)
    }
    if (age < hard) {  // a clock that stepped back makes age negative: still a duplicate
      return reject(hard / 1'000'000, age / 1'000'000);
    }
    warned = warned || age < soft;
  }
  if (live == DupTable::kCapacity) {
    Outcome full = reject(static_cast<std::int64_t>(DupTable::kCapacity), static_cast<std::int64_t>(live));
    full.alert = true;  // duplicates can't be checked while this lasts (D-24)
    return full;
  }
  return warned ? warn(soft / 1'000'000, 0) : Outcome{};
}

void dup_commit(GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  const ResolvedLimit window = ctx.limits.resolve(LimitKey::kDupWindowMs, o, Tightest::kLargest);
  const Nanos keep = std::max(window_ns(window.hard), window_ns(window.soft));
  DupTable& t = ctx.dup;
  std::size_t kept = 0;
  for (std::size_t i = 0; i < t.count; ++i) {
    if (f.monotonic - t.entries[i].ts < t.entries[i].keep) {
      t.entries[kept++] = t.entries[i];
    }
  }
  t.count = kept;
  if (keep > 0 && t.count < DupTable::kCapacity) {  // check() left room: nothing else writes between the two
    t.entries[t.count++] = DupEntry{.account = o.account_id,
                                    .instrument_id = o.instrument_id,
                                    .side = o.side,
                                    .qty = o.qty,
                                    .price = o.price,
                                    .trigger = o.trigger_price,
                                    .slice = o.slice,
                                    .ts = f.monotonic,
                                    .keep = keep};
  }
}

// A warning cap, as a count of orders per second, within the range a window can check.
constexpr std::uint8_t soft_cap(std::int64_t scaled) noexcept {
  const std::int64_t cap = scaled / kLimitScale;
  return cap <= 0 ? std::uint8_t{0} : static_cast<std::uint8_t>(std::min<std::int64_t>(cap, oms::kMaxOpsCap));
}

Outcome ops_check(const GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  if (f.account == nullptr || f.instrument == nullptr) {
    return reject();
  }
  const std::uint8_t cap = effective_ops_cap(ctx, o.account_id);
  const oms::OpsWindow& window = f.account->ops[ops_venue(f.instrument->exchange)];
  if (!window.has_token(f.monotonic, cap)) {
    return reject(cap, cap);  // refused at once: the core thread can't wait (D-21)
  }
  const ResolvedLimit limit =
      ctx.limits.resolve_account(LimitKey::kOpsCap, o.account_id, Tightest::kSmallest);
  if (limit.soft.has_value() && !window.has_token(f.monotonic, soft_cap(*limit.soft))) {
    return warn(*limit.soft / kLimitScale, 0);
  }
  return {};
}

void ops_commit(GateContext& ctx, const OrderDetails& o, const GateFacts& f) noexcept {
  AccountState* account = ctx.accounts.find(o.account_id);
  if (account != nullptr && f.instrument != nullptr) {  // check() required both
    account->ops[ops_venue(f.instrument->exchange)].take(f.monotonic);
  }
}

// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

constexpr std::array<Rule, 13> kPreTradeRules{{
    {.code = RuleCode::kKill, .eval = &kill},
    {.code = RuleCode::kLiveDisabled, .eval = &live_disabled},
    {.code = RuleCode::kEntitle, .eval = &entitle},
    {.code = RuleCode::kSession, .eval = &session},
    {.code = RuleCode::kMktHours, .eval = &mkt_hours},
    {.code = RuleCode::kInstrBan, .eval = &instr_ban},
    {.code = RuleCode::kInstrRestricted, .eval = &instr_restricted},
    {.code = RuleCode::kInstrExpired, .eval = &instr_expired},
    {.code = RuleCode::kOrderShape, .eval = &order_shape},
    {.code = RuleCode::kFatFinger, .eval = &fat_finger},
    {.code = RuleCode::kOrderValue, .eval = &order_value},
    {.code = RuleCode::kDup, .eval = &dup_check, .on_approved = &dup_commit},
    {.code = RuleCode::kOps, .eval = &ops_check, .on_approved = &ops_commit},
}};

}  // namespace

std::span<const Rule> pre_trade_rules() noexcept { return kPreTradeRules; }

bool live_trading_allowed(std::string_view enabled, std::string_view env) noexcept {
  return enabled == "true" && (env == "prod" || env == "staging");
}

std::uint8_t effective_ops_cap(const GateContext& ctx, const oms::Uuid& account) noexcept {
  const AccountState* row = ctx.accounts.find(account);
  if (row == nullptr) {
    return 0;
  }
  std::int64_t cap = std::min<std::int64_t>(row->ops_cap, oms::kMaxOpsCap);
  const ResolvedLimit limit = ctx.limits.resolve_account(LimitKey::kOpsCap, account, Tightest::kSmallest);
  if (limit.hard.has_value()) {
    cap = std::min(cap, *limit.hard / kLimitScale);
  }
  return cap <= 0 ? std::uint8_t{0} : static_cast<std::uint8_t>(cap);
}

std::uint8_t GateSendLimits::ops_venue(std::int64_t instrument_id) const noexcept {
  const InstrumentRef* i = ctx_->instruments != nullptr ? ctx_->instruments->find(instrument_id) : nullptr;
  return i != nullptr ? risk::ops_venue(i->exchange) : oms::kOpsVenueUnknown;
}

namespace detail {

namespace {

// The tick if there is one and it arrived within kLtpMaxAge, after the last pause. The book is the core
// thread's, as the gate is, so a tick can't be newer than the gate's reading: one that looks it, or has no
// stamp, is refused. Its LTP and its quote are as fresh as each other.
const md::Tick* fresh_tick(const GateContext& ctx, std::int64_t instrument_id, Nanos monotonic) noexcept {
  if (ctx.book == nullptr || instrument_id <= 0) {
    return nullptr;
  }
  const md::Tick* tick = ctx.book->find(static_cast<md::InstrumentId>(instrument_id));
  if (tick == nullptr || tick->recv_mono <= 0 || !ctx.fresh(tick->recv_mono)) {
    return nullptr;
  }
  const Nanos age =
      monotonic - tick->recv_mono;  // the engine's own receive stamp, never exchange time (D-26)
  return age <= kLtpMaxAge && age >= 0 ? tick : nullptr;
}

}  // namespace

std::optional<Price> fresh_ltp(const GateContext& ctx, std::int64_t instrument_id, Nanos monotonic) noexcept {
  const md::Tick* tick = fresh_tick(ctx, instrument_id, monotonic);
  return tick != nullptr && tick->ltp > Price{} ? std::optional{tick->ltp} : std::nullopt;
}

std::optional<Price> bracket_market(const GateContext& ctx, const OrderDetails& o, Nanos monotonic) noexcept {
  const md::Tick* tick = fresh_tick(ctx, o.instrument_id, monotonic);
  if (tick == nullptr) {
    return std::nullopt;
  }
  // D-60 (11): for a buy the lowest of the bid, the LTP and, with no bid, the ask; for a sell the highest of
  // the ask, the LTP and, with no ask, the bid. A price of 0 or less is absent.
  const bool buy = o.side == oms::Side::kBuy;
  const Price near = buy ? tick->bid : tick->ask;
  const Price far = buy ? tick->ask : tick->bid;
  std::optional<Price> out;
  for (const Price p : {near, tick->ltp, near > Price{} ? Price{} : far}) {
    if (p > Price{} && (!out.has_value() || (buy ? p < *out : p > *out))) {
      out = p;
    }
  }
  return out;
}

std::optional<Price> bracket_entry(const GateContext& ctx, const OrderDetails& o, Nanos monotonic) noexcept {
  switch (o.order_type) {
    case OrderType::kLimit:
    case OrderType::kSl:
      return o.price;
    case OrderType::kSlM:
      return o.trigger_price;
    case OrderType::kMarket:
      break;
  }
  if (const md::Tick* tick = fresh_tick(ctx, o.instrument_id, monotonic); tick != nullptr) {
    const Price opposite = o.side == oms::Side::kBuy ? tick->ask : tick->bid;
    if (opposite > Price{}) {
      return opposite;
    }
  }
  if (ctx.scopes == nullptr) {
    return std::nullopt;
  }
  return ctx.scopes->usable_mark(o.instrument_id, {.monotonic = monotonic,
                                                   .stale_before = ctx.stale_before,
                                                   .near_age = kMarkMaxAge,
                                                   .other_age = kMarkMaxAge});
}

}  // namespace detail

}  // namespace vyuha::risk
