import { useId, useState } from "react";
import type { PanelProps } from "../../commands/types";
import { useDownloadJobs, useRefreshDatasets } from "../../lib/api/downloads";
import { isStaleJob, jobProgress } from "../../lib/downloads";
import { Builder } from "./Builder";
import { Datasets } from "./Datasets";
import { ExpiredBuilder } from "./ExpiredBuilder";
import { ExpiredDatasets } from "./ExpiredDatasets";
import { Jobs } from "./Jobs";

const KINDS = [
  ["bars", "Instruments"],
  ["options_expired", "Expired index options"],
] as const;
type Kind = (typeof KINDS)[number][0];

/** DL: historical data downloads (F-RS-1). Builders, jobs with progress and cancel, and what is stored. */
export default function DownloadsPanel({ func }: PanelProps) {
  const name = useId();
  const [kind, setKind] = useState<Kind>("bars");
  // Both forms stay mounted, the other one hidden: it keeps its values, and a lookup in it goes on.
  const [expiredOpened, setExpiredOpened] = useState(false);
  const jobs = useDownloadJobs();
  useRefreshDatasets(jobs.data);
  const active = (jobs.data ?? []).find((j) => (j.status === "running" || j.status === "queued") && !isStaleJob(j, jobs.dataUpdatedAt));
  return (
    <section className="@container h-full flex flex-col" aria-label={func}>
      <header className="h-[22px] shrink-0 flex items-center gap-2 px-2 bg-panel-header border-b border-line text-xs whitespace-nowrap overflow-hidden">
        <span className="text-amber font-semibold">{func}</span>
        <span>Data downloads</span>
        {active && (
          <span className="text-accent">
            {active.status} · {jobProgress(active).text}
          </span>
        )}
      </header>
      {/* One column that scrolls as a whole; side by side once the panel is wide enough. */}
      <div className="flex-1 min-h-0 overflow-auto @3xl:overflow-hidden @3xl:grid @3xl:grid-cols-[26rem_minmax(0,1fr)] @3xl:grid-rows-[auto_minmax(0,1fr)]">
        <div role="radiogroup" aria-label="What to download" className="flex flex-wrap gap-x-3 gap-y-1 px-2 pt-2 @3xl:col-start-1">
          {KINDS.map(([value, label]) => (
            <label key={value} className={`flex items-center gap-1 ${kind === value ? "text-amber" : "text-muted"}`}>
              <input
                type="radio"
                name={name}
                className="accent-amber"
                checked={kind === value}
                onChange={() => {
                  setKind(value);
                  if (value === "options_expired") setExpiredOpened(true);
                }}
              />
              {label}
            </label>
          ))}
        </div>
        <Builder hidden={kind !== "bars"} />
        {expiredOpened && <ExpiredBuilder hidden={kind !== "options_expired"} />}
        <div className="min-w-0 @3xl:overflow-auto @3xl:border-l border-line @3xl:col-start-2 @3xl:row-start-1 @3xl:row-span-2">
          <Jobs jobs={jobs} />
          <Datasets />
          <ExpiredDatasets />
        </div>
      </div>
    </section>
  );
}
