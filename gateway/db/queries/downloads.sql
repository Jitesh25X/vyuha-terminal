-- name: ListDownloadJobs :many
-- Newest first. A user sees jobs on accounts mapped to them with can_view; @see_all is rbac.SeesAllAccounts.
-- The CASE keeps a malformed spec from failing the cast, and with it the whole list.
SELECT j.id, j.account_id, j.requested_by, u.username, j.spec, j.status, j.progress, j.error, j.created_at, j.updated_at,
       COALESCE(m.can_view, false)::boolean AS can_view, i.tradingsymbol AS underlying
FROM download_job j
JOIN app_user u ON u.id = j.requested_by
LEFT JOIN instrument i ON i.id =
  CASE WHEN j.spec->>'kind' = 'options_expired' AND j.spec->>'underlying_id' ~ '^[0-9]{1,18}$'
       THEN (j.spec->>'underlying_id')::bigint END
LEFT JOIN account_user_map m ON m.account_id = j.account_id AND m.user_id = @user_id
WHERE @see_all::boolean OR m.can_view
ORDER BY j.created_at DESC, j.id DESC
LIMIT @lim;

-- name: GetDownloadJob :one
-- With this user's can_view on the job's account; the caller decides (rbac.CanViewDownload).
SELECT j.id, j.account_id, j.requested_by, u.username, j.spec, j.status, j.progress, j.error, j.created_at, j.updated_at,
       COALESCE(m.can_view, false)::boolean AS can_view, i.tradingsymbol AS underlying
FROM download_job j
JOIN app_user u ON u.id = j.requested_by
LEFT JOIN instrument i ON i.id =
  CASE WHEN j.spec->>'kind' = 'options_expired' AND j.spec->>'underlying_id' ~ '^[0-9]{1,18}$'
       THEN (j.spec->>'underlying_id')::bigint END
LEFT JOIN account_user_map m ON m.account_id = j.account_id AND m.user_id = @user_id
WHERE j.id = @id;

-- name: GetDownloadJobStatus :one
SELECT status FROM download_job WHERE id = @id;

-- name: CancelDownloadJob :execrows
-- The downloader reads the status between requests and stops. A finished job is never changed.
UPDATE download_job SET status = 'cancelled', updated_at = now()
WHERE id = @id AND status IN ('queued', 'running');

-- name: FailQueuedDownloadJob :execrows
-- For a start that failed. Only from queued: a job that did start, or was cancelled, is left alone.
UPDATE download_job SET status = 'failed', error = @error::text, updated_at = now()
WHERE id = @id AND status = 'queued';

-- name: ListDatasets :many
-- The catalogue of bars. Never the paths or hashes.
SELECT d.instrument_id::bigint AS instrument_id, i.tradingsymbol, i.exchange, d.interval::text AS interval, d.source,
       min(d.from_ts)::timestamptz AS from_ts, max(d.to_ts)::timestamptz AS to_ts,
       sum(d.row_count)::bigint AS row_count, count(*)::bigint AS files
FROM dataset d
JOIN instrument i ON i.id = d.instrument_id
WHERE d.kind = 'bars' AND d.interval IS NOT NULL
  AND (sqlc.narg(instrument_id)::bigint IS NULL OR d.instrument_id = sqlc.narg(instrument_id)::bigint)
  AND (sqlc.narg(bar_interval)::text IS NULL OR d.interval = sqlc.narg(bar_interval)::text)
GROUP BY d.instrument_id, i.tradingsymbol, i.exchange, d.interval, d.source
ORDER BY i.tradingsymbol, i.exchange, d.instrument_id, d.interval, d.source
LIMIT @lim;

-- name: ListExpiredDatasets :many
-- The catalogue of expired options: one row per file, which is one underlying, expiry, interval and source. The expiry
-- is only in the path. It stays text here: a cast would fail the whole list on one bad row. A path without a month and
-- day is left out; a day its month doesn't have (02-31) is left out by the caller, so it still counts towards the limit.
-- Never the paths or hashes.
-- A re-listed index has several ids, so the id sorts last: its expiries stay in one order.
SELECT d.id, d.instrument_id::bigint AS underlying_id, i.tradingsymbol AS underlying, e.expiry, d.interval::text AS interval,
       d.source, COALESCE(n.contracts, 0)::bigint AS contracts, d.from_ts, d.to_ts, d.row_count
FROM dataset d
JOIN instrument i ON i.id = d.instrument_id
CROSS JOIN LATERAL (SELECT COALESCE(substring(d.path from 'expiry=(\d{4}-(?:0[1-9]|1[0-2])-(?:0[1-9]|[12]\d|3[01]))'), '')::text AS expiry) e
LEFT JOIN (
  SELECT c.source, c.underlying_id, to_char(c.expiry, 'YYYY-MM-DD') AS expiry, v.interval, count(DISTINCT v.contract_id) AS contracts
  FROM expired_coverage v
  JOIN expired_contract c ON c.id = v.contract_id
  GROUP BY c.source, c.underlying_id, c.expiry, v.interval
) n ON n.source = d.source AND n.underlying_id = d.instrument_id AND n.expiry = e.expiry AND n.interval = d.interval
WHERE d.kind = 'options_expired' AND d.interval IS NOT NULL AND e.expiry <> ''
ORDER BY i.tradingsymbol, e.expiry DESC, d.interval, d.source, d.instrument_id
LIMIT @lim;
