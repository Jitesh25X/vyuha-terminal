#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "vyuha/core/clock.h"
#include "vyuha/core/price.h"
#include "vyuha/oms/oms.h"
#include "vyuha/risk/gate_context.h"
#include "vyuha/risk/slot_index.h"
#include "vyuha/risk/wide.h"

namespace vyuha::risk {

// NOLINTBEGIN(readability-redundant-member-init): the braces say what a fresh value is, as in oms.h

// Who a fill or a working order is counted against: the desk, its account, and its trader and strategy when
// it carries them. A fill that arrives only through reconciliation (an order placed in the broker's own app)
// has no trader or strategy, so it counts at account and desk scope only (D-35).
struct Attribution {
  oms::Uuid account{};
  std::optional<oms::Uuid> trader{};
  std::optional<oms::Uuid> strategy{};
};

struct Fill {
  Attribution who{};
  std::int64_t instrument_id{0};
  oms::Side side{oms::Side::kBuy};
  std::int64_t qty{0};  // units, always positive
  Price price{};
  std::int64_t cost{0};  // fees and taxes, in money units
};

// Money units per unit of the instrument: delta times the underlying's price, and vega per volatility point.
// Quant publishes them (D-28); `as_of` is IClock::monotonic when they arrived.
struct Greeks {
  std::int64_t delta{0};
  std::int64_t vega{0};
  Nanos as_of{0};
};

// One scope's net position in one instrument, with its working orders and what it adds to the scope's
// aggregates. The `c_` fields are what was last added, so an update is one subtraction and one addition.
struct Position {
  LimitScope kind{LimitScope::kDesk};
  oms::Uuid scope{};
  std::int64_t instrument_id{0};
  std::int64_t net_qty{0};  // units, signed
  Price avg_price{};        // of the open net position
  Wide realised{0};
  Wide costs{0};
  std::int64_t working_buy{0};  // quantity left on open buy orders
  std::int64_t working_sell{0};
  Wide c_notional{0};
  Wide c_delta{0};
  Wide c_vega{0};
  Wide c_unrealised{0};
  Wide c_short_lots{0};
  // Lots at the limit scale, worked out when the quantity changes so a check never divides.
  Wide net_lots{0};
  // What the instrument is, copied when the position is made: the cover check walks positions and mustn't
  // look each one up.
  Segment segment{Segment::kEq};
  OptionKind option_kind{OptionKind::kNone};
  Nanos expires_at{0};
  std::int32_t lot_size{0};
  bool no_mark{false};    // counted in positions_without_mark
  bool no_greeks{false};  // an option, counted in options_without_greeks
  bool held{false};       // a non-zero net, counted in its instrument's held_positions
  std::int32_t agg{-1};
  std::int32_t underlying{-1};
  std::int32_t next_in_instrument{-1};
  std::int32_t next_in_underlying{-1};
};

// What one scope adds up to, kept current as positions change, so a check never walks the positions.
struct ScopeAgg {
  LimitScope kind{LimitScope::kDesk};
  oms::Uuid id{};
  std::int64_t open_orders{0};
  Wide short_lots{0};          // short option lots held, at the limit scale
  Wide working_short_lots{0};  // option lots on open sell orders, at the limit scale
  Wide gross{0};               // sum of abs notional
  Wide delta{0};               // rupee delta
  Wide vega{0};
  Wide realised{0};
  Wide costs{0};
  Wide unrealised{0};
  Wide session_base{0};  // pnl() when the session began: "daily" measures what happened since (D-30)
  Wide peak_pnl{0};      // the best day P&L since the session began
  [[nodiscard]] Wide pnl() const noexcept { return realised + unrealised - costs; }
  [[nodiscard]] Wide day_pnl() const noexcept { return pnl() - session_base; }
};

// Positions, working orders and what they add up to, per scope (desk, account, trader, strategy), updated
// incrementally by fills, marks and Greeks (RISK_ENGINE §3 "GateContext holds pre-aggregated per-scope
// state"). M2.6 feeds it from the order log; nothing here reads Postgres. A table that fills up marks the
// book unhealthy, and the rules then refuse everything. Core thread only; nothing allocates after
// construction.
class ScopeBook {
 public:
  explicit ScopeBook(const InstrumentTable& instruments, std::size_t max_positions = 16'384);

  // Sources (D-27): until each is loaded the rules refuse the orders that need it.
  void set_positions_loaded(bool loaded) noexcept { positions_loaded_ = loaded; }
  void set_pnl_loaded(bool loaded) noexcept { pnl_loaded_ = loaded; }
  [[nodiscard]] bool positions_loaded() const noexcept { return positions_loaded_ && healthy_; }
  // Marks and costs for every position are known too: a position with no mark has no P&L.
  [[nodiscard]] bool pnl_loaded() const noexcept {
    return pnl_loaded_ && healthy_ && positions_without_mark_ == 0;
  }
  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] std::int64_t positions_without_mark() const noexcept { return positions_without_mark_; }
  // An option held with no Greeks adds nothing to the aggregates, so delta and vega can't be trusted (D-28).
  [[nodiscard]] std::int64_t options_without_greeks() const noexcept { return options_without_greeks_; }

  // false when a table is full (the book is then unhealthy), or the instrument or fill is unusable.
  bool apply_fill(const Fill& fill) noexcept;
  // `as_of` is IClock::monotonic when the price arrived, as for an LTP (D-26): a mark has an age.
  bool set_mark(std::int64_t instrument_id, Price mark, Nanos as_of) noexcept;
  bool set_greeks(std::int64_t instrument_id, const Greeks& greeks) noexcept;
  // An order became (+) or stopped being (-) a working order for this much quantity.
  bool add_working(const Attribution& who, std::int64_t instrument_id, oms::Side side,
                   std::int64_t qty) noexcept;
  bool add_open_orders(const Attribution& who, std::int64_t delta) noexcept;
  // The start of a trading day: each scope's P&L for the day starts at nothing, and so does its peak.
  void begin_session() noexcept;
  // Whether every option held has Greeks that arrived after `stale_before`, and not more than `max_age` ago
  // by `monotonic`. A held option's Greeks are part of the totals, so a stale one makes them stale.
  [[nodiscard]] bool held_greeks_fresh(Nanos monotonic, Nanos max_age, Nanos stale_before) const noexcept;
  // How old a mark can be for the check below. `near_age` applies to the order's own instrument and its
  // underlying (D-27, owner 2026-11-16); `other_age` to every other instrument held.
  struct MarkWindow {
    Nanos monotonic{0};
    Nanos stale_before{0};
    Nanos near_age{0};
    Nanos other_age{0};
  };
  struct StaleMark {
    std::int64_t instrument_id{0};
    Nanos max_age{0};  // the age that instrument's mark was allowed
  };
  // The first instrument whose mark is no use, or nothing when all are: `own` (the order's instrument) and
  // `underlying` (0 for none) must each have a mark whether held or not; every other instrument held in any
  // scope needs one too, but may be older. A mark is no use when there is none, when it arrived at or before
  // `stale_before`, when it is stamped in the future, or when it is older than its age. Own is judged first,
  // then the underlying, then the held ones. One pass over the held list; nothing allocates.
  [[nodiscard]] std::optional<StaleMark> stale_mark(std::int64_t own, std::int64_t underlying,
                                                    const MarkWindow& window) const noexcept;
  // The instrument's mark when it is usable by the same test as stale_mark's, at `window.near_age`; nothing
  // otherwise. A MARKET bracket entry is priced from it when there is no fresh quote (D-58 (6)).
  [[nodiscard]] std::optional<Price> usable_mark(std::int64_t instrument_id,
                                                 const MarkWindow& window) const noexcept;

  // OCO bracket pairs in the working totals (D-43, D-58 (10)). The stop and the target each carry the entry's
  // filled quantity but only one can fill, so a pair counts once in its side's working quantity, as the
  // larger of its two legs. Without this a bracket on a whole position would read as a working exit twice its
  // size, i.e. a flip, and be judged opening. The legs must NOT also be added with add_working: the pair is
  // their whole contribution. `pair` is any id unique per pair (the entry's id, which both legs carry as
  // parent_id). Each call changes the working total by the change in the larger leg, at every scope of `who`.
  // NO CALLER YET: M2.6 wires these from the OMS (fills, cancels, modifies of the legs). Core thread only;
  // nothing allocates after construction. false when the pair is unknown (or already there, for add), a qty
  // is negative, the table is full or the working update fails (an instrument the master can't describe):
  // the last two mark the book unhealthy and leave the pair as it was. A failed working update may have
  // changed some scopes' totals and not others. On an unhealthy book the calls change nothing and return
  // false, and every order is refused until the book is rebuilt; a rebuild must clear the pairs as well as
  // the totals.
  enum class OcoLeg : std::uint8_t { kStop, kTarget };
  static constexpr std::size_t kMaxOcoPairs = 1'024;
  bool add_oco_pair(const oms::Uuid& pair, const Attribution& who, std::int64_t instrument_id, oms::Side side,
                    std::int64_t stop_qty, std::int64_t target_qty) noexcept;
  // A leg's working quantity is now `qty`: after a modify of it, or a partial fill (its remaining quantity).
  // The pair then counts as the new larger leg. Both legs at 0 takes the pair off.
  bool set_oco_leg(const oms::Uuid& pair, OcoLeg leg, std::int64_t qty) noexcept;
  // A leg filled completely or was cancelled (or rejected, or expired): the pair comes off together, both
  // legs.
  bool remove_oco_pair(const oms::Uuid& pair) noexcept;
  // What the pair counts for now (its larger leg), or nothing if it isn't registered.
  [[nodiscard]] std::optional<std::int64_t> oco_working(const oms::Uuid& pair) const noexcept;

  [[nodiscard]] const Position* position(LimitScope kind, const oms::Uuid& scope,
                                         std::int64_t instrument_id) const noexcept;
  [[nodiscard]] const ScopeAgg* agg(LimitScope kind, const oms::Uuid& scope) const noexcept;
  [[nodiscard]] Wide underlying_notional(LimitScope kind, const oms::Uuid& scope,
                                         std::int64_t underlying_id) const noexcept;
  [[nodiscard]] const Greeks* greeks(std::int64_t instrument_id) const noexcept;

  // What an account holds on one underlying, for the short-option cover check (D-31). Everything is in
  // units of the underlying, never lots, so contracts with different lot sizes compare correctly (D-39 (11)).
  // `others_uncovered` is what the shorts of the other expiries leave over after their own longs, which they
  // would take from the futures first.
  struct CoverView {
    Wide long_units{0};        // long options of the kind and expiry asked for, any strike
    Wide short_units{0};       // short options of that group, with the working sells
    Wide future_units{0};      // futures that cover the kind, expiring at or after the option
    Wide others_uncovered{0};  // see above
    bool overflowed{false};    // more expiries than are tracked: the answer can't be trusted
  };
  [[nodiscard]] CoverView cover_view(const oms::Uuid& account, std::int64_t underlying_id, OptionKind kind,
                                     Nanos expiry) const noexcept;

  // Whether an order would take away cover that a short option of the account needs (D-39 (10)): a sell of a
  // long option, a sell of a long future (cover for calls) or a buy against a short future (cover for puts).
  // `need` is the short units that would be left wanting, `have` the futures left for them. An order that
  // leaves every short as covered as it was is not one, even if some short was uncovered already. More
  // expiries than are tracked, with a short held, counts as uncovering: the answer can't be trusted.
  struct Uncover {
    bool uncovers{false};
    Wide need{0};
    Wide have{0};
  };
  [[nodiscard]] Uncover uncover(const oms::Uuid& account, std::int64_t instrument_id, oms::Side side,
                                std::int64_t qty) const noexcept;

 private:
  struct InstState {
    std::int64_t instrument_id{0};
    Price mark{};
    bool has_mark{false};
    Nanos mark_as_of{0};
    bool option{false};  // set when a position in it is first held
    Greeks greeks{};
    bool has_greeks{false};
    std::int32_t head{-1};           // first position in this instrument
    std::int32_t held_slot{-1};      // its place in held_ while some scope holds it
    std::int32_t held_positions{0};  // how many scopes hold a non-zero net of it
  };
  struct OcoPair {
    oms::Uuid id{};
    Attribution who{};
    std::int64_t instrument_id{0};
    oms::Side side{oms::Side::kSell};
    std::int64_t stop{0};
    std::int64_t target{0};
    bool used{false};
    [[nodiscard]] std::int64_t counted() const noexcept { return stop > target ? stop : target; }
  };
  [[nodiscard]] std::int32_t find_oco(const oms::Uuid& pair) const noexcept;
  bool count_oco(const OcoPair& p, std::int64_t delta) noexcept;

  struct UnderlyingAgg {
    LimitScope kind{LimitScope::kDesk};
    oms::Uuid scope{};
    std::int64_t underlying_id{0};
    Wide notional{0};
    std::int32_t head{-1};  // first position of this scope on the underlying
  };

  [[nodiscard]] std::int32_t find_position(LimitScope kind, const oms::Uuid& scope,
                                           std::int64_t instrument_id) const noexcept;
  [[nodiscard]] std::int32_t find_or_add_position(LimitScope kind, const oms::Uuid& scope,
                                                  std::int64_t instrument_id, std::int64_t underlying_id,
                                                  std::int32_t inst, const InstrumentRef& ref) noexcept;
  [[nodiscard]] std::int32_t find_agg(LimitScope kind, const oms::Uuid& scope) const noexcept;
  [[nodiscard]] std::int32_t find_or_add_agg(LimitScope kind, const oms::Uuid& scope) noexcept;
  [[nodiscard]] std::int32_t find_underlying(LimitScope kind, const oms::Uuid& scope,
                                             std::int64_t underlying_id) const noexcept;
  [[nodiscard]] std::int32_t find_or_add_underlying(LimitScope kind, const oms::Uuid& scope,
                                                    std::int64_t underlying_id) noexcept;
  [[nodiscard]] std::int32_t find_inst(std::int64_t instrument_id) const noexcept;
  [[nodiscard]] std::int32_t find_or_add_inst(std::int64_t instrument_id) noexcept;
  [[nodiscard]] std::int32_t find_or_add_inst_for_data(std::int64_t instrument_id) noexcept;
  void set_held(std::int32_t inst, bool held) noexcept;
  void refresh(std::int32_t position) noexcept;
  void fill_position(std::int32_t position, const Fill& fill) noexcept;

  const InstrumentTable* instruments_;
  bool positions_loaded_{false};
  bool pnl_loaded_{false};
  bool healthy_{true};
  std::int64_t positions_without_mark_{0};
  std::int64_t options_without_greeks_{0};

  std::vector<Position> positions_;
  std::size_t position_count_{0};
  detail::SlotIndex position_index_;
  std::vector<ScopeAgg> aggs_;
  std::size_t agg_count_{0};
  detail::SlotIndex agg_index_;
  std::vector<UnderlyingAgg> underlyings_;
  std::size_t underlying_count_{0};
  detail::SlotIndex underlying_index_;
  std::vector<InstState> insts_;
  std::size_t inst_count_{0};
  std::vector<std::int32_t> held_;  // the instruments with a non-zero position somewhere, as insts_ slots
  std::size_t held_count_{0};
  detail::SlotIndex inst_index_;
  std::vector<OcoPair> oco_;  // kMaxOcoPairs, found by a scan: these change on leg events, not per check
};

// NOLINTEND(readability-redundant-member-init)

}  // namespace vyuha::risk
