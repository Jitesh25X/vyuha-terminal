-- M4.2 (owner, 2026-12-26): BSE rates vary by share group and by option underlying, GST rows name the
-- components they are charged on, and exercised options pay STT on intrinsic value. Dates are inclusive.
-- No row is changed: if an existing one breaks a constraint, the migration fails and it must be corrected.
-- The table-wide grants in 000001 cover the new columns.
ALTER TABLE cost_schedule
  ADD COLUMN share_group text,                    -- BSE equity group; NULL = any
  ADD COLUMN underlying  text,                    -- futures and options; NULL = any
  ADD COLUMN applies_to  text[],                  -- the components a pct_of_components row is charged on
  ADD COLUMN note        text,                    -- e.g. 'start date not sourced'
  DROP CONSTRAINT cost_schedule_basis_check,
  ADD CONSTRAINT cost_schedule_basis_check
    CHECK (basis IN ('pct_turnover','pct_premium','pct_intrinsic','flat_per_order','flat_per_scrip_day','pct_of_components','per_crore')),
  ADD CONSTRAINT cost_schedule_share_group_scope
    CHECK (share_group IS NULL OR (exchange = 'BSE' AND segment = 'EQ')),
  ADD CONSTRAINT cost_schedule_underlying_scope
    CHECK (underlying IS NULL OR segment IN ('FUT','OPT')),
  ADD CONSTRAINT cost_schedule_applies_to_basis
    CHECK (CASE WHEN basis = 'pct_of_components' THEN applies_to IS NOT NULL AND cardinality(applies_to) > 0
                ELSE applies_to IS NULL END),
  -- Every component except gst. A NULL element is refused too: it is contained in nothing.
  ADD CONSTRAINT cost_schedule_applies_to_known
    CHECK (applies_to <@ ARRAY['brokerage','stt','exchange_txn','sebi_fee','stamp_duty','ipft','dp_charge']),
  -- Postgres sorts NaN above every number, so it has to be refused by name.
  ADD CONSTRAINT cost_schedule_rate_not_negative CHECK (rate >= 0 AND rate <> 'NaN'),
  ADD CONSTRAINT cost_schedule_cap_positive CHECK (cap IS NULL OR (cap > 0 AND cap <> 'NaN')),
  ADD CONSTRAINT cost_schedule_effective_range CHECK (effective_to IS NULL OR effective_to >= effective_from),
  ADD CONSTRAINT cost_schedule_verified_pair CHECK ((verified_by IS NULL) = (verified_at IS NULL)),
  -- One rate per key and start date. Overlapping date ranges are refused by the seed, not here.
  ADD CONSTRAINT cost_schedule_key UNIQUE NULLS NOT DISTINCT
    (broker, exchange, segment, product, component, basis, side, share_group, underlying, effective_from);
