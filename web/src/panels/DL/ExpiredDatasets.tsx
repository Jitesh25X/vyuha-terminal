import { memo } from "react";
import { useExpiredDatasets } from "../../lib/api/downloads";
import type { ExpiredOptionsDataset } from "../../lib/api/types";
import { DATASETS_LIMIT, datasetSpan, datasetsMayBeCut } from "../../lib/downloads";
import { formatQty } from "../../lib/format/num";
import { LEFT, LoadError, RIGHT, SkeletonRows, StaleTag } from "./ui";

const Table = memo(function Table({ rows }: { rows: ExpiredOptionsDataset[] }) {
  return (
    <table aria-label="Stored expired options" className="w-full tabular-nums whitespace-nowrap">
      <thead className="text-muted">
        <tr>
          <th className={`${LEFT} pl-2`}>Index</th>
          <th className={LEFT}>Expiry</th>
          <th className={LEFT}>Interval</th>
          <th className={RIGHT}>Contracts</th>
          <th className={LEFT}>First bar (IST)</th>
          <th className={LEFT}>Last bar (IST)</th>
          <th className={RIGHT}>Rows</th>
          <th className={LEFT}>Source</th>
        </tr>
      </thead>
      <tbody>
        {rows.map((d) => {
          const span = datasetSpan(d);
          return (
            <tr key={`${d.underlying_id}/${d.expiry}/${d.interval}/${d.source}`} className="border-t border-grid h-[18px]">
              <td className="pl-2 pr-4 text-amber">{d.underlying}</td>
              <td className="pr-4">{d.expiry}</td>
              <td className="pr-4">{d.interval}</td>
              <td className="pr-4 text-right">{d.contracts > 0 ? formatQty(d.contracts) : <span className="text-warn">0, incomplete</span>}</td>
              <td className="pr-4">{span.from}</td>
              <td className="pr-4">{span.to}</td>
              <td className="pr-4 text-right">{formatQty(d.row_count)}</td>
              <td className="pr-4">{d.source}</td>
            </tr>
          );
        })}
      </tbody>
    </table>
  );
});

/** The expired options in the data lake: one row per index, expiry, interval and source. */
export function ExpiredDatasets() {
  const q = useExpiredDatasets();
  const lost = q.isError && q.data !== undefined;
  return (
    <section aria-label="Expired options in store" className="pb-2">
      <div className="flex items-center gap-2 px-2 pt-2 pb-1">
        <h3 className="text-amber">Stored expired options</h3>
        {q.data && <span className="text-muted">{formatQty(q.data.length)} datasets</span>}
        {lost && <StaleTag />}
      </div>
      {q.data && datasetsMayBeCut(q.data) && (
        <p role="status" className="px-2 text-warn">
          Only the first {formatQty(DATASETS_LIMIT)} are shown and there may be more.
        </p>
      )}
      {q.isError && <LoadError what="Stored expired options" error={q.error} onRetry={() => void q.refetch()} />}
      {q.isPending && <SkeletonRows label="Loading stored expired options" />}
      {q.data?.length === 0 && <p className="px-2 text-muted">No expired options stored yet.</p>}
      {q.data && q.data.length > 0 && (
        <>
          <p className="px-2 pb-1 text-muted">Contracts are those recorded as downloaded: fewer than are stored while an expiry is incomplete.</p>
          <div tabIndex={0} role="group" aria-label="Stored expired options, scrollable" className={`overflow-x-auto ${lost ? "opacity-50" : ""}`}>
            <Table rows={q.data} />
          </div>
        </>
      )}
    </section>
  );
}
