-- The files in the lake name contracts by expired_contract.id, and Upstox lists an expiry for about six months only:
-- dropping these tables would make downloaded bars unreadable for good, and lose contracts nobody can list again.
-- Refuse while there are any.
BEGIN;
DO $$
BEGIN
  IF EXISTS (SELECT 1 FROM dataset WHERE kind = 'options_expired') OR EXISTS (SELECT 1 FROM expired_contract) THEN
    RAISE EXCEPTION 'expired option contracts or datasets exist: this migration cannot be reversed';
  END IF;
END $$;
DROP TABLE IF EXISTS expired_coverage;
DROP TABLE IF EXISTS expired_contract;
ALTER TABLE dataset
  DROP CONSTRAINT dataset_kind_check,
  ADD CONSTRAINT dataset_kind_check CHECK (kind IN ('bars','ticks','option_chain','fundamentals'));
COMMIT;
