#include "vyuha/risk/risk_gate.h"
#include "vyuha/risk/scope_book.h"
#include "vyuha/risk/wide.h"

#include <array>
#include <utility>

namespace vyuha::risk {

namespace {

constexpr std::array<std::string_view, kRuleCount> kCodeText{
    "R-KILL",        "R-LIVE-DISABLED", "R-ENTITLE",          "R-SESSION",
    "R-MKT-HOURS",   "R-INSTR-BAN",     "R-INSTR-RESTRICTED", "R-INSTR-EXPIRED",
    "R-ORDER-SHAPE", "R-FAT-FINGER",    "R-ORDER-VALUE",      "R-DUP",
    "R-OPS",         "R-OPEN-ORDERS",   "R-POSITION",         "R-EXPOSURE",
    "R-GREEKS",      "R-SHORT-OPT",     "R-LOSS-DAILY",       "R-DRAWDOWN",
    "R-MARGIN",      "R-DISCIPLINE",
};

constexpr bool in_chain(RuleCode code) noexcept {
  const auto n = std::to_underlying(code);
  return n >= 1 && n <= kRuleCount;
}

// What a modify must be before the rules look at it: a change, to an order that can still be changed.
bool modifiable(const oms::Order& order, const ModifyRequest& request) noexcept {
  using oms::OrderStatus;
  const oms::OrderDetails& live = order.details;
  const bool working = order.status == OrderStatus::kSent || order.status == OrderStatus::kOpen ||
                       order.status == OrderStatus::kPartiallyFilled;
  const bool changes = (request.qty != 0 && request.qty != live.qty) ||
                       (request.price.has_value() && request.price != live.price) ||
                       (request.trigger.has_value() && request.trigger != live.trigger_price);
  // A qty at or below what has filled would leave nothing to work: that is a cancel. A slice child isn't
  // modified for now. One modify at a time, and not before a restored order has been reconciled.
  const bool qty_ok = request.qty >= 0 && (request.qty == 0 || request.qty > order.filled_qty);
  return working && changes && qty_ok && !order.modify_out && !order.needs_reconcile &&
         !live.slice_parent.has_value() && !live.slice.sliced();
}

constexpr std::string_view code_of(RuleCode code) noexcept {
  return in_chain(code) ? kCodeText.at(std::to_underlying(code) - 1U) : std::string_view("R-UNKNOWN");
}

constexpr std::string_view missing_text(DataSource source) noexcept {
  switch (source) {
    case DataSource::kPositions:
      return "R-DATA-MISSING:positions";
    case DataSource::kPnl:
      return "R-DATA-MISSING:pnl";
    case DataSource::kMargin:
      return "R-DATA-MISSING:margin";
    case DataSource::kGreeks:
      return "R-DATA-MISSING:greeks";
    case DataSource::kDiscipline:
      return "R-DATA-MISSING:discipline";
    case DataSource::kMark:
      return "R-DATA-MISSING:mark";
    case DataSource::kNone:
      return "R-DATA-MISSING";
  }
  return "R-DATA-MISSING";
}

constexpr std::string_view reason_of(const RuleResult& result) noexcept {
  if (result.code == RuleCode::kDup && result.alert) {
    return oms::kDupTableFull;
  }
  switch (result.reason) {
    case RuleReason::kTriggerSide:
      return kTriggerSideReason;
    case RuleReason::kTriggerBand:
      return kTriggerBandReason;
    case RuleReason::kDataMissing:
      return missing_text(result.source);
    case RuleReason::kNoCover:
      return "R-SHORT-OPT:no-cover";
    case RuleReason::kUncover:
      return "R-SHORT-OPT-UNCOVER";
    case RuleReason::kFreezeUnknown:
      return kFreezeUnknownReason;
    case RuleReason::kFreezeExceeded:
      return kFreezeExceededReason;
    case RuleReason::kBracketOnLeg:
      return kBracketOnLegReason;
    case RuleReason::kBracketSliced:
      return kBracketSlicedReason;
    case RuleReason::kBracketReducing:
      return kBracketReducingReason;
    case RuleReason::kBracketSide:
      return kBracketSideReason;
    case RuleReason::kBracketTick:
      return kBracketTickReason;
    case RuleReason::kBracketBand:
      return kBracketBandReason;
    case RuleReason::kBracketTargetBand:
      return kBracketTargetBandReason;
    case RuleReason::kRewardRisk:
      return kRewardRiskReason;
    case RuleReason::kNoBracket:
      return kNoBracketReason;
    case RuleReason::kNoTarget:
      return kNoTargetReason;
    case RuleReason::kRule:
      break;
  }
  return code_of(result.code);
}

// Every code the gate can give fits the event that records it: Oms::apply refuses an event whose code
// doesn't, so that refusal would never be recorded. The loops run over every value of the enums' type, named
// or not, so a new enumerator is checked without a change here. `source` is only read by missing_text.
constexpr bool every_code_fits() noexcept {
  constexpr unsigned kValues = 256;  // of a std::uint8_t
  const auto fits = [](std::string_view text) {
    return !text.empty() && text.size() <= decltype(oms::OrderEventRecord::reason_code)::capacity();
  };
  for (unsigned value = 0; value < kValues; ++value) {
    if (!fits(missing_text(static_cast<DataSource>(value)))) {
      return false;
    }
    for (std::size_t code = 0; code <= kRuleCount + 1; ++code) {  // and one outside the chain on each side
      for (const bool alert : {false, true}) {
        if (!fits(reason_of({.code = static_cast<RuleCode>(code),
                             .alert = alert,
                             .reason = static_cast<RuleReason>(value)}))) {
          return false;
        }
      }
    }
  }
  return true;
}
static_assert(every_code_fits(), "a reason code is longer than OrderEventRecord::reason_code");

}  // namespace

std::string_view code_text(RuleCode code) noexcept { return code_of(code); }

std::string_view reason_text(const RuleResult& result) noexcept { return reason_of(result); }

std::expected<RiskGate, Error> RiskGate::create(std::span<const Rule> rules, const IClock& clock) noexcept {
  std::uint8_t last = 0;
  for (const Rule& rule : rules) {
    if (!in_chain(rule.code) || std::to_underlying(rule.code) <= last) {
      return std::unexpected(Error{ErrorCode::kInvalidArgument, "risk gate: rules out of §3 order"});
    }
    if (rule.eval == nullptr) {
      return std::unexpected(Error{ErrorCode::kInvalidArgument, "risk gate: a rule has no function"});
    }
    last = std::to_underlying(rule.code);
  }
  return RiskGate(rules, clock);
}

// D-29: per account and instrument, an order is opening if abs(net + same-side working + this order) is more
// than abs(net). A flip is opening as a whole order. With no positions loaded nothing is known, so every
// order counts as opening (D-27) and the rules that need positions refuse it.
RiskGate::Direction RiskGate::direction(const GateContext& ctx, const oms::OrderDetails& order) noexcept {
  if (ctx.scopes == nullptr || !ctx.scopes->positions_loaded()) {
    return {};
  }
  const Position* p = ctx.scopes->position(LimitScope::kAccount, order.account_id, order.instrument_id);
  const Wide net = p != nullptr ? Wide{p->net_qty} : Wide{0};
  const bool buy = order.side == oms::Side::kBuy;
  const Wide working = p == nullptr ? Wide{0} : Wide{buy ? p->working_buy : p->working_sell};
  const Wide added = working + Wide{order.qty};
  const Wide projected = net + (buy ? added : -added);
  // Larger, or on the other side of flat: a flip is opening as a whole order, however small the new side.
  const bool flip = (net > 0 && projected < 0) || (net < 0 && projected > 0);
  Direction out{.opening = flip || wide_abs(projected) > wide_abs(net)};
  if (flip) {
    const Wide closes = wide_abs(net) - working;  // what is left to close once the working orders have
    out.flip_close_qty = closes > 0 ? saturate(closes) : 0;
  }
  return out;
}

// D-59. Direction of a modify:
//  - a qty increase is opening if the increase is opening by D-29;
//  - a price or trigger change is opening if the order itself is (D-29);
//  - a qty decrease alone is neither, so it is reducing.
// With no positions loaded nothing is known, so a modify is opening, as an order is (D-27).
//
// What "the order itself" and "the increase" are depends on whether the book's working totals count this
// order. Nothing feeds them yet (ScopeBook::add_working has no caller until M2.6), so the order is not in
// them: judging only the change would read a price move on an opening order as reducing and miss a flip made
// by a raise. So until the book counts the order, the order's own remaining quantity (qty less fills) is what
// is judged, which is exact while the working totals are empty. The book counts it when its same-side working
// total is at least the remainder; then only the change is judged (D-29 with the increase as the quantity,
// and with none added for a price move), so the order isn't counted twice.
// TODO(M2.6): once working totals are fed from the OMS the "not counted" branch is dead: switch to judging
// the change alone and delete it. tests/modify_gate_test.cc keeps both behaviours (seeded and unseeded), and
// a trailing stop that exactly closes the position must never be refused.
RiskGate::Direction RiskGate::modify_direction(const GateContext& ctx, const oms::Order& order,
                                               const ModifyRequest& request) noexcept {
  if (ctx.scopes == nullptr || !ctx.scopes->positions_loaded()) {
    return {};
  }
  const oms::OrderDetails& live = order.details;
  const std::int64_t remaining = std::int64_t{live.qty} - order.filled_qty;
  const Position* p = ctx.scopes->position(LimitScope::kAccount, live.account_id, live.instrument_id);
  std::int64_t working = 0;
  if (p != nullptr) {
    working = live.side == oms::Side::kBuy ? p->working_buy : p->working_sell;
  }
  const bool counted = remaining <= working;
  oms::OrderDetails probe = live;
  bool opening = false;
  if (request.qty > live.qty) {
    probe.qty = counted ? request.qty - live.qty : request.qty - order.filled_qty;
    opening = direction(ctx, probe).opening;
  }
  const bool repriced = (request.price.has_value() && request.price != live.price) ||
                        (request.trigger.has_value() && request.trigger != live.trigger_price);
  if (!opening && repriced) {
    probe.qty = counted ? 0 : static_cast<std::int32_t>(remaining);
    opening = direction(ctx, probe).opening;
  }
  return {.opening = opening};
}

bool RiskGate::reduces(const GateContext& ctx, const oms::OrderDetails& order) noexcept {
  return !direction(ctx, order).opening;
}

template <class Out>
GateFacts RiskGate::run_chain(GateContext& ctx, const oms::OrderDetails& order, Mode mode,
                              const Direction& way, Out& out) const noexcept {
  const Nanos start = clock_->now();
  const Nanos started = clock_->monotonic();
  if (ctx.pause.observe(start, started)) {
    ctx.stale_before = started;  // D-36: the host was paused, so cached data that looks young is minutes old
  }
  out.stamp.ruleset_version = ctx.limits.version;
  out.stamp.ts = start;
  out.stamp.monotonic = started;
  if constexpr (requires { out.flip_close_qty; }) {
    out.flip_close_qty = way.flip_close_qty;
  }
  const GateFacts facts{
      .now = start,
      .monotonic = started,
      .opening = way.opening,
      .instrument = ctx.instruments != nullptr ? ctx.instruments->find(order.instrument_id) : nullptr,
      .account = std::as_const(ctx).accounts.find(order.account_id),
      .sliced_parent = mode.parent_check,
      .modify = mode.modify,
      .pure_cut = mode.pure_cut};

  if (order.is_paper.live() && !complete()) {
    out.rejection = RuleResult{.code = RuleCode::kLiveDisabled, .verdict = Verdict::kReject};
  }
  for (const Rule& rule : std::span(rules_).first(count_)) {
    if (out.rejection.has_value()) {
      break;
    }
    if (!applies(rule.code, facts.opening) || skipped(mode, rule.code)) {
      continue;
    }
    const Outcome o = rule.eval(std::as_const(ctx), order, facts);  // pure: the check can't change ctx
    const RuleResult result{.code = rule.code,
                            .verdict = o.verdict,
                            .limit = o.limit,
                            .current = o.current,
                            .alert = o.alert,
                            .reason = o.reason,
                            .source = o.source};
    if (o.verdict == Verdict::kWarn) {
      out.warnings.at(out.warning_count++) = result;  // at most one per rule, so it always fits
    } else if (o.verdict != Verdict::kPass) {
      out.rejection = result;  // kReject, or a value no rule should return: fail closed
      out.rejection->verdict = Verdict::kReject;
    }
  }
  return facts;
}

GateCheck RiskGate::check(GateContext& ctx, const oms::OrderDetails& order) const noexcept {
  GateCheck out;
  static_cast<void>(run_chain(ctx, order, {.parent_check = true}, direction(ctx, order), out));
  out.stamp.eval_ns = clock_->monotonic() - out.stamp.monotonic;
  return out;
}

GateDecision RiskGate::evaluate(GateContext& ctx, const oms::OrderDetails& order) const noexcept {
  GateDecision out;
  const GateFacts facts = run_chain(ctx, order, {}, direction(ctx, order), out);
  if (!out.rejection.has_value()) {
    for (const Rule& rule : std::span(rules_).first(count_)) {
      if (rule.on_approved != nullptr && applies(rule.code, facts.opening)) {
        rule.on_approved(ctx, order, facts);
      }
    }
  }
  out.stamp.eval_ns = clock_->monotonic() - out.stamp.monotonic;
  if (!out.rejection.has_value()) {
    out.approved = ApprovedOrder(order, out.stamp);
  }
  return out;
}

ModifyDecision RiskGate::evaluate_modify(GateContext& ctx, const oms::Order& order,
                                         const ModifyRequest& request) const noexcept {
  ModifyDecision out;
  if (!modifiable(order, request)) {
    // Not a modify of a working order at all: refused before any rule sees it (a kill or a limit would
    // otherwise give a reason that isn't the real one). It still says when it was decided.
    out.stamp.ruleset_version = ctx.limits.version;
    out.stamp.ts = clock_->now();
    out.stamp.monotonic = clock_->monotonic();
    out.rejection = RuleResult{.code = RuleCode::kOrderShape, .verdict = Verdict::kReject};
    return out;
  }
  oms::OrderDetails after = order.details;
  after.qty = request.qty != 0 ? request.qty : after.qty;
  after.price = request.price.has_value() ? request.price : after.price;
  after.trigger_price = request.trigger.has_value() ? request.trigger : after.trigger_price;
  const Mode mode{.modify = true,
                  .pure_cut = request.qty != 0 && request.qty < order.details.qty &&
                              !request.price.has_value() && !request.trigger.has_value()};
  const GateFacts facts = run_chain(ctx, after, mode, modify_direction(ctx, order, request), out);
  if (!out.rejection.has_value()) {
    for (const Rule& rule : std::span(rules_).first(count_)) {
      if (rule.on_approved != nullptr && applies(rule.code, facts.opening) && !skipped(mode, rule.code)) {
        rule.on_approved(ctx, after, facts);
      }
    }
  }
  out.stamp.eval_ns = clock_->monotonic() - out.stamp.monotonic;
  if (!out.rejection.has_value()) {
    out.approved = ApprovedModify(after, order, request, out.stamp);
  }
  return out;
}

}  // namespace vyuha::risk
