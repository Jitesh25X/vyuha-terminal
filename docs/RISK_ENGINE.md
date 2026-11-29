# Risk Engine

There are two halves:
1. **Pre-trade gate** (C++, in-process in `engine`): synchronous and deterministic, and every order passes through it.
2. **Portfolio analytics** (Python `quant`): asynchronous. It covers Greeks, VaR, scenarios, factors and stress tests, and drives post-trade alerts and auto kill triggers.

The gate never waits on analytics. It uses engine-local state only: positions, marks, limits, a margin cache, kill state and discipline state.

## 1. Limit hierarchy
Scopes: `desk ⊃ account ⊃ trader ⊃ strategy`, plus `instrument` overrides.
For each check, the **most restrictive** applicable limit wins. A trader on two accounts is checked per account *and* at trader level (aggregated across accounts).
Limits are versioned (`LimitSet.version`). Changes hot-reload via gRPC `ReloadLimits`, and every `GateStamp` records the version used.
`hard=true` rejects the order; `hard=false` passes it with a warning (shown in the ticket and logged).

## 2. Limit catalogue (keys for `risk_limit.key`)
| Key | Unit | Default (desk) | Meaning |
|---|---|---|---|
| `max_order_value` | ₹ | 5,00,000 | Notional per order (premium × qty for options) |
| `max_order_qty_lots` | lots | 20 | Per order, before freeze slicing |
| `max_position_lots` | lots | 50 | Abs net per instrument |
| `max_position_notional` | ₹ | 25,00,000 | Abs net notional per underlying (futures at price, options at delta-notional) |
| `max_gross_exposure` | ₹ | 1,00,00,000 | Σ abs notional |
| `max_net_delta_inr` | ₹ | 50,00,000 | Rupee delta |
| `max_net_vega_inr` | ₹/vol-pt | 50,000 | |
| `max_short_option_lots` | lots | 20 | Σ short option lots |
| `naked_short_options` | bool | 0 (disallowed) | 1 allows short options with no cover (D-31) |
| `max_daily_loss` | ₹ | 50,000 | Realised + MTM − costs since session start |
| `max_drawdown_from_peak` | ₹ | 75,000 | Intraday peak P&L − current |
| `max_open_orders` | count | 50 | |
| `ops_cap` | orders/s | 8 | Per account per exchange (hard ceiling 10, from SEBI/NSE threshold) |
| `fat_finger_pct` | % | 5 | Limit price vs LTP deviation, EQ and FUT |
| `fat_finger_pct_opt` | % | 30 | The same, for options |
| `dup_window_ms` | ms | 1,500 | Same account/instrument/side/qty/price within window → reject |
| `margin_buffer_pct` | % | 10 | Required margin × (1 + buffer) ≤ available |
| `min_reward_risk` | ratio | 0 (off) | When > 0, bracket orders need (target−entry)/(entry−stop) ≥ value |
| `loss_streak_lockout_days` | trading days | 0 (off) | After N consecutive losing trading days, block new opening orders for `lockout_length_days` |
| `lockout_length_days` | trading days | 1 | |
| `allow_market_orders` | bool | 1 | |
| `allow_mis_after` | HHMM IST, stored as a number such as 1510 | 15:10 | Block new MIS opening orders after this time |
| `trading_window_start` / `_end` | HHMM IST, stored as a number such as 915 | 09:15 / 15:30 | Outside window: only closing orders (and AMO post-MVP) |

Desk defaults are **seed values for a staging desk**. The owner sets real values in the admin console before going live. Migration 000011 inserts them at desk scope for any key that has no desk row, because a key with no row refuses every order; seeded rows have no `updated_by`.

## 3. Gate rule chain (evaluation order; first hard failure stops)
| # | Code | Rule | Applies to |
|---|---|---|---|
| 1 | `R-KILL` | Any active kill switch in scope with `block` | all intents except kill-generated cancels/flatten |
| 2 | `R-LIVE-DISABLED` | Live order when `LIVE_TRADING_ENABLED=false` or strategy not LIVE | live |
| 3 | `R-ENTITLE` | User mapped to account with `can_trade`; role allows live | all |
| 4 | `R-SESSION` | Account session connected; token valid | live |
| 5 | `R-MKT-HOURS` | Within trading window / allowed session for segment | opening orders |
| 6 | `R-INSTR-BAN` | Instrument in F&O ban: only position-reducing orders allowed | opening |
| 7 | `R-INSTR-RESTRICTED` | Desk restricted list | all |
| 8 | `R-INSTR-EXPIRED` | Contract expired / invalid lot multiple | all |
| 9 | `R-ORDER-SHAPE` | Qty multiple of lot; price on tick grid; required fields per type; MARKET allowed; a buy SL's limit at or above its trigger and a sell SL's at or below it. An F&O order over one lot on a contract with no freeze value is `R-FREEZE-UNKNOWN` (D-51), closing orders included. A single F&O order above the largest lot multiple strictly below the freeze value (never less than one lot) is `R-FREEZE-EXCEEDED` (D-52, D-54); the check-only evaluation of a sliced parent is exempt. That check also skips `R-FREEZE-UNKNOWN` for a parent that only reduces the position, which the slicer sends one lot at a time (D-55); an opening parent, including one whose freeze value leaves no whole lot below it, is never exempt. A full evaluation (`evaluate`) never gets either exemption | all |
| 10 | `R-FAT-FINGER` | Price within `fat_finger_pct` of a fresh LTP (at most 3 s old) and within the circuit band. A live order needs a known band (D-22). SL and SL-M: a buy stop's trigger must be above the LTP and a sell stop's below it, otherwise the reason is `R-TRIGGER-SIDE`; a trigger outside a known circuit band has the reason `R-TRIGGER-BAND`; the trigger must be within `fat_finger_pct` of the LTP; the same stale-LTP rule applies | priced orders and stops |
| 11 | `R-ORDER-VALUE` | `max_order_value`, `max_order_qty_lots` | all |
| 12 | `R-DUP` | Duplicate within `dup_window_ms`: same account, instrument, side, qty, price and trigger. Slices of one intent are exempt from each other (D-24). A full table rejects with `R-DUP-TABLE-FULL` and alerts | all |
| 13 | `R-OPS` | Token at `ops_cap`, per account per exchange. No free token rejects at once (D-21) | all |
| 14 | `R-OPEN-ORDERS` | `max_open_orders` | opening |
| 15 | `R-POSITION` | Post-trade projected position within `max_position_lots/notional`. Rules 15 to 17, 19 and 20 measure with marks, so a live order is refused `R-DATA-MISSING:mark` when the order's own instrument or its underlying has no mark at most 3 s old (the LTP limit), or any other held instrument's mark is older than `RISK_MARK_MAX_AGE_OTHER_MS` (default 60,000 ms), or a mark is from before a pause (D-27) | opening |
| 16 | `R-EXPOSURE` | Projected gross/net exposure within limits | opening |
| 17 | `R-GREEKS` | Projected net delta/vega within limits. Greeks come from quant's cache; older than `RISK_GREEKS_MAX_AGE_MS` (default 15,000 ms) counts as missing: `R-DATA-MISSING:greeks` (D-27, D-28) | opening |
| 18 | `R-SHORT-OPT` | Opening sells of options: held short lots, working sells and the order stay within `max_short_option_lots`. Unless `naked_short_options` is 1 (default 0) the account needs cover: long options of the same underlying, expiry and kind at any strike, or futures (long for calls, short for puts, expiring at or after the option). Cover is compared in units, not lots: long units ≥ short units (D-31, D-39 (11)). Working sells need cover too; working buys are not cover. No cover is `R-SHORT-OPT:no-cover`. **Also every order that takes cover away**, though it reduces a position: selling the covering long option or the hedge future (or buying back a short hedge future) is refused with `R-SHORT-OPT-UNCOVER` if it would leave more short units without cover than before (D-39 (10)). To get flat, close the short first, then the hedge | opening sells of options; any order that removes cover |
| 19 | `R-LOSS-DAILY` | Current daily P&L > −`max_daily_loss` (opening orders blocked once breached; closing allowed) | opening |
| 20 | `R-DRAWDOWN` | Intraday drawdown | opening |
| 21 | `R-MARGIN` | Live orders only (paper skips, D-27). Required × (1 + `margin_buffer_pct`) ≤ available − reserved, from the margin cache. Required: a bought option's premium, the broker's per-lot figure for a future or a sold option, a share's value (D-32, D-39). `reserved` is what approved orders took since the last refresh. A figure older than `RISK_MARGIN_MAX_AGE_MS` (default 30,000) or from before a pause is missing: `R-DATA-MISSING:margin`. A live order over ₹10 lakh is refused the same way until the broker preview exists (M3.5) | opening |
| 22 | `R-DISCIPLINE` | Loss-streak lockout: a user locked through the last day in `discipline_state` can't open. Paper and live have separate streaks and lockouts: a live lockout blocks live orders only, a paper one paper orders only (D-39 (8)). Live orders need the table loaded: `R-DATA-MISSING:discipline`. The bracket reward:risk check lands with brackets in M2.5 (D-33) | opening |

"Opening" = increases absolute position, or lands on the other side of flat (a flip is opening as a whole order; when one is refused the ticket offers to split it into its closing and opening parts, D-38). Position-reducing orders skip rules 14–22, so limits never stop a trader getting flat. The one exception is `R-SHORT-OPT-UNCOVER` (rule 18): a reducing order that would strip the cover from a short option is refused until the short is closed. They still pass 1–13, except rule 1 when the action is a kill-generated cancel or flatten, and rule 2 for a flatten, which runs under a system identity so that it works after a trader's mapping is gone (M2.7). The exception is a Postgres outage: no new order goes out while events aren't durable, including reducing and flatten orders, while cancels still go (ADR-025). Nothing that adds risk is taken in then either: new orders, qty-raising modifies and price or trigger modifies are refused with `ORDER_LOG_UNAVAILABLE`. A queued order whose turn comes more than `ORDER_QUEUE_MAX_AGE_MS` (5 s) after its gate stamp is `EXPIRED_IN_QUEUE`, never sent (ADR-027).

**Projected state** uses current net position + open orders on the same side (worst case) + this intent.

**Implementation notes**
- **Rules 18, 21 and 22** are in `engine/src/risk/scope_rules.cc` (M2.4b), and `risk::all_rules()` is the 22 in chain order: a gate built from it is complete, so it no longer refuses every live order for want of rules. Nothing in the engine builds one until M2.8, and the live-trading switches (invariant 3) are unchanged. R-MARGIN is stateful: its second phase reserves the order's buffered margin until the next broker refresh, so a burst can't spend the same money twice. The cover check walks one underlying's positions for the account (`ScopeBook::cover_view`), at most 16 expiries, in units of the underlying; a futures unit covers one option unit, not once per expiry. The uncover check (`ScopeBook::uncover`) walks the same positions and compares the units left without cover before and after the order: a short uses its own expiry's longs first, then only futures expiring at or after it. Rule 18 is the only rule of 14–22 that `applies()` runs for a reducing order. Lockouts are kept per user and per mode (`DisciplineTable`). `GateDecision::flip_close_qty` is the closing part of a flip.
- **Rules 14–17, 19 and 20** are in `engine/src/risk/scope_rules.cc` (M2.4a), on `risk/scope_book.h`: positions, working orders and P&L per scope, kept current by fills, marks and Greeks. Each limit row is judged against its own scope's total (`LimitSet::for_each_applicable`); a scope's own order count, exposure, delta, vega and P&L are never summed on a check. An instrument-scoped position-lots row is measured across the desk. Exposure, position notional, delta and vega are projected as the scope's total plus the same-side working orders on the instrument and this order, an upper bound. A loss or a drawdown that has reached its limit blocks (D-30). Opening is decided per account and instrument (D-29). A live order is refused with `R-DATA-MISSING:greeks` while an option is held with no Greeks, since the totals leave it out, and a live option order is also refused while any held option's Greeks are stale; a share or future order reads no Greeks (delta 1, no vega) and stale ones never block it (D-28). Marks carry the monotonic time they arrived (`ScopeBook::set_mark`). The order's own instrument and its underlying need one no older than 3 s whether or not they are held; every other held instrument may be up to `RISK_MARK_MAX_AGE_OTHER_MS` old (M2.4c). The rejection's `current` is the id of the instrument whose mark is stale and `limit` the age allowed in milliseconds, for the banner. M2.6 must stamp a mark from every tick, quote-only ticks included, of every instrument that is held, can be ordered, or is an underlying. Instrument rows count only for position lots. A loss or a drawdown is measured from `begin_session`, so what was carried in doesn't hide today's loss. An order that lands on the other side of flat is opening however small the new side (D-38).
- **Rules 1–13** are in `engine/src/risk/rules.cc` (M2.3), and what they read is in `risk/gate_context.h`. Anything not loaded refuses the order: no limit row for a key, no calendar for today, an unknown account or instrument. An unknown instrument is `R-INSTR-EXPIRED`'s to refuse, and so is a master row with no usable lot or tick size. A wrong lot multiple on the order is `R-ORDER-SHAPE`'s.
- **Limits:** the strictest hard limit rejects and the strictest soft limit warns. "Strictest" depends on the key: the longest duplicate window, the latest window start and the earliest window end.
- **The OPS budget:** a token comes back one second after it was used, so no rolling second holds more than the cap. A bucket refilling at `cap`/s from full would allow nearly twice the cap in one second, over the 10 OPS threshold. The gate and the send queue each keep one. NSE and NFO share a budget, as do BSE and BFO: counting a venue's segments together can only be stricter. The budgets run on a monotonic clock (`IClock::monotonic`), so a wall-clock step can't release tokens or hold them back (D-25).
- **Durations:** the approval age, queue age, R-DUP window and LTP age also use the monotonic clock (D-26). LTP age runs from `Tick::recv_mono`, stamped when the frame arrives; exchange time is for display and storage only. The wall clock is left for session hours, absolute expiries, timestamps and display.
- **Send queue (D-20):** `OrderRouter` holds an order with no token, up to the queue age limit. Other accounts' orders go past it. Cancels go first and use tokens too, so cancelling many orders takes `orders / cap` seconds.
- Rules are plain functions, `Outcome (*)(const GateContext&, const OrderDetails&, const GateFacts&) noexcept`, registered in a fixed table of `{RuleCode, fn}` in the order above (`engine/include/vyuha/risk/risk_gate.h`, M2.2). There is no virtual dispatch in the inner loop. `RiskGate::create` refuses a table that's out of order, repeats a code or has an empty slot. The gate attaches the code to each outcome, so a rule can't misreport. A verdict that is neither pass nor warn counts as a reject (fail closed).
- **Incomplete chain:** a gate whose table lacks any of the 22 rules refuses every live order (`is_paper` false) with `R-LIVE-DISABLED`, before any rule runs. Paper orders still go through the rules it has. So until M2.4 finishes the chain, nothing the gate approves can be live.
- **Opening vs reducing:** the gate works this out itself (`GateFacts::opening`); callers don't supply it. Until positions exist (M2.6), every order counts as opening, so every rule runs (fail closed). Property (a) below can only be tested from M2.6.
- **A router refusal after the gate** (owner, 2026-11-09): the gate commits an approved order's OPS token and duplicate entry before `submit`, so an order the router then refuses has still used them. This fails closed, and it stays.
- **Scope attribution** (D-35): trader and strategy positions come from the fills of orders carrying that user or strategy; account and desk from all fills. Fills that arrive only through reconciliation (an order placed directly in the Kite or Upstox app) carry no user or strategy tag, so they count only at account and desk scope, and trader and strategy limits can't see them. Exposure and position notional: equities and futures at abs(qty) × mark, options at delta-notional. The projection adds the same-side working quantity on the same instrument.
- **A pause** (D-36): when the wall clock has moved more than 2 s past the monotonic one (a host or hypervisor pause, or a forward NTP step), the router expires its send queue and refuses an approval that predates it, and the gate marks every cached LTP stale (Greeks and margin from M2.4) until newer data arrives, so any order that prices off an LTP waits for a new tick, reducing ones included. A wall-clock step never loosens a decision; it only triggers these fail-safe actions. It fires when the wall clock is corrected, so staging and production need `makestep 1 -1` in chrony; the window before the correction isn't covered (D-37).
- **Positions at session start** (D-27): loading them is mandatory, with retries. With none loaded every order counts as opening and is refused, and a sticky banner tells the desk: "Positions not loaded — trading blocked. Exit via your broker app if needed."
- **Data a rule needs but doesn't have** (D-27): rules 14 to 22 read per-scope state that later tasks fill, each source with a loaded flag. A live order whose source isn't loaded or is stale is refused with `R-DATA-MISSING:<source>` (`positions`, `pnl`, `margin`, `greeks`); a paper order only for `positions` and `pnl`. Reducing orders skip these rules, except that with no positions loaded every order counts as opening.
- **Stateful rules are two-phase** (owner, 2026-11-08; built in M2.3). Each stateful rule (`R-DUP`, `R-OPS`) has a pure `check()` and a separate `on_approved()`. The gate runs every `check()` first, and only when the whole chain passes does it call `on_approved()` on each. A rejected order never uses up an OPS token or creates a duplicate-window entry. The core thread is the only writer, so there is no race.
- `ApprovedOrder` (`risk/approved_order.h`) holds exactly the `OrderDetails` the gate evaluated and its `GateStamp`. It is `final` and move-only, with a private constructor whose only friend is `RiskGate`. Its move is user-provided and empties the source (`spent()`), which also makes it not trivially copyable, so `std::bit_cast` can't forge one. `IOrderSender::send` takes nothing else. `OrderRouter::submit(handle, ApprovedOrder)` refuses an approval that:
  - is spent;
  - doesn't match the NEW order field for field;
  - is for the other venue (a router is built `Venue::kPaper` or `Venue::kLive`, so a paper flag left at its default can't reach a live sender);
  - is older than `RISK_APPROVAL_MAX_AGE_MS` (default 100 ms; whole ms, 1–10,000), or dated in the future, by the OMS's monotonic clock: evaluating and submitting happen in one pass of the core thread. Unlike the other refusals, this one ends the order: RISK_REJECTED with **`R-APPROVAL-STALE`** and the stamp, audited (`order.approval_stale`) and alerted (`APPROVAL_STALE`, warn) in the same transaction, never retried. Approval-to-send time is a histogram (`vyuha_engine_approval_to_send_seconds`).
  - predates a pause (D-36): its wall age is more than 2 s longer than its monotonic age. The same refusal, `R-APPROVAL-STALE`; the recorded `approval_age_ns` is the monotonic age, so it can be small;

  It then records `APPROVED` with the stamp in `order_event.payload.gate` (`ruleset_version`, `eval_ns`, `ts_ns`) and queues exactly the approved details. The gate copies its rule table and refuses a temporary clock. `tests/compile_fail.cc` (ctest `compile_fail.*`) checks that every route around this fails to compile; `scripts/check-invariants.sh` checks for extra friends and casts.
- **Modify** (D-59, M2.5c1). A change to the qty, price or trigger of a working order goes through `RiskGate::evaluate_modify(ctx, order, request)`, then `OrderRouter::modify`, then `IOrderSender::modify`, like a new order (invariant 1). `risk::ApprovedModify` (`risk/approved_modify.h`) is built exactly like `ApprovedOrder`: `final`, move-only with a user-provided move that empties the source, private constructor, `RiskGate` its only friend, so `std::bit_cast` and copying can't forge one. It holds the order as it would be after the modify (what the gate evaluated), the broker order id the OMS had, the request and the stamp. `tests/compile_fail.cc` has the `MODIFY_*` cases and `scripts/check-invariants.sh` the friend and cast checks. The gate runs the same `run_chain` as `evaluate`, on the post-modify order:
  - **Direction (D-59).** A qty increase is opening if the increase is opening by D-29. A price or trigger change keeps the order's own direction (D-29 with nothing added), so an opening order re-runs the value, exposure and margin rules at the new price and a reducing one skips rules 14 to 22. A qty decrease alone is always reducing; a decrease together with a price or trigger change takes the price rule. With positions not loaded every modify is opening (fail closed, D-27). `R-SHORT-OPT-UNCOVER` applies to a reducing modify as it does to a reducing order. **While the book doesn't count the order** (nothing feeds the working totals until M2.6, so its same-side working quantity is below the order's remaining quantity), the judgement uses the order's own remaining quantity (qty less fills): a price change on an opening order is opening, and a raise is judged on the whole new remainder, so sell 5 raised to sell 14 against a long 10 is the flip it is, not "+9 on top of 10". Once the book counts the order, only the change is judged (the increase, or nothing added), so the order isn't counted twice; M2.6 must make that switch and drop the own-quantity branch, and a trailing stop that exactly closes the position must stay unrefused. Both behaviours are tested.
  - **Rules left out:** `R-DUP` (the same order) and `R-OPEN-ORDERS` (a modify adds no order: counting it again would refuse a price change at the limit). **R-KILL** is left out for a modify that only cuts the quantity, with no price or trigger in the request (D-59, owner 2026-11-28): a cut can only reduce risk, and a block-only kill would otherwise leave a bracket stop oversized. A cut together with a price or trigger (even an unchanged one), a raise and a price-only change are refused `R-KILL` under any kill. The cut is still checked by shape, freeze and `R-OPS`.
  - **Rules that check the new values:** `R-ORDER-SHAPE` (tick grid, lot multiple, freeze quantity, type fields), `R-FAT-FINGER` (price, and the trigger's side and band: `R-TRIGGER-SIDE`, `R-TRIGGER-BAND`) and `R-ORDER-VALUE` see the new qty, price and trigger. `R-OPS` takes a token through the same two-phase `on_approved`, and only on approval. `R-KILL`, `R-SESSION`, `R-LIVE-DISABLED` (an incomplete gate refuses a live modify) and the rest of 1 to 13 apply as to an order. Rules 14 to 22 see the whole post-modify order, an upper bound: once M2.6 counts an order's own quantity in the working total, a modify counts its old quantity twice, so it can only be refused too soon, never let through.
  - **Codes a modify can get:** every `R-*` code of an order except `R-DUP` and `R-OPEN-ORDERS`, and `R-ORDER-SHAPE` for a request that changes nothing, a qty at or below what has filled (that is a cancel), a negative qty, an order that is not SENT, OPEN or PARTIALLY_FILLED, one with a modify already out, a restored order not yet reconciled, or a slice child (not modified for now; bracket legs are not slice children). The router refuses a stale approval with `R-APPROVAL-STALE` but, unlike an order, records nothing (counted apart in `stale_modify_approvals()`). A request that changes nothing or isn't a modify of a working order is refused `R-ORDER-SHAPE` before any rule runs.
  - **The router** records `MODIFY_REQUEST` (status `MODIFY_PENDING`, the gate's stamp in `payload.gate`) before the adapter sees it, and sends once the event is durable and the log healthy (ADR-025), with a token from the account's per-exchange send budget (D-20, ADR-028), after queued cancels and before new orders. One modify is out per order; a second is refused. A modify of a SENT order is held until the ack moves it to OPEN (D-47), then recorded. ADR-027 holds: while the log isn't durable a qty raise or a price or trigger change is refused `ORDER_LOG_UNAVAILABLE`; a cut is recorded and waits. A modify is never sent for an order that is ending (a cancel queued, asked or pending) or has ended: a cancel withdraws a modify not yet sent, recorded as `MODIFY_REJECT` with `MODIFY_WITHDRAWN`, and goes ahead. A cancel asked while a modify is already at the broker (ADR-029) is recorded as `CANCEL_REQUEST` from `MODIFY_PENDING` (status `CANCEL_PENDING`) as the cancel goes out, before any broker answer is applied; a full order log never holds a cancel back. The modify stays out: its late confirm updates qty and price and its reject leaves them, neither changing the status, and the broker's cancel confirm ends the order `CANCELLED` as a requested cancel. The order carries a cancel-asked flag (`Order::cancel_asked`, ADR-029 amendment), set in memory when the router hands a cancel to the adapter, whether or not its `CANCEL_REQUEST` could be recorded, and cleared by the broker's refusal. While it is set no modify is accepted, and the broker's confirm ends the order `CANCELLED` as the requested cancel even after a fill has moved it to `PARTIALLY_FILLED`, or when a full log left it `OPEN` or `MODIFY_PENDING`. The log says who asked (D-56): a requested cancel's event has reason `CANCEL_REQUESTED`; a cancel nobody asked for (an exchange cancel, an IOC remainder, the broker's own terminal) is a broker fact, during a modify too, with reason `BROKER_CANCEL` unless the broker gives one, and the modify's late answer is still applied. A refused cancel returns the order to `MODIFY_PENDING` while the modify is unanswered, else to `PARTIALLY_FILLED` if it has fills, else `OPEN`; one refused after a fill moved the order on is recorded with the status unchanged; a refusal with no reason from the adapter is recorded `CANCEL_REJECTED`, so the log can rebuild the flag (rebuilding it on restart is M2.7). A modify's answer likewise returns an order that has traded to `PARTIALLY_FILLED`, never `OPEN`. On restart recovery, a `CANCEL_PENDING` order's qty is checked against the broker's as an `OPEN` one's is (its row may hold the higher qty of a modify caught out with the cancel, and a restored order doesn't know a modify is out), and an order the broker shows `FILLED` that isn't `FILLED` after its fills are caught up stays blocked with `RECON_MISMATCH`. Recovery fails closed on the broker's values too (ADR-029, amended a third time): for an order the broker still has working, a price or trigger it reports (present and above 0) that differs from ours holds the order, whatever its status; and an order restored mid-change (`MODIFY_PENDING`, `CANCEL_PENDING`, or `PARTIALLY_FILLED`, which a fill during a modify leaves with the raised qty in its row) that the broker still has working is held when the broker gives no qty (`BrokerOrderView::qty` 0 means it didn't say), or no price or trigger where the order type has one (LIMIT and SL a price, SL and SL-M a trigger). An `OPEN` row never holds a change, since a modify's request is durable before it is sent, so it still resolves without them. A restored `MODIFY_PENDING` order whose broker qty is above its row's is held, and one the broker shows `CANCELLED` records only the broker's cancel, with no modify answer. All of these are still reached by `cancel_all`; adapters should report qty, price and trigger. Which cancel a broker's confirm is, the OMS decides (`oms::awaits_cancel_answer`); an adapter's pump only passes it on (the SimBroker's is `plan_for` in `sim_broker.cc`). A second modify is accepted as soon as the OMS has the first one's answer, without waiting for a poll. A modify whose old quantity has filled completely, or that is left with a qty at or below the fills, is withdrawn `MODIFY_TOO_LATE`. One that waits past `ORDER_QUEUE_MAX_AGE_MS` or across a pause is withdrawn `MODIFY_EXPIRED_IN_QUEUE` or `MODIFY_EXPIRED_AFTER_PAUSE`. The broker's answer is `MODIFY_CONFIRM` or `MODIFY_REJECT`; a fill in `MODIFY_PENDING` is recorded as usual.
- `GateContext` holds pre-aggregated per-scope state, updated incrementally on fills and marks. It never iterates all positions per check.
- Each result records `{code, limit, current, hard}`. Messages are rendered outside the hot path.
- Property tests (RapidCheck): (a) a position-reducing order is never rejected by rules 14–22; (b) if every limit is at max value, every well-formed order passes; (c) the gate is pure given the context (same input → same output).

## 4. Kill switch
| Scope | Who can set | Who can release |
|---|---|---|
| desk | risk_manager, admin, auto | risk_manager, admin (re-auth) |
| account | risk_manager, admin, auto | same |
| trader | trader (self), risk_manager, admin, auto | risk_manager, admin |
| strategy | owner, risk_manager, admin, auto | risk_manager, admin |

**Actions:** `block` (always), `cancel` (default on), `flatten` (opt-in).
Flatten sends marketable LIMIT orders at LTP ± `market_protection_pct` and slices at freeze qty. It retries up to 3 times at 2 s intervals, widening the price by 1 tick-band each time, then alerts for manual action.

**Auto triggers** (configurable per scope):
- `R-LOSS-DAILY` breach → block + cancel
- drawdown breach → block + cancel
- broker-reject storm: > 20 rejects / 60 s per account → block that account
- engine/broker disconnect with open positions > 30 s → alert only (flatten would be unsafe without connectivity)
- Postgres event ring > 80% → desk block

**UI:** `Ctrl+Shift+K` opens the kill dialog. Scope is pre-selected to the user's widest permitted scope, and Enter confirms. The release dialog requires re-auth plus a reason.
Zerodha also offers a segment kill switch in the Kite console. Document it as a second, independent safety layer for account holders.

## 5. Discipline rules
Common retail-desk practice, made enforceable:
- **Loss-streak lockout:** paper and live are counted apart: each user has a paper streak and a live streak, paper losses never count toward the live streak, a live lockout blocks live orders only and a paper lockout paper orders only (owner, 2026-11-15). A trading day is "losing" when the day's net P&L (after costs) < 0 for the scope. Streaks count **trading days only**; days with no trades neither break nor extend a streak. After `loss_streak_lockout_days` consecutive losing days, opening orders are blocked for `lockout_length_days` trading days. EOD job updates `discipline_state`.
- **Minimum reward:risk:** when `min_reward_risk` > 0, an opening order *with* a bracket must meet the ratio; one without a bracket, or without a target, is allowed with a warning (D-33). How the entry price is taken for a MARKET or SL-M order is in D-58 (6).
- Lockouts are visible in the status bar and in `RISK`.

## 6. Portfolio analytics (quant)

### 6.1 Pricing
- **Index options (NIFTY, BANKNIFTY, FINNIFTY, MIDCPNIFTY, SENSEX, BANKEX):** Black-76 on the forward. Forward = same-expiry futures price if listed; otherwise synthetic forward from ATM put-call parity (mid prices).
- **Stock options:** Black-Scholes-Merton with continuous dividend yield (0 unless a dividend is known in `corporate_action` before expiry → use escrowed dividend).
- Exercise style: European (NSE index and stock options are European).
- Time to expiry: ACT/365 in years, measured to 15:30 IST on expiry day, with a 1-minute floor.
- Rate: configurable `RISK_FREE_RATE` (default from the RBI policy repo rate, set by admin).
- **IV solve:** Brent's method on [0.001, 5.0], tolerance 1e-8, max 100 iterations. Fall back to bisection. Return NaN (shown as `—`) when price < intrinsic − 1 tick.
- **Greeks** per contract are analytic. Rupee Greeks: delta_inr = Δ × S × qty; gamma_inr per 1% = 0.5 × Γ × (0.01 S)² × qty … (precise definitions in `quant/src/vyuha_quant/pricing/README.md`, written at M5 with test vectors).
- Test vectors: compare with QuantLib in tests only (`quantlib` is a test dependency, not runtime) to 1e-6.

### 6.2 Exposures
- Gross/net notional; futures at price × qty; options at delta-notional.
- Beta-delta: Σ delta_inr × β(underlying vs NIFTY, 1-yr daily, Blume-adjusted). Index options use β = 1 for NIFTY and the measured β for other indices.
- Sector exposure via `instrument.sector` (and the index-weighted sector mix for index derivatives).

### 6.3 VaR
- **Historical (default):** 250 trading days of daily returns of each underlying, plus IV changes (ATM IV series where available; else IV held constant, flagged). Full revaluation of each position under each historical day's shocks, then the 1st/5th percentile of P&L. Horizon 1 day.
- **Parametric:** delta-normal using an EWMA covariance (λ = 0.94) of underlying returns, for quick checks.
- Report component VaR by trader and underlying (Euler allocation on the historical scenarios).
- Monte Carlo VaR is post-MVP.

### 6.4 Scenarios & stress
- **Grid:** spot shocks {−10, −7, −5, −3, −2, −1, 0, +1, +2, +3, +5, +7, +10}% × IV shocks {−30, −20, −10, 0, +10, +20, +30}% (relative), days-forward {0, 1, to-expiry}. Full revaluation.
- **Named historical stress:** replay realised underlying moves and ATM-IV changes from specific dates. The seed list is chosen by the owner at M5 (e.g. the COVID crash weeks of March 2020, general-election result day of 4 June 2024). The engine computes the shocks from stored data; never hard-code shock sizes.
- **Custom:** user-defined per-underlying spot/IV shocks; saved per user.

### 6.5 Unified factor model (Aladdin-style)
- Universe: Nifty 500, daily.
- Factors (MVP): market (NIFTY 500 return), size (log mcap), momentum (12-1 month), short-term reversal (1 month), volatility (1-yr realised), sector dummies (NSE industry classification), plus macro sensitivities from the knowledge graph (`SENSITIVE_TO` betas to USDINR, Brent, 10Y G-sec change) estimated by time-series regression.
- Estimation: daily cross-sectional WLS (weights √mcap), 1-year window. Factor covariance by EWMA (half-life 90 days), plus specific variance.
- Outputs per scope: factor exposures, factor VaR contribution, specific risk share.
- Nightly rebuild job (after 18:00 IST). Results go in `$DATA_LAKE_DIR/factors/<date>/`.
- Value/quality factors need fundamentals, so they're post-MVP.

### 6.6 Refresh cadence & outputs
| Computation | Cadence | Output |
|---|---|---|
| Position Greeks/MTM per scope | 1 s | NATS `risk.summary.*`, ClickHouse `risk_metrics` (1 row/10 s persisted) |
| Desk VaR (historical) | 5 s intraday (scenario matrix cached; only positions change) | same |
| Scenario grid | on demand + 30 s for open `SCN` panels | REST/WS |
| Factor exposures | 60 s (exposures), nightly (model) | REST |

## 7. Reconciliation
- Every 60 s and on reconnect: compare engine open orders and positions with the broker. Mismatch → `RECON_MISMATCH` alert with diff. Broker state wins for positions (engine adjusts and emits a `system` order event). Orders in `UNKNOWN` are resolved from the broker order book.
- EOD (15:45 IST): snapshot `position_eod` with `broker_net_qty`; `reconciled=false` rows alert the risk manager.
