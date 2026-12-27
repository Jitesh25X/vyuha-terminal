# Strategy SDK, Data Downloads & Backtesting

## 1. Historical data downloads (`quant/src/vyuha_quant/data`)
- Job spec: `{account_id, instruments | index, interval, from, to, include_expired}`. The source broker comes from the account. The download uses that account's API session (data entitlement required).
- **Chunking:** each broker caps the date range per request by interval. Keep the caps in `data/limits.py` as a table, each entry with a source URL and verification date. **Verify against current official docs at implementation time.** Known at writing: Upstox V3 historical candles provide minute/hour data from Jan 2022 and day/week/month data from Jan 2000. Kite caps the days per request per interval.
- **Rate limiting:** `aiolimiter` per account, using the documented per-second/minute limits minus 20% headroom. Back off on HTTP 429 (exponential, max 5 tries).
- **Resumability:** progress cursor saved in `download_job.progress` after each chunk. Restart continues from the cursor.
- **Expired index options** (`data/expired.py`): a job of its own kind, `{kind: "options_expired", underlying_id, interval, expiry_from, expiry_to, days_before_expiry, strike_min, strike_max}`. Upstox's expired-instruments endpoints list expiries and contracts and serve their candles. They need the Upstox Plus plan (`BROKER_PLAN_REQUIRED` without it) and list about six months of expiries. Stored under `options_expired/`.
  - **Range:** expiries before today, at most 200 days apart. Candles run from `days_before_expiry` (0–90 calendar days, default 7) before the expiry to the expiry. Strikes are optional, inclusive and decimal strings.
  - **Size:** listing contracts needs the token, so `total` is 0 and `estimated_minutes` null until the run has listed them. Progress counts contracts.
  - **No survivorship bias:** one bad row in a contract list fails the job before anything is stored. So does a stored contract that has changed (strike, type, lot or underlying) or is missing from the list, and a stored expiry in the range that Upstox no longer lists although it still lists an earlier one. If the range starts before the earliest expiry Upstox lists, the job goes on and records `earliest_expiry_listed`; if no expiry is left, it fails with `EXPIRIES_NOT_AVAILABLE`.
  - **Proven days:** a trading day is proven for an expiry when any of its contracts has an in-session bar on it, stored bars included. Only proven days are recorded as done; a contract without bars there didn't trade. Any other trading day is asked for again by every later job, so a wider job fills what an earlier one left open. Each contract gets one range, from its first open day to its last, so recorded days between two open ones are asked for again too (a stored bar is never changed). A day the calendar has closed is never recorded and never asked for on its own; if it becomes a session, every contract is asked for it.
  - **Empty replies:** when only bars from earlier runs prove a day, this run's empty replies may just mean that Upstox lost it. Before recording them, the job asks again for stored bars on such days: one request per expiry and run, for the contract with the most of them. If a day comes back empty, the job records nothing for the contracts that returned nothing, nor those days for the others, and ends `DOWNLOAD_INCOMPLETE`. One request can't check every day, so a broker hole on a day that only another contract has stored can still pass as "didn't trade".
  - **Gaps:** what an unproven day means depends on where it is. Days before the expiry's first bar don't fail the job, because it may not have been listed yet; a broker hole there looks the same, so they are counted (`days_before_first_bar`). A later day is counted (`days_without_bars`) and ends the job `DOWNLOAD_INCOMPLETE` if it asked for 10 or more contracts of that expiry. An expiry without a bar on any trading day, or a day with candles only outside the session (a special session missing from `exchange_holiday`), ends it `DOWNLOAD_INCOMPLETE` at any size. If the calendar has that day as closed, add the session before running again: the next run doesn't ask for a closed day and can end `done` without it.
  - **Known limit:** a day permanently missing at Upstox can't be cleared by hand yet (`download known-gap` is for bars jobs), so a job that covers it stays incomplete.
  - **Resuming:** contract lists are read again; proven days already recorded are not. A re-run adds 0 bars, and makes 0 candle requests when every trading day is proven. A kill loses at most one batch of 25 contracts, plus the days that run's own replies had not proven by then.
  - **`LAKE_MISMATCH`:** before the first candle request, each expiry's file is compared with its `dataset` row and its contracts. The job is refused, with nothing changed, if the file is missing, unreadable or has fewer rows than catalogued, if downloads are recorded without a `dataset` row, or if the file holds a contract the database doesn't know. While the job runs, the file's row count is checked again before each write and before the expiry's last record: if rows have gone, the job stops there with the same error, writes nothing more and keeps what it had recorded. Nothing is repaired automatically. The operator restores the lake files and the database that belong together (the log names the file), then runs the job again.
  - **Memory:** measured peak about 1.2 GB for one expiry of 250 contracts × 64 days of 1-minute bars. Each write reads and rewrites the expiry's whole file.
- **Validation per chunk:** monotonic timestamps; no bars outside the session (09:15–15:30 IST, plus special sessions from `exchange_holiday`); OHLC sanity (low ≤ open/close ≤ high); duplicates dropped. Gaps are logged, not filled.
- **Corporate actions:** raw prices are stored. Adjusted series = raw × cumulative `price_factor` for dates before each `ex_date`, applied on read (`adjusted=true`).
- Output: Parquet (layout in `DATA_MODEL.md §5`) plus a `dataset` row, and optionally loaded into ClickHouse `bars` for fast charting.

## 2. Strategy SDK (`quant/sdk/vyuha/strategy`)
```python
from decimal import Decimal
from vyuha.strategy import Strategy, Bar, Tick, OrderUpdate, Fill, Context, Param, indicators as ta

class SmaCross(Strategy):
    """Reference strategy: SMA crossover on 1-minute bars, one position per symbol."""
    params = {
        "fast": Param(int, default=10, min=2, max=200),
        "slow": Param(int, default=30, min=5, max=400),
        "lots": Param(int, default=1, min=1, max=10),
        "stop_pct": Param(float, default=0.5, min=0.1, max=5.0),
    }
    interval = "1m"

    def on_start(self, ctx: Context) -> None:
        for iid in ctx.universe:
            ctx.subscribe_bars(iid, self.interval)
        self.fast = {i: ta.SMA(self.p.fast) for i in ctx.universe}
        self.slow = {i: ta.SMA(self.p.slow) for i in ctx.universe}

    def on_bar(self, ctx: Context, bar: Bar) -> None:
        f = self.fast[bar.instrument_id].update(bar.close)
        s = self.slow[bar.instrument_id].update(bar.close)
        if f is None or s is None:
            return
        pos = ctx.position(bar.instrument_id)
        lot = ctx.instrument(bar.instrument_id).lot_size
        if f > s and pos.net_qty <= 0:
            ctx.buy(bar.instrument_id, qty=self.p.lots * lot - pos.net_qty, order_type="MARKET",
                    bracket=ctx.bracket_pct(stop_pct=self.p.stop_pct))
        elif f < s and pos.net_qty > 0:
            ctx.sell(bar.instrument_id, qty=pos.net_qty, order_type="MARKET")

    def on_fill(self, ctx: Context, fill: Fill) -> None:
        ctx.log.info("filled", fill=fill)
```

### 2.1 Lifecycle callbacks
`on_start(ctx)`, `on_bar(ctx, bar)`, `on_tick(ctx, tick)`, `on_order(ctx, update)`, `on_fill(ctx, fill)`, `on_timer(ctx, name)`, `on_session(ctx, event)` (pre_open/open/close), `on_stop(ctx)`.

### 2.2 Context API (identical in all modes)
- **Data:** `subscribe_bars`, `subscribe_ticks`, `history(iid, interval, n)`, `quote(iid)`, `option_chain(underlying, expiry)`, `instrument(iid)`, `universe`, `now()` (IST-aware; simulated in backtest).
- **Orders:** `buy`, `sell`, `order(intent)`, `modify`, `cancel`, `cancel_all`, `bracket_pct`, `bracket_abs`. Each returns an `OrderHandle` with a status future.
- **State:** `position(iid)`, `positions()`, `pnl()`, `cash()`, `open_orders()`.
- **Utility:** `schedule(name, at|every)`, `log` (structured), `metrics.gauge/counter`, `params` (`self.p`).
- **Indicators:** `ta.SMA, EMA, RSI, ATR, BBands, MACD, VWAP, SuperTrend, Donchian`. These are incremental O(1)-update classes, with vectorised Polars equivalents for research (`ta.vec.*`).

### 2.3 Sandbox
Strategy code runs in a separate process (`strategy_host`) with:
- an import allow-list (`vyuha.strategy`, `math`, `statistics`, `decimal`, `datetime`, `collections`, `itertools`, `functools`, `dataclasses`, `typing`, `numpy`, `polars`, `numba`); everything else raises `ImportError`
- no network: the process only reaches the engine via a local Unix socket provided by the host
- CPU-time and RSS limits (rlimits)
- a code hash stored in `strategy_version.code_sha256`, with the running hash checked at start.

### 2.4 Modes
| Mode | Clock | Data | Broker | Risk gate |
|---|---|---|---|---|
| `backtest` | Simulated (event-driven) | Parquet/ClickHouse bars or recorded ticks | `SimBroker` (in-process `vyuha_core`) | Same C++ gate, via nanobind, with backtest limits |
| `paper` | Wall clock | Live ticks | `SimBroker` in engine | Engine gate |
| `live` | Wall clock | Live ticks | Kite/Upstox adapters | Engine gate + strategy limits |

## 3. Backtest engine
- Event queue ordered by `(ts, priority, seq)` where priority is `market data < timers < order events`. Deterministic: same inputs + seed → identical outputs (CI checks a byte hash of `trades.parquet`).
- **Bar fill models:**
  - `next_open` (default): orders created in `on_bar(t)` fill at bar t+1's open ± slippage.
  - `intrabar_ohlc`: LIMIT/SL orders are checked against bar t+1's high/low. The path assumption is O→H→L→C if close ≥ open, else O→L→H→C. When stop and target are both touched in one bar, the stop is assumed to hit first (conservative).
  - `close` (opt-in, flagged in report): fill at the same bar's close.
- **Tick fill model:** LIMIT fills when the trade price crosses through the limit. At touch, it fills with probability `queue_fill_prob` (default 0.3, seeded RNG). MARKET fills at opposite best + `slippage_ticks`.
- **Partial fills:** optional `max_participation` (default 10% of bar volume). The excess carries to later bars.
- **Session rules:** MIS auto-square-off at the configured time (default 15:20 IST) at the bar close. F&O expiry: open positions settle at the expiry close/settlement price (cash-settled index; stock F&O physical-settlement flag is reported as a warning).
- **Lot sizes** are as of the trade date (from the versioned instrument master). Strike/expiry universe: use only contracts that existed on that date (no survivorship bias for expired options).
- **Look-ahead guards:** data access in `on_bar(t)` is limited to ≤ t. `history()` never returns the forming bar. Indicator classes can't peek.

## 4. Sweeps & walk-forward
- Grid sweep over `params` (max 500 combos per job). Jobs run in parallel via NATS work-queue workers.
- Walk-forward: rolling `train_days`/`test_days`. Pick the best params on train by the chosen objective (default Sharpe), evaluate on test, and stitch the out-of-sample equity curve.
- The report flags overfitting risk: number of combinations tried, and in-sample vs out-of-sample Sharpe decay. Deflated Sharpe ratio is post-MVP.

## 5. Indian cost model (`quant/src/vyuha_quant/costs`)
Charges are computed per fill from `cost_schedule`, on the rates in force on the fill's IST trade date. Turnover is price × quantity, which for options is the premium. Amounts are `Decimal` in ₹ from end to end.

| Component | Basis | Applies to |
|---|---|---|
| Brokerage | Per executed order: flat, or % of turnover up to a cap, by broker/segment/product | all |
| STT | % of turnover (equity: by delivery vs intraday and side; futures: sell side; options: premium on sell, intrinsic value on exercise) | all |
| Exchange transaction charges | % or ₹ per crore of turnover (premium for options), by exchange/segment; on BSE also by share group and option underlying | all |
| SEBI turnover fee | ₹ per crore of turnover | all |
| Stamp duty | % of buy-side turnover, by segment/product | buy |
| IPFT (NSE) | ₹ per crore of turnover, on top of the exchange charge; nil on BSE | all |
| GST | % of the components the row lists in `applies_to`: brokerage, exchange charge, IPFT and DP charge, plus the SEBI fee from 2022-07-18 | all |
| DP charge | flat per scrip per day | CNC sells |

**Rates are data, not code.**
- `costs/schedule.csv` holds every rate with its `source_url`, dates and a `note` where a source or date is weak. `vyuha-quant costs seed` loads it: one transaction, audited, safe to repeat. The file is the truth for unverified rows: new and changed ones are written unverified, and any that aren't in the file are deleted, with their contents in the audit log.
- A verified row keeps its sign-off, and the seed can change it in one way only: give an open row the end date in the file, when nothing else differs (owner, 2026-12-26 (M4.2)). That is how a rate is replaced: end the old row in the file and add the new one, which arrives unverified, so live P&L stops at its start date until it is signed off. Any other difference on a verified row, or two rows that would apply to one charge on one day, stops the seed without changing anything. Verified rows the file doesn't have are reported.
- **Limit:** these commands can't correct the days a verified row already covers. Nothing changes silently, but the row stays in use as signed off. A corrected rate, end date or source for that row stops the seed. A corrected identifying column (e.g. its `underlying`) may not: the corrected row is added, and the wrong one stays in use and is only listed under `verified_not_in_schedule`. Ending an open row and adding a successor replaces it from a later date only; it is for a real rate change, not a correction. Correcting a verified row needs a procedure the owner approves.
- `vyuha-quant costs verify --user NAME [--component C] [--broker B]` records that an admin has checked the rates against their sources. It signs only rows that match the packaged file exactly, and refuses if an unverified row asked for doesn't. It lists the rows it signed. Live P&L asks for `require_verified=True`, which refuses unverified rows. The caller always chooses: there is no default.
- `pct_*` rates are fractions (0.1 % = 0.001), `per_crore` rates are ₹ per 1,00,00,000, and `flat_*` rates are ₹. Dates are inclusive. 2022-01-01 is where the covered history starts, not when those rates began.
- Before 2024-10-01 exchanges charged volume slabs; the rate used is the flat one brokers charged clients (owner, 2026-12-26 (M4.2)).

**Lookup.** The most specific row wins: one that sets product, share group or underlying beats one that leaves it NULL. A missing rate, or two rows that fit equally well, is an error that names the key and date; no other rate is used instead. A charge that is really nil is a row with rate 0. `underlying` is the index name, or `STOCK` for every single-stock contract. Broker `sim` has no rates: paper trading passes the broker profile it wants.

**Per fill.** Charges are kept unrounded. Brokerage is worked out on the order's cumulative turnover and each fill gets the increase, so an order costs the same however it was filled. A freeze-quantity slice is an order of its own.

**Exercise at expiry** is a separate event, not a sell fill: the long holder pays STT on intrinsic value and nothing else. Only options on the indices known to settle in cash (`CASH_SETTLED_INDICES`) can be exercised.

**Daily contract note** (one account, one IST day). STT and stamp duty round to the nearest rupee per contract and every other component to the paisa, half up (`ROUND_HALF_UP`). The total adds up the rounded STT and stamp duty of each contract; the other components are summed unrounded over the day and rounded once. Intraday STT is charged on the sell price, though Zerodha's example uses the day's average of buy and sell prices. All of this is *provisional* until checked against a real contract note (owner, 2026-12-26 (M4.2)). The DP charge is returned apart from the total because brokers debit it from the ledger, not on the note.

**Known gaps** (the engine raises an error):
- BSE cash before 2022-12-01, except groups X, XT, Z, ZP, SS, ST, M, MT, TS and MS; groups NS and NT before 2027-01-01.
- BSE futures and options before 2023-05-24; SENSEX and BANKEX options from 2023-11-01 to 2024-05-12; SENSEX50 and stock options before 2024-10-01.
- Upstox delivery and intraday brokerage before 2025-03-15, and its DP charge before 2024-11-01.
- Exercise of a stock option, under `STOCK` or its own symbol, or of an index not on the list: physical settlement (its brokerage and delivery STT) is not modelled, so it is refused until that is specified (owner, 2026-12-26 (M4.2)).

**Not modelled** (the engine doesn't notice):
- A CNC buy and sell of the same share on one day is charged as delivery.
- The lower DP charge for women first holders; Zerodha's extra ₹20 per order on F&O cash shortfall; Upstox's Plus plan.
- Upstox's price of ₹10 per API order to 2025-12-31: Upstox costs up to that date may be overstated by up to ₹10 an order (owner, 2026-12-26 (M4.2)).
- Physical settlement of a stock future held to expiry, which the engine never sees: its brokerage and delivery STT.
- The NSE waiver on Nifty India FPI 150 contracts, and call-and-trade or auto square-off fees.
- BSE-exclusive scrips in groups E, F, FC, G, GC, W and T are charged ₹375 per crore, though BSE's notice gives that rate for non-exclusive scrips only; the rows carry a note (owner, 2026-12-26 (M4.2)).

Tests: one hand-calculated contract note per segment (EQ delivery, EQ intraday, futures, options buy, options sell) must match to ₹0.01. The backtest report shows total costs and a per-component breakdown, plus "costs as % of gross P&L".

## 6. Metrics (definitions in `quant/src/vyuha_quant/backtest/metrics.py`)
CAGR; annualised volatility (√252 × daily stdev); Sharpe (excess over `RISK_FREE_RATE`, daily, annualised); Sortino (downside deviation); max drawdown (₹ and %) and duration; Calmar; win rate; average win/loss; profit factor; expectancy in ₹ and in R (R = initial risk per trade from bracket stop, when present); exposure % (time in market); turnover; number of trades; average holding time; longest losing streak (in trading days); cost breakdown; monthly returns table; best/worst day.

## 7. Reference strategies (shipped, used as golden tests)
- `sma_cross` (equity, 1m bars): golden results committed under `quant/tests/golden/`.
- `orb_breakout` (opening-range breakout on index futures, 5m bars).
- `short_straddle_with_stop` (weekly index options; uses expired-options data; per-leg stop %).

Golden tests fail on any metric drift > 1e-9 unless the PR updates the golden file and explains why.
