-- DELETES the rows the 000001 table can't hold, and their verification with them (re-seed after migrating up):
--   * basis 'pct_intrinsic', which the old basis check refuses;
--   * rows with a share_group or underlying: without the column, one group's or index's rate would apply to all;
--   * rows with applies_to: without the column, what they are charged on is lost.
-- Notes on the rows that stay are lost.
DELETE FROM cost_schedule
WHERE basis = 'pct_intrinsic' OR share_group IS NOT NULL OR underlying IS NOT NULL OR applies_to IS NOT NULL;

ALTER TABLE cost_schedule
  DROP CONSTRAINT cost_schedule_key,
  DROP CONSTRAINT cost_schedule_verified_pair,
  DROP CONSTRAINT cost_schedule_effective_range,
  DROP CONSTRAINT cost_schedule_cap_positive,
  DROP CONSTRAINT cost_schedule_rate_not_negative,
  DROP CONSTRAINT cost_schedule_applies_to_known,
  DROP CONSTRAINT cost_schedule_applies_to_basis,
  DROP CONSTRAINT cost_schedule_underlying_scope,
  DROP CONSTRAINT cost_schedule_share_group_scope,
  DROP CONSTRAINT cost_schedule_basis_check,
  ADD CONSTRAINT cost_schedule_basis_check
    CHECK (basis IN ('pct_turnover','pct_premium','flat_per_order','flat_per_scrip_day','pct_of_components','per_crore')),
  DROP COLUMN note,
  DROP COLUMN applies_to,
  DROP COLUMN underlying,
  DROP COLUMN share_group;
