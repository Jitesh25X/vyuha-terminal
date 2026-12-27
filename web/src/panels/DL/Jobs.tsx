import type { UseQueryResult } from "@tanstack/react-query";
import { useState } from "react";
import { useBrokerAccounts } from "../../lib/api/brokers";
import { JOBS_LIMIT, useCancelDownload } from "../../lib/api/downloads";
import type { DataJob, DataJobStatus } from "../../lib/api/types";
import { downloadErrorText, isStaleJob, jobError, jobProgress } from "../../lib/downloads";
import { expiredScope, expiredTitle, missingData } from "../../lib/expiredOptions";
import { formatQty } from "../../lib/format/num";
import { formatIstMinute } from "../../lib/format/time";
import { accountLabel } from "./AccountField";
import { BUTTON, LoadError, SkeletonRows, StaleTag } from "./ui";

const COLOR: Record<DataJobStatus, string> = {
  queued: "text-warn",
  running: "text-accent",
  done: "text-up",
  failed: "text-down",
  cancelled: "text-muted",
};

function Progress({ job }: { job: DataJob }) {
  const { text, pct } = jobProgress(job);
  if (pct === undefined) return <span>{text}</span>;
  return (
    <span className="flex items-center gap-2">
      <span role="progressbar" aria-label="Progress" aria-valuenow={Math.round(pct)} aria-valuemin={0} aria-valuemax={100} aria-valuetext={text} className="w-24 h-2 bg-grid">
        <span className={`block h-full ${job.status === "failed" ? "bg-down" : job.status === "cancelled" ? "bg-muted" : "bg-accent"}`} style={{ width: `${pct}%` }} />
      </span>
      <span>{text}</span>
    </span>
  );
}

function JobRow({ job, stale, account }: { job: DataJob; stale: boolean; account: string }) {
  const cancel = useCancelDownload();
  // A job may end while its Cancel button has the focus: the button then stays until the focus leaves it.
  const [focused, setFocused] = useState(false);
  const off = !job.can_cancel || cancel.isPending;
  const error = job.error === null ? undefined : jobError(job.error);
  const expired = job.kind === "options_expired";
  const missing = missingData(job);
  const gaps = job.status === "done" && missing.length > 0; // a green DONE would say that all is there
  const what = expired ? `${expiredTitle(job)}, ${job.interval}, expiries` : job.interval;
  return (
    <li aria-label={`Job ${job.status}${gaps ? " with gaps" : ""}, ${what} ${job.from} to ${job.to}`} className="border-b border-grid px-2 py-1 tabular-nums">
      <div className="flex flex-wrap items-center gap-x-3 min-h-[20px]">
        <span className={`w-20 font-semibold ${gaps ? "text-warn" : COLOR[job.status]}`}>{job.status.toUpperCase()}</span>
        {gaps && <span className="border border-warn text-warn px-1">WITH GAPS</span>}
        {stale && <StaleTag />}
        <Progress job={job} />
        <span title="Bars added by the latest run only; earlier runs of a resumed job are not counted">
          {formatQty(job.new_bars)} <span className="text-muted">new bars, latest run</span>
        </span>
        {(job.can_cancel || focused) && (
          <button
            type="button"
            className={`${BUTTON} ml-auto`}
            aria-disabled={off}
            aria-label={`Cancel ${expired ? what : `${job.interval} download`} ${job.from} to ${job.to}`}
            onFocus={() => setFocused(true)}
            onBlur={() => setFocused(false)}
            onClick={() => {
              if (!off) cancel.mutate(job.id);
            }}
          >
            {cancel.isPending ? "Cancelling…" : job.can_cancel ? "Cancel" : "Ended"}
          </button>
        )}
      </div>
      <div className="flex flex-wrap gap-x-3 text-muted">
        {expired && <span className="text-amber">{expiredTitle(job)}</span>}
        <span className="text-fg">
          {job.interval} {expired && "expiries "}
          {job.from} → {job.to}
        </span>
        {expired ? (
          <span>{expiredScope(job)}</span>
        ) : (
          <span>
            {formatQty(job.instrument_count)} instrument{job.instrument_count === 1 ? "" : "s"}
          </span>
        )}
        <span>{account}</span>
        <span>by {job.requested_by}</span>
        <span title={`Last change ${formatIstMinute(new Date(job.updated_at))} IST`}>created {formatIstMinute(new Date(job.created_at))} IST</span>
      </div>
      {stale && <p className="text-warn">Its start was interrupted, so it won&apos;t run. Cancel it, or the next download clears it.</p>}
      {missing.map((text) => (
        <p key={text} className="text-warn break-words">
          {text}
        </p>
      ))}
      {error && (
        <p className="text-down break-words">
          {error.text} {error.code && <span className="text-muted">({error.code})</span>}
        </p>
      )}
      {cancel.error && (
        <p role="alert" className="text-down">
          {downloadErrorText(cancel.error, "cancel")}
        </p>
      )}
    </li>
  );
}

export function Jobs({ jobs }: { jobs: UseQueryResult<DataJob[]> }) {
  const accounts = useBrokerAccounts();
  const label = (id: string) => {
    const a = accounts.data?.find((x) => x.id === id);
    return a ? accountLabel(a) : `account ${id.slice(0, 8)}`;
  };
  const lost = jobs.isError && jobs.data !== undefined;
  return (
    <section aria-label="Jobs">
      <div className="flex items-center gap-2 px-2 py-1">
        <h3 className="text-amber">Jobs</h3>
        <span className="text-muted">newest first{jobs.data?.length === JOBS_LIMIT ? `, the latest ${JOBS_LIMIT} only` : ""}</span>
        {lost && <StaleTag />}
        <button type="button" className={`${BUTTON} ml-auto`} onClick={() => void jobs.refetch()}>
          Refresh
        </button>
      </div>
      {jobs.isError && <LoadError what="Jobs" error={jobs.error} onRetry={() => void jobs.refetch()} />}
      {jobs.isPending && <SkeletonRows label="Loading jobs" />}
      {jobs.data?.length === 0 && <p className="px-2 pb-2 text-muted">No downloads yet on the accounts you can see.</p>}
      {jobs.data && jobs.data.length > 0 && (
        <ul aria-label="Download jobs" className={`border-t border-grid ${lost ? "opacity-50" : ""}`}>
          {jobs.data.map((j) => (
            <JobRow key={j.id} job={j} stale={isStaleJob(j, jobs.dataUpdatedAt)} account={label(j.account_id)} />
          ))}
        </ul>
      )}
    </section>
  );
}
