import { memo, useRef, useState } from "react";
import { instrumentLabel } from "../../components/MarketPanel";
import { useDatasets } from "../../lib/api/downloads";
import type { DataInterval, Dataset, Instrument } from "../../lib/api/types";
import { DATASETS_LIMIT, datasetSpan, datasetsMayBeCut } from "../../lib/downloads";
import { formatQty } from "../../lib/format/num";
import { SymbolSearch } from "./SymbolSearch";
import { BUTTON, Field, INPUT, LoadError, SkeletonRows, StaleTag } from "./ui";

const LEFT = "text-left font-normal pr-4";
const RIGHT = "text-right font-normal pr-4";

const Table = memo(function Table({ rows }: { rows: Dataset[] }) {
  return (
    <table aria-label="Datasets" className="w-full tabular-nums whitespace-nowrap">
      <thead className="text-muted">
        <tr>
          <th className={`${LEFT} pl-2`}>Instrument</th>
          <th className={LEFT}>Interval</th>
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
            <tr key={`${d.instrument_id}/${d.interval}/${d.source}`} className="border-t border-grid h-[18px]">
              <td className="pl-2 pr-4">
                <span className="text-amber">{d.tradingsymbol}</span> <span className="text-muted">{d.exchange}</span>
              </td>
              <td className="pr-4">{d.interval}</td>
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

/** What the data lake holds: one row per instrument, interval and source. */
export function Datasets() {
  const [interval, setBars] = useState<DataInterval | "">("");
  const [instrument, setInstrument] = useState<Instrument>();
  const [search, setSearch] = useState("");
  const box = useRef<HTMLInputElement>(null);
  const q = useDatasets(interval || undefined, instrument?.id);
  const lost = q.isError && q.data !== undefined;
  const filtered = interval !== "" || instrument !== undefined;
  return (
    <section aria-label="Stored data" className="pb-2">
      <div className="flex items-center gap-2 px-2 pt-2">
        <h3 className="text-amber">Stored data</h3>
        {q.data && <span className="text-muted">{formatQty(q.data.length)} datasets</span>}
        {lost && <StaleTag />}
      </div>
      <div className="flex flex-wrap items-end gap-2 px-2 py-1">
        <div className="w-52">
          <SymbolSearch
            label="Show one symbol"
            placeholder={instrument ? instrumentLabel(instrument) : "all symbols"}
            inputRef={box}
            value={search}
            onChange={setSearch}
            onPick={(i) => {
              setInstrument(i);
              setSearch("");
            }}
          />
        </div>
        <Field label="Show interval">
          <select className={INPUT} value={interval} onChange={(e) => setBars(e.target.value as DataInterval | "")}>
            <option value="">all</option>
            <option value="day">day</option>
            <option value="1minute">1minute</option>
          </select>
        </Field>
        {instrument && (
          <button
            type="button"
            className={BUTTON}
            onClick={() => {
              setInstrument(undefined);
              box.current?.focus();
            }}
          >
            {instrumentLabel(instrument)} × show all
          </button>
        )}
      </div>
      {q.data && datasetsMayBeCut(q.data) && (
        <p role="status" className="px-2 text-warn">
          Only the first {formatQty(DATASETS_LIMIT)} are shown and there may be more: narrow it down by symbol or interval.
        </p>
      )}
      {q.isError && <LoadError what="Stored data" error={q.error} onRetry={() => void q.refetch()} />}
      {q.isPending && <SkeletonRows label="Loading stored data" />}
      {q.data?.length === 0 && <p className="px-2 text-muted">{filtered ? "Nothing stored for this filter." : "Nothing stored yet: start a download."}</p>}
      {q.data && q.data.length > 0 && (
        <div tabIndex={0} role="group" aria-label="Datasets, scrollable" className={`overflow-x-auto ${lost ? "opacity-50" : ""}`}>
          <Table rows={q.data} />
        </div>
      )}
    </section>
  );
}
