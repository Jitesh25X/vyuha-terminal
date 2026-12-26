#include "vyuha/oms/order_router.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <system_error>
#include <utility>

#include "quill/LogMacros.h"
#include "vyuha/util/log.h"

namespace vyuha::oms {

namespace {

constexpr std::string_view kNeverApproved = "RESTARTED_BEFORE_APPROVAL";
constexpr std::string_view kBrokerRejected = "BROKER_REJECTED";

}  // namespace

std::string broker_tag(std::string_view client_order_id, std::size_t limit) {
  std::string out;
  out.reserve(client_order_id.size());
  for (const char c : client_order_id) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      out += c;
    }
  }
  return out.size() > limit ? out.substr(out.size() - limit) : out;
}

namespace {

std::expected<Nanos, Error> parse_ms(std::string_view text, Nanos fallback, std::int64_t max_ms,
                                     std::string_view what) noexcept {
  if (text.empty()) {
    return fallback;
  }
  std::int64_t ms = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), ms);
  if (ec != std::errc{} || end != text.data() + text.size() || ms < 1 || ms > max_ms) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, what});
  }
  return ms * 1'000'000;
}

}  // namespace

std::expected<Nanos, Error> parse_approval_max_age_ms(std::string_view text) noexcept {
  return parse_ms(text, kDefaultApprovalMaxAge, kMaxApprovalMaxAgeMs,
                  "RISK_APPROVAL_MAX_AGE_MS: whole milliseconds, 1 to 10000");
}

std::expected<Nanos, Error> parse_queue_max_age_ms(std::string_view text) noexcept {
  return parse_ms(text, kDefaultQueueMaxAge, kMaxQueueMaxAgeMs,
                  "ORDER_QUEUE_MAX_AGE_MS: whole milliseconds, 1 to 60000");
}

OrderRouter::OrderRouter(Oms& oms, IOrderEventSink& sink, IOrderSender& sender, Venue venue,
                         const RouterConfig& config, const ISendLimits& limits)
    : oms_(&oms),
      sink_(&sink),
      sender_(&sender),
      venue_(venue),
      tag_limit_(config.tag_limit),
      capacity_(config.capacity),
      approval_max_age_(config.approval_max_age),
      queue_max_age_(config.queue_max_age),
      limits_(&limits) {
  pending_.reserve(config.capacity);
  cancels_.reserve(oms.capacity());
  mods_.reserve(oms.capacity());
}

// NOLINTNEXTLINE(bugprone-exception-escape): within the reserved capacity, so push_back can't allocate
std::expected<void, Error> OrderRouter::submit(OrderHandle handle, risk::ApprovedOrder approved,
                                               ISliceHold* hold) noexcept {
  if (pending_.size() >= capacity_) {
    return std::unexpected(Error{ErrorCode::kCapacityExceeded, "router: queue full"});
  }
  if (handle >= oms_->size() || oms_->order(handle).status != OrderStatus::kNew ||
      oms_->order(handle).needs_reconcile) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, "router: order isn't NEW"});
  }
  if (approved.spent()) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, "router: the approval was moved from"});
  }
  if (!(approved.order() == oms_->order(handle).details)) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, "router: the approval is for another order"});
  }
  if (approved.order().is_paper.paper() != (venue_ == Venue::kPaper)) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, "router: paper and live don't mix"});
  }
  if (const Nanos age = oms_->clock().monotonic() - approved.stamp().monotonic;
      age < 0 || age > approval_max_age_ || paused_since(approved.stamp())) {
    const auto rejected =
        oms_->apply(handle, OrderEvent::kRiskReject,
                    {.reason_code = kApprovalStale, .gate = approved.stamp(), .approval_age = age});
    if (!rejected.has_value()) {
      return std::unexpected(rejected.error());  // the sink is full: the order stays NEW
    }
    ++stale_approvals_;
    return std::unexpected(Error{ErrorCode::kApprovalStale, "R-APPROVAL-STALE"});
  }
  const auto recorded = oms_->apply(handle, OrderEvent::kRiskApprove, {.gate = approved.stamp()});
  if (!recorded.has_value()) {
    return std::unexpected(recorded.error());
  }
  pending_.push_back(
      Pending{.handle = handle, .ticket = sink_->pushed(), .approved = std::move(approved), .hold = hold});
  return {};
}

std::size_t OrderRouter::poll() noexcept {
  std::size_t sent = 0;
  drain_refused();
  if (pause_.observe(oms_->clock())) {
    // D-36: the host was paused or the wall clock stepped forward. What waited through it is expired when its
    // turn comes (it may have to wait for its event to be durable), and never sent.
    for (Pending& p : pending_) {
      p.expire_after_pause = !p.sent && !p.done;
    }
    for (PendingModify& m : mods_) {
      m.expire_after_pause = !m.sent && !m.done;
    }
  }
  const Nanos now = oms_->clock().monotonic();
  CancelAll ignored;
  drain_cancels(ignored);  // ahead of new orders: they take the tokens first (D-20)
  drain_modifies();        // then modifies: they reduce or move risk already working, and use tokens too
  for (Pending& next : pending_) {
    if (!next.done && advance(next, now, sent) == Step::kStop) {
      break;
    }
  }
  std::erase_if(pending_, [](const Pending& p) { return p.done; });
  return sent;
}

// NOLINTNEXTLINE(bugprone-exception-escape): the tag fits small-string storage or the engine stops
OrderRouter::Step OrderRouter::advance(Pending& next, Nanos now, std::size_t& sent) noexcept {
  if (!next.sent) {
    if (sink_->durable() < next.ticket || !sink_->healthy()) {
      return Step::kStop;
    }
    drain_refused();  // after durable(): a refused order's events count as durable, and it must not go out
    if (!oms_->can_send(next.handle)) {  // cancelled or otherwise moved on while it waited
      next.done = true;
      return Step::kNext;
    }
    std::string_view ends = overdue(next, now);
    if (ends.empty()) {
      // D-56: asked now, after the OMS has everything the sink refused, so no order of the core loop's calls
      // can let a stopped parent's child out. Before the token: pulling back takes none.
      ask_hold(next);
      if (next.pulled != ISliceHold::Answer::kGo) {
        ends = pulled_reason(next);
      }
    }
    if (!ends.empty()) {
      // A full sink: the next poll tries again, and it is never sent.
      return expire(next, ends) ? Step::kNext : Step::kStop;
    }
    const OrderDetails& details = next.approved.order();
    if (!has_token(details, oms_->clock().monotonic(), limits_->ops_cap(details.account_id))) {
      return Step::kNext;  // waits for a token, and the queue age limit above still applies to it
    }
    // The tag is rebuilt here, not stored per order; a client id is short and this is once per order.
    const std::string tag = broker_tag(details.client_order_id.view(), tag_limit_);
    if (!sender_->send(next.approved, tag)) {
      return Step::kStop;
    }
    const Nanos handed_over = oms_->clock().monotonic();  // when it left, not when this poll began
    take_token(details, handed_over);
    approval_to_send_.record(handed_over - next.approved.stamp().monotonic);
    next.sent = true;
    ++sent;
  }
  const auto recorded = oms_->record_sent(next.handle);
  if (!recorded.has_value() && recorded.error().code == ErrorCode::kCapacityExceeded) {
    return Step::kStop;  // the sink is full: try again on the next poll, and never send again
  }
  next.done = true;  // anything else won't change by retrying, and mustn't hold up the orders behind it
  return Step::kNext;
}

OpsWindow& OrderRouter::bucket(const Uuid& account, std::uint8_t venue) noexcept {
  for (SendBucket& b : buckets_) {
    if (!b.used) {
      b = SendBucket{.account = account, .venue = venue, .used = true};
      return b.window;
    }
    if (b.account == account && b.venue == venue) {
      return b.window;
    }
  }
  return buckets_.back().window;  // more accounts than expected: they share a budget, which is only stricter
}

// An instrument not in the master could be on either exchange, so it needs a token from both and uses both.
bool OrderRouter::has_token(const OrderDetails& details, Nanos now, std::uint8_t cap) noexcept {
  const std::uint8_t venue = limits_->ops_venue(details.instrument_id);
  if (venue != kOpsVenueUnknown) {
    return bucket(details.account_id, venue).has_token(now, cap);
  }
  return bucket(details.account_id, 0).has_token(now, cap) &&
         bucket(details.account_id, 1).has_token(now, cap);
}

void OrderRouter::take_token(const OrderDetails& details, Nanos now) noexcept {
  const std::uint8_t venue = limits_->ops_venue(details.instrument_id);
  if (venue != kOpsVenueUnknown) {
    bucket(details.account_id, venue).take(now);
    return;
  }
  bucket(details.account_id, 0).take(now);
  bucket(details.account_id, 1).take(now);
}

// A pause since the gate approved: the wall clock moved more than kPauseGap past the monotonic one between
// the stamp and now (D-36). Unlike PauseWatch it needs no earlier look, so it holds for an order approved
// before the first poll, and when no poll fell between the gate and now.
bool OrderRouter::paused_since(const risk::GateStamp& stamp) const noexcept {
  const IClock& clock = oms_->clock();
  return (clock.now() - stamp.ts) - (clock.monotonic() - stamp.monotonic) > kPauseGap;
}

std::string_view OrderRouter::overdue(const Pending& pending, Nanos now) const noexcept {
  return overdue_at(pending.approved.stamp(), pending.expire_after_pause, now);
}

std::string_view OrderRouter::overdue_at(const risk::GateStamp& stamp, bool flagged,
                                         Nanos now) const noexcept {
  if (flagged || paused_since(stamp)) {
    return kExpiredAfterPause;
  }
  // ADR-027, on the monotonic clock (D-26). A negative age can't happen, and would expire: fail closed.
  const Nanos queued_for = now - stamp.monotonic;
  return queued_for > queue_max_age_ || queued_for < 0 ? kExpiredInQueue : std::string_view{};
}

bool OrderRouter::expire(Pending& pending, std::string_view reason) noexcept {
  if (!oms_->apply(pending.handle, OrderEvent::kExpire, {.reason_code = reason}).has_value()) {
    return false;
  }
  expired_after_pause_ += reason == kExpiredAfterPause ? 1U : 0U;
  expired_in_queue_ += reason == kExpiredInQueue ? 1U : 0U;
  pulled_back_ += reason == kParentStopped ? 1U : 0U;
  pending.done = true;
  return true;
}

std::string_view OrderRouter::pulled_reason(const Pending& pending) noexcept {
  return pending.pulled == ISliceHold::Answer::kCancelled ? kCancelledInQueue : kParentStopped;
}

void OrderRouter::ask_hold(Pending& pending) noexcept {
  if (pending.pulled == ISliceHold::Answer::kGo && pending.hold != nullptr) {
    pending.pulled = pending.hold->held_back(pending.approved.order());  // then it stays as it is
  }
}

void OrderRouter::hold_as_cancelled(Pending& pending) noexcept {
  if (pending.pulled == ISliceHold::Answer::kGo && pending.hold != nullptr) {
    pending.pulled = ISliceHold::Answer::kCancelled;
    pending.hold->child_cancelled(pending.approved.order());
  }
}

void OrderRouter::release(const ISliceHold& hold) noexcept {
  for (Pending& p : pending_) {
    if (p.hold == &hold) {
      if (p.pulled == ISliceHold::Answer::kGo) {  // a cancel already latched stays what it was
        p.pulled = ISliceHold::Answer::kStopped;
      }
      p.hold = nullptr;
    }
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): a failure here only logs static text
bool OrderRouter::drop_unsent(Pending& pending) noexcept {
  const Order& order = oms_->order(pending.handle);
  if (order.status != OrderStatus::kApproved || order.needs_reconcile) {
    pending.done = true;
    return false;  // storage refused it, or it has moved on: nothing to end
  }
  std::string_view reason = kCancelledInQueue;
  const bool pulled = pending.pulled != ISliceHold::Answer::kGo;
  if (pulled) {  // D-56
    reason = pulled_reason(pending);
    // A slice child (every one is latched by now): queue age and a pause win on every path, so a cancel gives
    // the same reason as a poll. An ordinary queued order is as it was.
    const std::string_view late = overdue(pending, oms_->clock().monotonic());
    reason = late.empty() ? reason : late;
  }
  if (expire(pending, reason)) {
    return true;
  }
  if (pulled) {
    return true;  // stays queued and unsendable until poll can record it
  }
  // A full sink leaves the order APPROVED until the restart rule expires it. Either way it never goes out.
  pending.done = true;
  if (quill::Logger* logger = log::engine(); logger != nullptr) {
    LOG_ERROR(logger, "a cancelled order's expiry couldn't be recorded: the event sink is full");
  }
  return true;
}

bool OrderRouter::may_be_at_broker(OrderHandle handle) const noexcept {
  const Order& order = oms_->order(handle);
  if (order.status == OrderStatus::kNew || is_terminal(order.status)) {
    return false;
  }
  // APPROVED means "maybe" (ADR-025): handed over with SENT not recorded yet, or restored and not reconciled.
  return order.status != OrderStatus::kApproved || order.needs_reconcile ||
         std::ranges::any_of(pending_, [handle](const Pending& p) { return p.sent && p.handle == handle; });
}

// NOLINTNEXTLINE(bugprone-exception-escape): resize only shrinks, so nothing here can throw
void OrderRouter::drain_cancels(CancelAll& out) noexcept {
  std::size_t kept = 0;
  for (const OrderHandle handle : cancels_) {
    const Order& order = oms_->order(handle);
    if (!may_be_at_broker(handle)) {
      continue;  // it finished while it waited
    }
    // A cancel must not be stopped by an account with no cap on file, so it falls back to the default.
    const std::uint8_t cap = limits_->ops_cap(order.details.account_id);
    if (!has_token(order.details, oms_->clock().monotonic(), cap == 0 ? kDefaultOpsCap : cap)) {
      cancels_[kept++] = handle;
      ++out.queued;
      continue;
    }
    ++out.asked;
    const OrderStatus status = order.status;
    if (!sender_->cancel(order)) {
      ++out.failed;
      cancels_[kept++] = handle;  // the adapter sent nothing, so no token is used: the next poll retries
      continue;
    }
    take_token(order.details, oms_->clock().monotonic());
    // The OMS knows the cancel is asked from here on, recorded or not (ADR-029 amendment): no modify is
    // accepted, and the broker's confirm is the requested cancel even if a fill moves the order on first.
    oms_->note_cancel_asked(handle);
    // The request is recorded as the cancel goes out, before any broker answer is applied: from OPEN,
    // PARTIALLY_FILLED and MODIFY_PENDING (ADR-029: the modify stays out). A full order log never holds a
    // cancel back; it only leaves CANCEL_REQUEST unrecorded, and the flag above stands in for it.
    if (status == OrderStatus::kOpen || status == OrderStatus::kPartiallyFilled ||
        status == OrderStatus::kModifyPending) {
      if (!oms_->apply(handle, OrderEvent::kCancelRequest).has_value()) {
        ++out.unrecorded;
      }
    }
  }
  cancels_.resize(kept);
}

void OrderRouter::drain_refused() noexcept {
  Uuid refused;
  while (sink_->try_pop_refused(refused)) {
    oms_->refuse(refused);
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): both vectors are reserved, so nothing here allocates
OrderRouter::CancelAll OrderRouter::cancel_all() noexcept {
  drain_refused();                  // a refusal still in the sink would make a refused order look cancellable
  for (PendingModify& m : mods_) {  // a modify not sent yet never goes ahead of a cancel (D-59)
    if (!m.done && !m.sent) {
      withdraw_modify(m, kModifyWithdrawn);
    }
  }
  // Which parents had already stopped, before this call ends any sibling: the rest were cancelled by it, and
  // held as such even if the sink can't record it yet.
  for (Pending& p : pending_) {
    if (!p.done && !p.sent) {
      ask_hold(p);
    }
  }
  for (Pending& p : pending_) {
    if (!p.done && !p.sent) {
      hold_as_cancelled(p);  // not asked again: the first of them may have stopped the parent by now
    }
  }
  for (Pending& p : pending_) {
    if (!p.done && !p.sent) {
      drop_unsent(p);
    }
  }
  std::erase_if(pending_, [](const Pending& p) { return p.done; });
  cancels_.clear();  // built again: every order once, and the ones not asked yet at the front
  for (const bool already_asked : {false, true}) {
    for (OrderHandle handle = 0; handle < oms_->size(); ++handle) {
      if (oms_->order(handle).cancel_asked == already_asked && may_be_at_broker(handle)) {
        cancels_.push_back(handle);
      }
    }
  }
  CancelAll out;
  drain_cancels(out);
  return out;
}

// NOLINTNEXTLINE(bugprone-exception-escape): reserved for every order, and each is queued at most once
bool OrderRouter::cancel(OrderHandle handle) noexcept {
  drain_refused();               // a refusal still in the sink would make a refused order look cancellable
  withdraw_modifies_of(handle);  // a modify not sent yet never goes ahead of a cancel (D-59)
  for (Pending& p : pending_) {
    if (p.handle == handle && !p.done && !p.sent) {
      ask_hold(p);
      hold_as_cancelled(p);
      return drop_unsent(p);
    }
  }
  if (handle >= oms_->size() || !may_be_at_broker(handle)) {
    return false;
  }
  if (std::ranges::find(cancels_, handle) == cancels_.end()) {
    cancels_.push_back(handle);
  }
  CancelAll ignored;
  drain_cancels(ignored);
  return true;
}

// ---- modify (D-59) ----

// A cancel is queued, asked (recorded or not, and whatever a fill has made the status since) or pending, or
// the order has ended. A refused cancel clears the OMS's flag, so the order can be modified again.
bool OrderRouter::ending(OrderHandle handle) const noexcept {
  const Order& order = oms_->order(handle);
  return is_terminal(order.status) || order.status == OrderStatus::kCancelPending || order.cancel_asked ||
         std::ranges::find(cancels_, handle) != cancels_.end();
}

namespace {
// This approval was given for this order, whatever qty, price and trigger the order has now. Everything else
// about an order is fixed.
[[nodiscard]] bool same_order(const Order& order, const risk::ApprovedModify& approved) noexcept {
  const OrderDetails& after = approved.order();
  OrderDetails expected = order.details;
  expected.qty = after.qty;
  expected.price = after.price;
  expected.trigger_price = after.trigger_price;
  return after == expected && (approved.broker_order_id().empty() || order.broker_order_id.empty() ||
                               approved.broker_order_id() == order.broker_order_id);
}

// The approval's result is what it judged plus what it asks for. RiskGate builds it so; checked all the same.
[[nodiscard]] bool consistent(const risk::ApprovedModify& approved) noexcept {
  const risk::ModifyRequest& request = approved.request();
  risk::ModifyBasis expected = approved.judged();
  expected.qty = request.qty != 0 ? request.qty : expected.qty;
  expected.price = request.price.has_value() ? request.price : expected.price;
  expected.trigger = request.trigger.has_value() ? request.trigger : expected.trigger;
  return request.qty >= 0 && risk::basis_of(approved.order()) == expected;
}

// The order's qty, price or trigger is no longer what the gate judged: what it approved as a cut may now be a
// raise. Fills don't count.
[[nodiscard]] bool changed_since_judged(const Order& order, const risk::ApprovedModify& approved) noexcept {
  return approved.judged() != risk::basis_of(order.details);
}

// NOLINTNEXTLINE(bugprone-exception-escape): only the logger could throw, as in modify()
void log_changed(const Order& order) noexcept {
  if (quill::Logger* logger = log::engine(); logger != nullptr) {
    const auto id = order.details.id.to_chars();
    LOG_WARNING(logger, "a modify approval was refused: order={} changed after the gate judged it",
                std::string_view(id.data(), id.size()));
  }
}
}  // namespace

// Why this approval can't go to this order, as static text; empty if nothing is against it.
std::string_view OrderRouter::modify_refusal(OrderHandle handle,
                                             const risk::ApprovedModify& approved) const noexcept {
  if (approved.spent()) {
    return "router: the modify approval was moved from";
  }
  if (handle >= oms_->size()) {
    return "router: no such order";
  }
  const Order& order = oms_->order(handle);
  if (approved.order().is_paper.paper() != (venue_ == Venue::kPaper)) {
    return "router: paper and live don't mix";
  }
  if (order.needs_reconcile) {
    return "router: a restored order isn't modified before it is reconciled";
  }
  if (order.details.slice_parent.has_value() || order.details.slice.sliced()) {
    return "router: a slice child isn't modified";
  }
  if (order.status != OrderStatus::kSent && order.status != OrderStatus::kOpen &&
      order.status != OrderStatus::kPartiallyFilled) {
    return "router: the order isn't working";
  }
  if (ending(handle)) {
    return "router: the order is being cancelled";
  }
  if (order.modify_out || std::ranges::any_of(mods_, [handle](const PendingModify& m) {
        return m.handle == handle && !m.done && !m.sent;  // a sent one is out only while the OMS says so
      })) {
    return "router: a modify is already out for this order";
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-exception-escape): mods_ is reserved at the OMS's capacity, one entry per order
std::expected<void, Error> OrderRouter::modify(OrderHandle handle, risk::ApprovedModify approved) noexcept {
  drain_refused();
  const auto refuse = [](std::string_view why) {
    return std::unexpected(Error{ErrorCode::kInvalidArgument, why});
  };
  if (const std::string_view why = modify_refusal(handle, approved); !why.empty()) {
    return refuse(why);
  }
  const Order& order = oms_->order(handle);
  if (mods_.size() >= oms_->capacity()) {
    return std::unexpected(Error{ErrorCode::kCapacityExceeded, "router: modify queue full"});
  }
  if (!same_order(order, approved) || !consistent(approved)) {
    return refuse("router: the modify approval is for another order");
  }
  if (changed_since_judged(order, approved)) {
    ++changed_modify_approvals_;
    log_changed(order);
    return std::unexpected(Error{ErrorCode::kApprovalStale, kModifyOrderChanged});
  }
  if (const Nanos age = oms_->clock().monotonic() - approved.stamp().monotonic;
      age < 0 || age > approval_max_age_ || paused_since(approved.stamp())) {
    ++stale_modify_approvals_;
    if (quill::Logger* logger = log::engine(); logger != nullptr) {
      LOG_WARNING(logger, "a modify approval was stale and was refused: nothing was recorded");
    }
    return std::unexpected(Error{ErrorCode::kApprovalStale, "R-APPROVAL-STALE"});
  }
  // An earlier modify of this order that the broker has answered is finished, whether or not a poll has said
  // so yet: it must not be taken for the new one.
  std::erase_if(mods_, [handle](const PendingModify& m) { return m.handle == handle && m.sent; });
  PendingModify mod{.handle = handle, .approved = std::move(approved)};
  if (order.status != OrderStatus::kSent) {
    const risk::ModifyRequest& asked = mod.approved.request();
    const auto recorded = oms_->apply(handle, OrderEvent::kModifyRequest,
                                      {.modified_qty = asked.qty,
                                       .modified_price = asked.price,
                                       .modified_trigger = asked.trigger,
                                       .gate = mod.approved.stamp()});
    if (!recorded.has_value()) {
      return std::unexpected(recorded.error());  // never queued, so never sent
    }
    mod.recorded = true;
    mod.ticket = sink_->pushed();
  }  // a SENT order's modify is held until the ack (D-47): poll records it then
  mods_.push_back(std::move(mod));
  return {};
}

void OrderRouter::withdraw_modify(PendingModify& mod, std::string_view reason) noexcept {
  mod.withdraw = reason;
  if (!mod.recorded || !oms_->order(mod.handle).modify_out) {
    mod.done = true;  // nothing was recorded, or the answer is in already
    ++modifies_dropped_;
    return;
  }
  const auto rejected = oms_->apply(mod.handle, OrderEvent::kModifyReject, {.reason_code = reason});
  if (rejected.has_value() || rejected.error().code != ErrorCode::kCapacityExceeded) {
    mod.done = true;  // a full sink leaves it for the next poll; it is never sent either way
    ++modifies_dropped_;
  }
}

void OrderRouter::withdraw_modifies_of(OrderHandle handle) noexcept {
  for (PendingModify& m : mods_) {
    if (m.handle == handle && !m.done && !m.sent) {
      withdraw_modify(m, kModifyWithdrawn);
    }
  }
}

namespace {
[[nodiscard]] std::string_view modify_expiry(std::string_view order_reason) noexcept {
  return order_reason == kExpiredAfterPause ? kModifyExpiredAfterPause : kModifyExpiredInQueue;
}

// NOLINTNEXTLINE(bugprone-exception-escape): only the logger could throw, as in modify()
void log_answered(const Order& order) noexcept {
  if (quill::Logger* logger = log::engine(); logger != nullptr) {
    const auto id = order.details.id.to_chars();
    LOG_WARNING(logger, "a modify was dropped unsent: order={} already has an answer for it",
                std::string_view(id.data(), id.size()));
  }
}
}  // namespace

// A modify held while its order was SENT: records its request once the order is OPEN (D-47). False if it
// still waits, or was dropped.
bool OrderRouter::record_held(PendingModify& mod, Nanos now) noexcept {
  const Order& order = oms_->order(mod.handle);
  const auto drop = [&] {
    mod.done = true;
    ++modifies_dropped_;
    return false;
  };
  if (ending(mod.handle) || order.status == OrderStatus::kUnknown || order.needs_reconcile ||
      !overdue_at(mod.approved.stamp(), mod.expire_after_pause, now).empty()) {
    return drop();  // the order ended, or it waited too long for its ack
  }
  if (order.status == OrderStatus::kSent) {
    return false;
  }
  // Checked again, because it was held. Nothing changes a SENT order's values today: the ack and a reconcile
  // leave them, and only a modify changes them, which this router refuses while one is held.
  if (changed_since_judged(order, mod.approved)) {
    ++changed_modify_approvals_;
    log_changed(order);
    return drop();
  }
  const risk::ModifyRequest& request = mod.approved.request();
  const auto recorded = oms_->apply(mod.handle, OrderEvent::kModifyRequest,
                                    {.modified_qty = request.qty,
                                     .modified_price = request.price,
                                     .modified_trigger = request.trigger,
                                     .gate = mod.approved.stamp()});
  if (!recorded.has_value()) {
    // A full sink: try again on the next poll. Otherwise the log refused it (ADR-027) or the order moved on,
    // and it won't change by waiting.
    return recorded.error().code == ErrorCode::kCapacityExceeded ? false : drop();
  }
  mod.recorded = true;
  mod.ticket = sink_->pushed();
  return true;
}

// No modify out: the OMS has taken an answer for this one before it was sent (a late or repeated one, or
// recover()'s), so the order is no longer what the gate judged. Dropped, with nothing more to record. A fill
// or a cancel leaves modify_out set. False, changing nothing, if there is no such answer.
//
// It counts as answered only if nothing else had already stopped it. A withdrawal under way and an order that
// is ending or has ended are asked first, because they would have stopped it answered or not, and a cancel
// must not look like a lost race. Queue age isn't: there is no request left out to expire, and the answer is
// why.
bool OrderRouter::drop_if_answered(PendingModify& mod) noexcept {
  const Order& order = oms_->order(mod.handle);
  if (mod.sent || !mod.recorded || order.modify_out) {
    return false;
  }
  const bool only_answered = mod.withdraw.empty() && !ending(mod.handle);
  withdraw_modify(mod, kModifyWithdrawn);
  if (only_answered) {
    ++modifies_answered_unsent_;
    log_answered(order);
  }
  return true;
}

bool OrderRouter::advance_modify(PendingModify& mod, Nanos now) noexcept {
  const Order& order = oms_->order(mod.handle);
  if (mod.sent) {  // the answer comes through the OMS's events
    mod.done = !order.modify_out || is_terminal(order.status);
    return true;
  }
  if (!mod.withdraw.empty()) {
    withdraw_modify(mod, mod.withdraw);
    return true;
  }
  if (!mod.recorded && !record_held(mod, now)) {
    return true;  // dropped, or still waiting: nothing was recorded, so nothing is sent
  }
  if (drop_if_answered(mod)) {
    return true;
  }
  if (ending(mod.handle) || is_terminal(order.status) || order.status == OrderStatus::kUnknown) {
    withdraw_modify(mod, kModifyWithdrawn);
    return true;
  }
  if (order.filled_qty >= order.qty_before_modify ||
      (order.modify_qty != 0 && order.modify_qty <= order.filled_qty)) {
    withdraw_modify(mod, kModifyTooLate);  // nothing left to change: the broker would only refuse it
    return true;
  }
  if (const std::string_view late = overdue_at(mod.approved.stamp(), mod.expire_after_pause, now);
      !late.empty()) {
    withdraw_modify(mod, modify_expiry(late));
    return true;
  }
  if (sink_->durable() < mod.ticket || !sink_->healthy()) {
    return false;  // persist before send (ADR-025); later requests have later tickets
  }
  const OrderDetails& details = mod.approved.order();
  if (!has_token(details, oms_->clock().monotonic(), limits_->ops_cap(details.account_id))) {
    return true;  // waits for a token; the queue age above still applies
  }
  if (!sender_->modify(mod.approved)) {
    return false;
  }
  take_token(details, oms_->clock().monotonic());
  mod.sent = true;
  ++modifies_sent_;
  return true;
}

void OrderRouter::drain_modifies() noexcept {
  const Nanos now = oms_->clock().monotonic();
  bool stopped = false;
  for (PendingModify& m : mods_) {
    if (m.done) {
      continue;
    }
    if (!stopped) {
      stopped = !advance_modify(m, now);
    } else {
      // Behind one that must wait nothing is sent or recorded, but an answered entry has nothing to wait for,
      // and left here it would have its order's next modify refused as already out.
      static_cast<void>(drop_if_answered(m));
    }
  }
  std::erase_if(mods_, [](const PendingModify& m) { return m.done; });
}

OrderRouter::Recovery OrderRouter::unresolved(OrderHandle handle) {
  if (!oms_->raise_mismatch(handle).has_value()) {
    if (quill::Logger* logger = log::engine(); logger != nullptr) {
      LOG_ERROR(logger, "RECON_MISMATCH couldn't be recorded: the event sink is full");
    }
  }
  return Recovery::kUnresolved;
}

namespace {
using BrokerState = BrokerOrderView::State;

[[nodiscard]] bool broker_working(const BrokerOrderView& broker) noexcept {
  return broker.state == BrokerState::kOpen || broker.state == BrokerState::kPartiallyFilled;
}

// BrokerOrderView: a price or trigger that is absent or 0 is one the adapter didn't say.
[[nodiscard]] bool said(const std::optional<Price>& price) noexcept {
  return price.has_value() && price->units() > 0;
}

[[nodiscard]] bool differs(const std::optional<Price>& broker, const std::optional<Price>& ours) noexcept {
  return said(broker) && broker != ours;
}

// The broker names a price or trigger that isn't ours. A MARKET order has no price and an SL-M one neither,
// so one named for them is a difference too.
[[nodiscard]] bool at_other_prices(const OrderDetails& ours, const BrokerOrderView& broker) noexcept {
  return differs(broker.price, ours.price) || differs(broker.trigger_price, ours.trigger_price);
}
}  // namespace

OrderRouter::Recovery OrderRouter::reconcile_unknown(OrderHandle handle, const BrokerOrderView& broker) {
  using State = BrokerOrderView::State;
  const Order& order = oms_->order(handle);
  const std::int32_t qty = order.details.qty;
  const std::int32_t filled = broker.filled_qty;
  // A book that can't be true of this order: a modify or fills we have no record of. Never guess (ADR-024).
  // A price or trigger counts only while the broker still has it working, as in catch_up: later checks would
  // use ours. Only a SENT order becomes UNKNOWN, so no modify can be out for it, and a value the broker
  // didn't give is not asked for (unlike book_settles for an order restored mid-change).
  const bool contradicts = (broker.qty > 0 && broker.qty != qty) || filled < order.filled_qty ||
                           filled > qty || (broker.state == State::kOpen && filled >= qty) ||
                           (broker.state == State::kFilled && filled != qty) ||
                           (broker.state == State::kRejected && filled > 0) ||
                           (broker_working(broker) && at_other_prices(order.details, broker));
  if (contradicts) {
    return unresolved(handle);
  }
  EventDetails details{.broker_order_id = broker.broker_order_id,
                       .fill_price = broker.average_price,
                       .broker_filled_qty = broker.filled_qty};
  OrderEvent event = OrderEvent::kReconcileOpen;
  switch (broker.state) {
    case State::kOpen:  // open with fills is what partly filled means
      event = filled > 0 ? OrderEvent::kReconcilePartial : OrderEvent::kReconcileOpen;
      break;
    case State::kPartiallyFilled:
      event = OrderEvent::kReconcilePartial;
      break;
    case State::kFilled:
      event = OrderEvent::kReconcileFilled;
      break;
    case State::kCancelled:
      event = OrderEvent::kReconcileCancelled;
      break;
    case State::kRejected:
      event = OrderEvent::kReconcileRejected;
      details.reason_code = kBrokerRejected;
      break;
  }
  return oms_->apply(handle, event, details).has_value() ? Recovery::kResolved : unresolved(handle);
}

namespace {
// A row that may hold a change still out at the broker, which a restored order doesn't know about: a
// modify's (the higher qty, the old price), one caught out with a cancel, or one a fill moved on to
// PARTIALLY_FILLED. An OPEN row never does: a modify's request is durable before it is sent (ADR-025).
[[nodiscard]] bool mid_change(OrderStatus status) noexcept {
  return status == OrderStatus::kModifyPending || status == OrderStatus::kCancelPending ||
         status == OrderStatus::kPartiallyFilled;
}

// ADR-029, amended a third time (owner, 2026-11-29): for an order the broker still has working, its book must
// agree with ours on price and trigger, and for one restored mid-change it must say qty, and price and
// trigger where the order type has them. Otherwise recovery holds the order (fail closed).
[[nodiscard]] bool book_settles(const Order& order, const BrokerOrderView& broker) noexcept {
  const OrderDetails& ours = order.details;
  if (at_other_prices(ours, broker)) {
    return false;
  }
  if (!mid_change(order.status)) {
    return true;
  }
  const bool priced = ours.order_type == OrderType::kLimit || ours.order_type == OrderType::kSl;
  const bool triggered = ours.order_type == OrderType::kSl || ours.order_type == OrderType::kSlM;
  return broker.qty > 0 && (!priced || said(broker.price)) && (!triggered || said(broker.trigger_price));
}
}  // namespace

OrderRouter::Recovery OrderRouter::catch_up(OrderHandle handle, const BrokerOrderView& broker) {
  using State = BrokerOrderView::State;
  const OrderStatus before = oms_->order(handle).status;
  if (broker_working(broker) && !book_settles(oms_->order(handle), broker)) {
    return unresolved(handle);
  }
  const bool broker_gave_values =
      broker.qty > 0 || broker.price.has_value() || broker.trigger_price.has_value();
  if (before == OrderStatus::kModifyPending && broker.state != State::kCancelled && broker_gave_values) {
    if (broker.qty > oms_->order(handle).details.qty) {
      return unresolved(handle);  // the row holds the higher of the old and new qty: this one isn't ours
    }
    // The answer to the modify may have been lost in the crash: the book says how it ended.
    if (!oms_->apply(handle, OrderEvent::kModifyConfirm,
                     {.modified_qty = broker.qty,
                      .modified_price = broker.price,
                      .modified_trigger = broker.trigger_price})
             .has_value()) {
      return unresolved(handle);
    }
  } else if ((before == OrderStatus::kOpen || before == OrderStatus::kPartiallyFilled ||
              before == OrderStatus::kCancelPending) &&
             broker.qty > 0 && broker.qty != oms_->order(handle).details.qty) {
    // A modify we have no record of, or one caught out with a cancel (ADR-029: CANCEL_PENDING's row holds the
    // higher qty and restore doesn't know a modify is out): never guess.
    return unresolved(handle);
  }
  const std::int32_t missed = broker.filled_qty - oms_->order(handle).filled_qty;
  if (missed < 0) {
    return unresolved(handle);  // we hold more fills than the broker does
  }
  if (missed > 0 && !oms_->apply(handle, OrderEvent::kFill,
                                 {.broker_order_id = broker.broker_order_id,
                                  .fill_qty = missed,
                                  .fill_price = broker.average_price})
                         .has_value()) {
    return unresolved(handle);
  }
  const OrderStatus status = oms_->order(handle).status;
  if (broker.state == State::kFilled && status != OrderStatus::kFilled) {
    // The broker has it complete and we don't, even with every fill in (a qty we can't see, e.g. a raise
    // refused while a cancel was out): it must not come back working. Blocked, RECON_MISMATCH.
    return unresolved(handle);
  }
  bool settled = true;
  if (broker.state == State::kCancelled) {
    // From MODIFY_PENDING too, directly (ADR-029, amended a third time): no modify answer nobody sent.
    settled = status == OrderStatus::kCancelPending
                  ? oms_->apply(handle, OrderEvent::kCancelConfirm).has_value()
                  : oms_->apply(handle, OrderEvent::kBrokerCancel).has_value();
  } else if (broker.state == State::kRejected) {
    settled = oms_->apply(handle, OrderEvent::kBrokerReject, {.reason_code = kBrokerRejected}).has_value();
  } else if (status == OrderStatus::kCancelPending) {
    settled = oms_->apply(handle, OrderEvent::kCancelReject).has_value();
  } else if (status == OrderStatus::kModifyPending) {
    settled = oms_->apply(handle, OrderEvent::kModifyConfirm).has_value();
  }
  if (!settled) {
    return unresolved(handle);
  }
  return oms_->confirm_reconciled(handle).has_value() ? Recovery::kResolved : Recovery::kUnresolved;
}

OrderRouter::Recovery OrderRouter::recover(OrderHandle handle, IBrokerOrderBook& book) {
  const Order& order = oms_->order(handle);
  const auto looked_up = book.find_by_tag(broker_tag(order.details.client_order_id.view(), tag_limit_));
  if (!looked_up.has_value()) {
    // No answer isn't "not there": expiring on it would disown a live order. It stays blocked: try again.
    if (quill::Logger* logger = log::engine(); logger != nullptr) {
      LOG_ERROR(logger, "recovery: the broker's order book couldn't be read");
    }
    return Recovery::kUnresolved;
  }
  const std::vector<BrokerOrderView>& found = *looked_up;
  if (found.size() > 1) {
    return unresolved(handle);  // never guess which one is ours
  }
  return settle(handle, found.empty() ? nullptr : found.data());
}

OrderRouter::Recovery OrderRouter::settle(OrderHandle handle, const BrokerOrderView* broker) {
  switch (oms_->order(handle).status) {
    case OrderStatus::kNew:
      if (broker != nullptr) {  // it can't have been sent: APPROVED was never durable
        return unresolved(handle);
      }
      return oms_->apply(handle, OrderEvent::kRiskReject, {.reason_code = kNeverApproved}).has_value()
                 ? Recovery::kResolved
                 : Recovery::kUnresolved;
    case OrderStatus::kApproved:
      if (broker ==
          nullptr) {  // never reached the broker, and now it never will. Still blocked if unrecorded.
        return oms_->apply(handle, OrderEvent::kExpire, {.reason_code = kExpiredOnRestart}).has_value()
                   ? Recovery::kResolved
                   : Recovery::kUnresolved;
      }
      // needs_reconcile stays set until the reconcile below lands, so this can't look sendable if the sink is
      // full. The broker has it: a send would be a second copy.
      if (!oms_->record_sent(handle).has_value() ||
          !oms_->apply(handle, OrderEvent::kAckTimeout).has_value()) {
        return Recovery::kUnresolved;
      }
      return reconcile_unknown(handle, *broker);
    case OrderStatus::kSent:
      if (!oms_->apply(handle, OrderEvent::kAckTimeout).has_value()) {
        return Recovery::kUnresolved;
      }
      [[fallthrough]];
    case OrderStatus::kUnknown:
      if (broker != nullptr) {
        return reconcile_unknown(handle, *broker);
      }
      // Handed to the adapter, and the broker has no record: it never arrived, or was dropped. Not re-sent.
      return oms_->apply(handle, OrderEvent::kReconcileRejected, {.reason_code = kReconMismatch}).has_value()
                 ? Recovery::kResolved
                 : Recovery::kUnresolved;
    case OrderStatus::kOpen:
    case OrderStatus::kPartiallyFilled:
    case OrderStatus::kCancelPending:
    case OrderStatus::kModifyPending:
      return broker != nullptr ? catch_up(handle, *broker) : unresolved(handle);
    case OrderStatus::kRiskRejected:
    case OrderStatus::kFilled:
    case OrderStatus::kCancelled:
    case OrderStatus::kBrokerRejected:
    case OrderStatus::kExpired:
      return Recovery::kResolved;
  }
  return Recovery::kUnresolved;
}

}  // namespace vyuha::oms
