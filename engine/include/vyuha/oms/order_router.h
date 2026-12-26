#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vyuha/core/error.h"
#include "vyuha/core/latency_histogram.h"
#include "vyuha/core/pause_watch.h"
#include "vyuha/core/price.h"
#include "vyuha/oms/oms.h"
#include "vyuha/oms/ops_window.h"
#include "vyuha/risk/approved_modify.h"
#include "vyuha/risk/approved_order.h"

namespace vyuha::oms {

// The send side of a broker adapter. send takes only the gate's ApprovedOrder (invariant 1), so nothing can
// hand an adapter an order the gate hasn't passed. It must not block; false means "try again later", with
// nothing sent. broker_tag goes in the broker's tag field.
class IOrderSender {
 public:
  IOrderSender() = default;
  IOrderSender(const IOrderSender&) = delete;
  IOrderSender& operator=(const IOrderSender&) = delete;
  IOrderSender(IOrderSender&&) = delete;
  IOrderSender& operator=(IOrderSender&&) = delete;
  virtual ~IOrderSender() = default;
  // A spent approval approves nothing: an implementation returns false for it and sends nothing.
  [[nodiscard]] virtual bool send(const risk::ApprovedOrder& order, std::string_view broker_tag) noexcept = 0;
  // Asks the broker to cancel. A cancel only reduces risk, so it takes the order as the OMS has it. Repeating
  // it is harmless. The order may have no broker_order_id yet (handed over with no ack, or restored and not
  // reconciled): find it by broker_tag, or return false, never true for nothing.
  [[nodiscard]] virtual bool cancel(const Order& order) noexcept = 0;
  // Asks the broker to change the working order the approval is for (D-59). Takes only the gate's
  // ApprovedModify, so no modify reaches a broker without the gate (invariant 1). The router calls it once
  // the request is durable and the order is acked; a spent approval is refused (false). false means "try
  // again later" with nothing sent, as send does. The broker's answer comes back as kModifyConfirm or
  // kModifyReject. false means only "busy, try again" (every modify behind it waits): an order the broker
  // doesn't know is answered with kModifyReject, never false. A live adapter that can't modify yet returns
  // false (TODO(M3)), and the router then lets the modify expire from its queue: nothing is sent.
  [[nodiscard]] virtual bool modify(const risk::ApprovedModify& approved) noexcept = 0;
};

struct BrokerOrderView {
  enum class State : std::uint8_t { kOpen, kPartiallyFilled, kFilled, kCancelled, kRejected };
  State state{State::kOpen};
  std::int32_t filled_qty{0};
  Price average_price{};          // NOLINT(readability-redundant-member-init): partly filled by designators
  std::string broker_order_id{};  // NOLINT(readability-redundant-member-init)
  // What the broker says the order now is. 0 or empty: the adapter didn't say. A modify changes these.
  // Adapters should report all three. Restart recovery fails closed on them (ADR-029, amended a third time):
  // for an order the broker still has working, a price or trigger different from ours holds it, UNKNOWN ones
  // included (and any price or trigger on an order type that has none is different), and for one
  // restored mid-change (MODIFY_PENDING, CANCEL_PENDING or PARTIALLY_FILLED) a missing qty, or a missing
  // price or trigger its order type has, holds it too (RECON_MISMATCH, still reachable by cancel_all).
  std::int32_t qty{0};
  std::optional<Price> price{};          // NOLINT(readability-redundant-member-init)
  std::optional<Price> trigger_price{};  // NOLINT(readability-redundant-member-init)
};

// The broker's order book, as reconciliation reads it. Not used on the core thread's hot path.
class IBrokerOrderBook {
 public:
  IBrokerOrderBook() = default;
  IBrokerOrderBook(const IBrokerOrderBook&) = delete;
  IBrokerOrderBook& operator=(const IBrokerOrderBook&) = delete;
  IBrokerOrderBook(IBrokerOrderBook&&) = delete;
  IBrokerOrderBook& operator=(IBrokerOrderBook&&) = delete;
  virtual ~IBrokerOrderBook() = default;
  // Every order the broker has with this tag. An error means the book couldn't be read, which isn't "none":
  // an adapter must never report a failed read as an empty list, because recovery expires on empty.
  [[nodiscard]] virtual std::expected<std::vector<BrokerOrderView>, Error> find_by_tag(
      std::string_view broker_tag) = 0;
};

// Whoever queues a slice child, so the router can ask it before sending (D-56). Core thread.
class ISliceHold {
 public:
  ISliceHold() = default;
  ISliceHold(const ISliceHold&) = delete;
  ISliceHold& operator=(const ISliceHold&) = delete;
  ISliceHold(ISliceHold&&) = delete;
  ISliceHold& operator=(ISliceHold&&) = delete;
  virtual ~ISliceHold() = default;
  enum class Answer : std::uint8_t {
    kGo,         // nothing is wrong
    kStopped,    // the parent stopped: the system's doing (a failure, a pause, no longer reducing)
    kCancelled,  // the parent was cancelled or dropped by a person or the kill switch
  };
  // Whether this queued order may still be sent. Asked immediately before every send, so the answer must
  // come from the OMS as it is now, not from what an earlier poll saw. Once it is not kGo it stays so. Must
  // not call the router.
  [[nodiscard]] virtual Answer held_back(const OrderDetails& queued) noexcept = 0;
  // OrderRouter::cancel or cancel_all is ending this queued order whose parent was still live. The parent
  // must stop now, as the recorded expiry would stop it, whether or not the sink can take that record yet.
  virtual void child_cancelled(const OrderDetails& queued) noexcept = 0;
};

// client_order_id in the broker's tag field (ADR-025): its letters and digits, keeping the last `limit`. The
// tail, because the start of a UUIDv7 is a timestamp shared by orders made together.
[[nodiscard]] std::string broker_tag(std::string_view client_order_id, std::size_t limit);

// Which orders a router's sender takes. A paper router refuses live approvals and a live one refuses paper
// ones, so a flag left at its paper default can't reach a broker with only the paper rules behind it.
enum class Venue : std::uint8_t { kPaper, kLive };

// An approval is evaluated and submitted in the same pass of the core thread. Older than the limit, the kill
// switch or the limits may have changed since. Owner, 2026-11-08: 100 ms by default, set by
// RISK_APPROVAL_MAX_AGE_MS.
inline constexpr Nanos kDefaultApprovalMaxAge = kNanosPerSecond / 10;  // 100 ms
inline constexpr std::int64_t kMaxApprovalMaxAgeMs = 10'000;           // a sanity ceiling on the setting

// A queued order (APPROVED, not yet sent) older than this, from its gate stamp, is never sent: it becomes
// EXPIRED (EXPIRED_IN_QUEUE), audited and alerted (ADR-027). Owner, 2026-11-07: 5 s by default, set by
// ORDER_QUEUE_MAX_AGE_MS. It bounds how stale an order can be when an outage ends.
inline constexpr Nanos kDefaultQueueMaxAge = 5 * kNanosPerSecond;
inline constexpr std::int64_t kMaxQueueMaxAgeMs = 60'000;

// RISK_APPROVAL_MAX_AGE_MS: whole milliseconds, 1 to 10,000. Unset or empty is the default; anything else is
// kInvalidArgument, and the engine must refuse to start rather than guess.
[[nodiscard]] std::expected<Nanos, Error> parse_approval_max_age_ms(std::string_view text) noexcept;
// ORDER_QUEUE_MAX_AGE_MS: the same rules, 1 to 60,000.
[[nodiscard]] std::expected<Nanos, Error> parse_queue_max_age_ms(std::string_view text) noexcept;

// OrderRouter::modify's refusal, with kApprovalStale, of an approval whose order isn't as the gate judged it.
inline constexpr std::string_view kModifyOrderChanged =
    "router: the order changed since the gate judged the modify";

// What the send queue needs to pace orders (D-20). Core thread.
class ISendLimits {
 public:
  ISendLimits() = default;
  ISendLimits(const ISendLimits&) = delete;
  ISendLimits& operator=(const ISendLimits&) = delete;
  ISendLimits(ISendLimits&&) = delete;
  ISendLimits& operator=(ISendLimits&&) = delete;
  virtual ~ISendLimits() = default;
  // Orders per second for this account on one exchange, at most kMaxOpsCap. 0: no new order may go.
  [[nodiscard]] virtual std::uint8_t ops_cap(const Uuid& account) const noexcept = 0;
  // Which exchange's budget the instrument uses: below kOpsVenues, or kOpsVenueUnknown.
  [[nodiscard]] virtual std::uint8_t ops_venue(std::int64_t instrument_id) const noexcept = 0;
};

struct RouterConfig {
  std::size_t tag_limit{0};
  std::size_t capacity{0};
  Nanos approval_max_age{kDefaultApprovalMaxAge};
  Nanos queue_max_age{kDefaultQueueMaxAge};
};

// Persist before send (ADR-025). The core thread submits an approved order and polls; nothing here touches
// Postgres. An order goes to the adapter only once its APPROVED event is durable, and is recorded SENT after
// the adapter has it, so in Postgres SENT means "handed over" and APPROVED means "maybe".
class OrderRouter {
 public:
  enum class Recovery : std::uint8_t {
    kResolved,    // matches the broker now
    kUnresolved,  // a mismatch is raised or the sink is full, and the order stays blocked until retried
  };

  // The venue is a separate argument so no default can choose it. limits is borrowed and must outlive this.
  OrderRouter(Oms& oms, IOrderEventSink& sink, IOrderSender& sender, Venue venue, const RouterConfig& config,
              const ISendLimits& limits);
  OrderRouter(Oms& oms, IOrderEventSink& sink, IOrderSender& sender, Venue venue, const RouterConfig& config,
              const ISendLimits&& limits) = delete;

  // Records APPROVED, with the gate's stamp, and queues the order to send what the gate approved. The order
  // must be NEW, and the approval must be for exactly its details, for this router's venue and unspent:
  // anything else is kInvalidArgument and changes nothing.
  //
  // An approval older than approval_max_age by the OMS's clock, or dated in its future, ends the order: it is
  // recorded RISK_REJECTED with R-APPROVAL-STALE and the stamp, which the writer audits and alerts in the
  // same transaction, and the result is kApprovalStale. Nothing retries it: a new order is a new decision.
  //
  // A full sink is kCapacityExceeded and the order stays NEW. Only this queue reaches the adapter, so an
  // order marked APPROVED some other way (Oms::apply, recovery) is never sent.
  //
  // `hold`, for a slice child, is borrowed until the order leaves the queue or release() is called. Once it
  // answers held_back other than kGo the order is never sent: it ends EXPIRED, audited with no alert, with
  // PARENT_STOPPED (kStopped) or CANCELLED_IN_QUEUE (kCancelled: a person asked). A cancel or cancel_all of
  // such an order whose parent was live holds it the same way (child_cancelled), so with a full or unhealthy
  // sink it stays queued and unsendable until that can be recorded: poll retries it. For a slice child,
  // queue age and a pause win over all of these on every path, cancel and cancel_all included: it ends
  // EXPIRED_IN_QUEUE or EXPIRED_AFTER_PAUSE, with their alerts. An ordinary order, with no hold, is as it was
  // (D-20): cancelled, even when old, it ends CANCELLED_IN_QUEUE with no alert. No OPS token is used.
  [[nodiscard]] std::expected<void, Error> submit(OrderHandle handle, risk::ApprovedOrder approved,
                                                  ISliceHold* hold = nullptr) noexcept;
  // The hold is going away: nothing still queued under it is ever sent.
  void release(const ISliceHold& hold) noexcept;
  // Sends queued cancels first, then what's durable, in order; returns how many new orders it handed to the
  // adapter. Never blocks. Everything sent uses the account's per-exchange budget, so at most its cap go in
  // any rolling second (D-20). An order with no token waits, and orders of other accounts or exchanges go
  // past it. An order whose turn comes after queue_max_age from its gate stamp is expired instead; if that
  // can't be recorded (a full sink) the queue waits, and it is never sent.
  std::size_t poll() noexcept;
  [[nodiscard]] std::size_t pending() const noexcept { return pending_.size(); }
  // How many orders the send queue holds at most. submit refuses once pending() reaches it.
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::size_t cancels_queued() const noexcept { return cancels_.size(); }
  // Gate stamp to handing over to the adapter, per order sent: vyuha_engine_approval_to_send_seconds. It
  // includes waiting for the APPROVED event to be durable, so it shows how close real latency gets to
  // the approval limit.
  [[nodiscard]] const LatencyHistogram& approval_to_send() const noexcept { return approval_to_send_; }
  [[nodiscard]] std::uint64_t stale_approvals() const noexcept { return stale_approvals_; }
  [[nodiscard]] std::uint64_t expired_in_queue() const noexcept { return expired_in_queue_; }
  [[nodiscard]] std::uint64_t expired_after_pause() const noexcept { return expired_after_pause_; }
  // Slice children ended PARENT_STOPPED (D-56).
  [[nodiscard]] std::uint64_t pulled_back() const noexcept { return pulled_back_; }

  // Cancels everything the broker may hold, for the kill switch (M2.7). Nothing here waits on or is refused
  // by the order log: a cancel only reduces risk, so an outage, a full ring or a refused order can't stop
  // one. Unsent orders leave the queue. An APPROVED order is asked too if it may be at the broker.
  //
  // Cancels go ahead of new orders but count toward the per-second limit, so a kill burst stays compliant
  // (D-20): what the budget allows goes now, the rest waits in `queued` and poll sends it. false from the
  // adapter is counted in `failed` and poll retries it. Calling again is harmless: orders not yet asked go
  // first, so repeats can't starve them. An unsent order leaves the queue as EXPIRED (CANCELLED_IN_QUEUE).
  struct CancelAll {
    std::size_t asked{0};
    std::size_t failed{0};
    // Asked, but the ring was full, so CANCEL_REQUEST wasn't recorded. The OMS still knows the cancel is
    // asked (Order::cancel_asked), so the broker's confirm ends the order as the requested cancel.
    std::size_t unrecorded{0};
    std::size_t queued{0};  // waiting for a token
  };
  CancelAll cancel_all() noexcept;
  // Sends a gate-approved modify of the order's qty and/or price and/or trigger (D-59), persisted before it
  // is sent as an order is (ADR-025):
  //  - The approval must be unspent, for this router's venue, for exactly this order as the OMS has it plus
  //    the change, and no older than the approval limit (R-APPROVAL-STALE, nothing recorded). A slice child
  //    is refused for now. Anything else is kInvalidArgument and changes nothing.
  //  - The order's qty, price and trigger must still be what the gate judged the change against
  //    (ApprovedModify::judged). Otherwise it is kApprovalStale with kModifyOrderChanged, with nothing
  //    recorded or sent (changed_modify_approvals): an approved cut could otherwise go out as a raise once a
  //    later cut was confirmed. A fill since is not a change: what it leaves to modify is checked below.
  //  - One modify per order: while one is out or queued a second is refused. An order that is ending (cancel
  //    queued, asked or pending) or has ended is refused.
  //  - An OPEN or PARTIALLY_FILLED order has the request recorded now (MODIFY_PENDING): a full sink is
  //    kCapacityExceeded, and ADR-027's outage rules apply (kOrderLogUnavailable for a qty raise or a price
  //    or trigger change while the log isn't durable; a qty cut is recorded and waits for durability). A
  //    request that is not recorded is never sent.
  //  - A SENT order's modify is held until the ack has moved it to OPEN (D-47), then recorded. If the order
  //    ends first, or its qty, price or trigger is then no longer what the gate judged, or the log refuses
  //    the request then, or it waits past queue_max_age, it is dropped (modifies_dropped), never sent.
  // poll sends it once its request is durable, with a token from the account's per-exchange budget (D-20).
  // If the OMS takes an answer for it first (an earlier modify's late one, or recover()'s), it is dropped
  // (modifies_dropped, modifies_answered_unsent) with nothing more recorded: the order is no longer the one
  // the gate judged. The next poll drops it even if a modify ahead of it can't be sent yet, so its order can
  // be modified again.
  // A cancel of the order withdraws a modify not yet sent (recorded as a kModifyReject MODIFY_WITHDRAWN) and
  // goes ahead. A cancel while the modify is at the broker is recorded as CANCEL_REQUEST from MODIFY_PENDING
  // (ADR-029) as it goes out, and the modify stays out. Once a cancel is asked (Order::cancel_asked, recorded
  // or not) no modify is accepted until the broker refuses it. The broker's answer reaches the OMS as
  // kModifyConfirm / kModifyReject.
  [[nodiscard]] std::expected<void, Error> modify(OrderHandle handle, risk::ApprovedModify approved) noexcept;
  [[nodiscard]] std::size_t modifies_queued() const noexcept { return mods_.size(); }
  // Modifies that were never sent: dropped before they were recorded (the order ended or changed, the log
  // refused the request, it waited too long), or after (a cancel, a fill that left nothing to change, queue
  // age, or an answer the OMS had already taken for it).
  [[nodiscard]] std::uint64_t modifies_dropped() const noexcept { return modifies_dropped_; }
  // The ones of those dropped because the OMS already had an answer for them, each logged with its order. Not
  // one whose order was also ending or had ended, or that was already being withdrawn (a cancel, queue age, a
  // late fill): that is the reason then, answered or not.
  [[nodiscard]] std::uint64_t modifies_answered_unsent() const noexcept { return modifies_answered_unsent_; }
  [[nodiscard]] std::uint64_t modifies_sent() const noexcept { return modifies_sent_; }
  // Modify approvals refused as too old or from before a pause; orders' own are in stale_approvals().
  [[nodiscard]] std::uint64_t stale_modify_approvals() const noexcept { return stale_modify_approvals_; }
  // Modify approvals refused because the order's qty, price or trigger was no longer what the gate judged
  // (kModifyOrderChanged), at modify or, for a held one, before it was recorded (that one is in
  // modifies_dropped() too).
  [[nodiscard]] std::uint64_t changed_modify_approvals() const noexcept { return changed_modify_approvals_; }

  // One order's cancel, under the same rules. An order still waiting to be sent is dropped and never goes
  // out. False if there is nothing to cancel.
  bool cancel(OrderHandle handle) noexcept;

  // After a restart, for each restored order: find it at the broker by tag and settle it. Never sends or
  // queues anything (the owner's restart rule, ADR-025): an order the broker has is adopted, and an APPROVED
  // order it lacks becomes EXPIRED, because a stale order surfacing after a crash must never fire.
  [[nodiscard]] Recovery recover(OrderHandle handle, IBrokerOrderBook& book);

 private:
  struct Pending {
    OrderHandle handle{0};
    std::uint64_t ticket{0};         // durable() must reach this
    bool sent{false};                // the adapter has it; only recording is left
    bool done{false};                // nothing left to do: poll removes it
    bool expire_after_pause{false};  // a pause was seen while it waited (D-36): expire it, never send it
    risk::ApprovedOrder approved;
    ISliceHold* hold{nullptr};  // a slice child's: asked before it is sent
    // Its parent stopped (D-56): never sent, only the expiry is left to record.
    ISliceHold::Answer pulled{ISliceHold::Answer::kGo};
  };
  // A modify between the gate and the broker's answer. At most one per order.
  struct PendingModify {
    OrderHandle handle{0};
    risk::ApprovedModify approved;
    bool recorded{false};     // kModifyRequest is in the OMS
    std::uint64_t ticket{0};  // with `recorded`: durable() must reach this before it is sent
    bool sent{false};         // the adapter has it; the entry stays until the OMS has the answer
    bool done{false};
    bool expire_after_pause{false};
    // Set: never send it, and record this reason as its rejection.
    std::string_view withdraw{};  // NOLINT(readability-redundant-member-init): -Wmissing-field-initializers
  };
  struct SendBucket {
    Uuid account{};
    std::uint8_t venue{0};
    bool used{false};
    OpsWindow window{};
  };
  static constexpr std::size_t kSendBuckets = 128;

  [[nodiscard]] Recovery reconcile_unknown(OrderHandle handle, const BrokerOrderView& broker);
  [[nodiscard]] Recovery catch_up(OrderHandle handle, const BrokerOrderView& broker);
  [[nodiscard]] Recovery settle(OrderHandle handle,
                                const BrokerOrderView* broker);  // nullptr: not at the broker
  [[nodiscard]] Recovery unresolved(OrderHandle handle);
  void drain_refused() noexcept;
  enum class Step : std::uint8_t { kNext, kStop };
  [[nodiscard]] Step advance(Pending& next, Nanos now, std::size_t& sent) noexcept;
  [[nodiscard]] bool paused_since(const risk::GateStamp& stamp) const noexcept;
  bool drop_unsent(Pending& pending) noexcept;  // false if the order had nothing left to end
  static void ask_hold(Pending& pending) noexcept;
  // After ask_hold, for a child of a live parent: the cancel holds it back as cancelled, and the parent
  // stops.
  static void hold_as_cancelled(Pending& pending) noexcept;
  [[nodiscard]] static std::string_view pulled_reason(const Pending& pending) noexcept;
  // Why a queued order is too old to send (a pause or the queue age limit), or empty.
  [[nodiscard]] std::string_view overdue(const Pending& pending, Nanos now) const noexcept;
  // Records EXPIRED and takes the order out of the queue. False, changing nothing, if the sink can't take it.
  [[nodiscard]] bool expire(Pending& pending, std::string_view reason) noexcept;
  [[nodiscard]] OpsWindow& bucket(const Uuid& account, std::uint8_t venue) noexcept;
  [[nodiscard]] bool has_token(const OrderDetails& details, Nanos now, std::uint8_t cap) noexcept;
  void take_token(const OrderDetails& details, Nanos now) noexcept;
  [[nodiscard]] bool may_be_at_broker(OrderHandle handle) const noexcept;
  void drain_cancels(CancelAll& out) noexcept;
  void drain_modifies() noexcept;
  // Records a held modify's request once its order is acked. False if nothing was recorded: it waits, or it
  // was dropped.
  [[nodiscard]] bool record_held(PendingModify& mod, Nanos now) noexcept;
  // Step one queued modify. false: stop the queue for this poll (the adapter is busy, or nothing later is
  // durable either).
  [[nodiscard]] bool advance_modify(PendingModify& mod, Nanos now) noexcept;
  // Never send it: ends the entry if nothing was recorded or its answer is in, else records kModifyReject
  // with `reason` (retried by poll if the sink is full).
  void withdraw_modify(PendingModify& mod, std::string_view reason) noexcept;
  void withdraw_modifies_of(OrderHandle handle) noexcept;
  // Drops one the OMS took an answer for before it was sent. False, changing nothing, if there is none.
  bool drop_if_answered(PendingModify& mod) noexcept;
  [[nodiscard]] bool ending(OrderHandle handle) const noexcept;
  [[nodiscard]] std::string_view modify_refusal(OrderHandle handle,
                                                const risk::ApprovedModify& approved) const noexcept;
  [[nodiscard]] std::string_view overdue_at(const risk::GateStamp& stamp, bool flagged,
                                            Nanos now) const noexcept;

  Oms* oms_;
  IOrderEventSink* sink_;
  IOrderSender* sender_;
  Venue venue_;
  std::size_t tag_limit_;
  std::size_t capacity_;
  Nanos approval_max_age_;
  Nanos queue_max_age_;
  const ISendLimits* limits_;
  std::vector<Pending> pending_;
  std::vector<PendingModify> mods_;  // reserved at the OMS's capacity: at most one per order
  std::uint64_t modifies_dropped_{0};
  std::uint64_t modifies_answered_unsent_{0};
  std::uint64_t modifies_sent_{0};
  std::uint64_t stale_modify_approvals_{0};
  std::uint64_t changed_modify_approvals_{0};
  // Each order at most once, so reserved at the OMS's capacity. Whether the broker has been asked is the
  // OMS's Order::cancel_asked, which the router sets as each cancel goes out.
  std::vector<OrderHandle> cancels_;
  std::array<SendBucket, kSendBuckets> buckets_{};
  LatencyHistogram approval_to_send_;
  std::uint64_t stale_approvals_{0};
  std::uint64_t expired_in_queue_{0};
  std::uint64_t expired_after_pause_{0};
  std::uint64_t pulled_back_{0};
  PauseWatch pause_;
};

}  // namespace vyuha::oms
