-- name: ListDownloadJobs :many
-- Newest first. A user sees jobs on accounts mapped to them with can_view; @see_all is rbac.SeesAllAccounts.
SELECT j.id, j.account_id, j.requested_by, u.username, j.spec, j.status, j.progress, j.error, j.created_at, j.updated_at,
       COALESCE(m.can_view, false)::boolean AS can_view
FROM download_job j
JOIN app_user u ON u.id = j.requested_by
LEFT JOIN account_user_map m ON m.account_id = j.account_id AND m.user_id = @user_id
WHERE @see_all::boolean OR m.can_view
ORDER BY j.created_at DESC, j.id DESC
LIMIT @lim;

-- name: GetDownloadJob :one
-- With this user's can_view on the job's account; the caller decides (rbac.CanViewDownload).
SELECT j.id, j.account_id, j.requested_by, u.username, j.spec, j.status, j.progress, j.error, j.created_at, j.updated_at,
       COALESCE(m.can_view, false)::boolean AS can_view
FROM download_job j
JOIN app_user u ON u.id = j.requested_by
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
