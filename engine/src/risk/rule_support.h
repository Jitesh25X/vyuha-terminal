#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include "vyuha/risk/gate_context.h"
#include "vyuha/risk/risk_gate.h"

// What the rule files share. Internal: nothing outside src/risk includes it.
namespace vyuha::risk::detail {

constexpr Outcome reject(std::int64_t limit = 0, std::int64_t current = 0) noexcept {
  return {.verdict = Verdict::kReject, .limit = limit, .current = current};
}
constexpr Outcome warn(std::int64_t limit, std::int64_t current) noexcept {
  return {.verdict = Verdict::kWarn, .limit = limit, .current = current};
}
// A refusal that names what is missing: R-DATA-MISSING:<source> (D-27).
constexpr Outcome data_missing(DataSource source) noexcept {
  Outcome out = reject();
  out.reason = RuleReason::kDataMissing;
  out.source = source;
  return out;
}

// The LTP if there is one and it arrived within kLtpMaxAge and after the last pause.
[[nodiscard]] std::optional<Price> fresh_ltp(const GateContext& ctx, std::int64_t instrument_id,
                                             Nanos monotonic) noexcept;

// The entry price a bracket is judged against (D-58 (6)): a LIMIT or SL order's price; an SL-M order's
// trigger; for MARKET the opposite best quote (the ask for a buy, the bid for a sell) when it is fresh, by
// the LTP's rule, else the instrument's mark when it is usable (3 s, after any pause), else nothing, which
// the caller refuses R-DATA-MISSING:mark.
[[nodiscard]] std::optional<Price> bracket_entry(const GateContext& ctx, const oms::OrderDetails& o,
                                                 Nanos monotonic) noexcept;

// The market a LIMIT or MARKET entry's bracket stop must clear (D-60 (6), (11)), the most conservative price
// there is: for a buy the lowest of the best bid, the LTP and, when there is no bid, the best ask; for a sell
// the highest of the best ask, the LTP and, when there is no ask, the best bid. Fresh by the LTP's rule (3 s,
// after any pause). Nothing when none is fresh, which the caller refuses.
[[nodiscard]] std::optional<Price> bracket_market(const GateContext& ctx, const oms::OrderDetails& o,
                                                  Nanos monotonic) noexcept;

// The price the bracket's stop can fill at, the worse of its trigger and its limit for the entry: the lower
// for a buy's stop (which sells), the higher for a sell's. R-DISCIPLINE measures the risk to it.
[[nodiscard]] constexpr Price bracket_stop_fill(const oms::OrderDetails& o) noexcept {
  const oms::Bracket& b = *o.bracket;  // NOLINT(bugprone-unchecked-optional-access): callers check
  if (!b.stop_price.has_value()) {
    return b.stop_trigger;
  }
  return o.side == oms::Side::kBuy ? std::min(b.stop_trigger, *b.stop_price)
                                   : std::max(b.stop_trigger, *b.stop_price);
}

}  // namespace vyuha::risk::detail
