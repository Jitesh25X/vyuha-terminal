-- M4.1b phase 2 (F-RS-1): expired index options. Contracts as the broker lists them after expiry, and which date
-- ranges of each a download has finished. Rows are never updated: bars belong to the contract as it was.
BEGIN;

CREATE TABLE expired_contract (
  id            bigserial PRIMARY KEY,
  source        broker_kind NOT NULL,
  underlying_id bigint NOT NULL REFERENCES instrument(id),
  expiry        date NOT NULL,
  strike        numeric(18,4) NOT NULL CHECK (strike > 0 AND strike <> 'NaN'),  -- Postgres sorts NaN above all numbers
  option_type   option_type NOT NULL,
  broker_key    text NOT NULL,                  -- opaque: the broker documents no format
  tradingsymbol text NOT NULL,
  lot_size      int NOT NULL CHECK (lot_size > 0),  -- as of the contract, for backtests
  weekly        boolean NOT NULL,
  raw           jsonb NOT NULL,                 -- the broker's row, decimals as strings; tick_size has no stated unit
  created_at    timestamptz NOT NULL DEFAULT now(),
  UNIQUE (source, broker_key, expiry),
  UNIQUE (source, underlying_id, expiry, strike, option_type)
);

-- A range counts even when the contract has no bars in it: a strike that didn't trade.
CREATE TABLE expired_coverage (
  contract_id bigint NOT NULL REFERENCES expired_contract(id),
  interval    text NOT NULL,
  from_date   date NOT NULL,
  to_date     date NOT NULL,
  job_id      uuid NOT NULL REFERENCES download_job(id),
  created_at  timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (contract_id, interval, from_date, to_date),
  CHECK (from_date <= to_date)
);

-- Never 'bars': those are grouped by instrument_id, which here is the underlying index.
ALTER TABLE dataset
  DROP CONSTRAINT dataset_kind_check,
  ADD CONSTRAINT dataset_kind_check
    CHECK (kind IN ('bars','ticks','option_chain','fundamentals','options_expired'));

GRANT SELECT, INSERT ON expired_contract, expired_coverage TO vyuha_app;
GRANT USAGE ON SEQUENCE expired_contract_id_seq TO vyuha_app;
GRANT SELECT ON expired_contract, expired_coverage TO vyuha_readonly;

COMMIT;
