import type { PanelProps } from "../../commands/types";
import { useDownloadJobs, useRefreshDatasets } from "../../lib/api/downloads";
import { isStaleJob } from "../../lib/downloads";
import { Builder } from "./Builder";
import { Datasets } from "./Datasets";
import { Jobs } from "./Jobs";

/** DL: historical data downloads (F-RS-1). Builder, jobs with progress and cancel, and what is stored. */
export default function DownloadsPanel({ func }: PanelProps) {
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
            {active.status} {active.done}/{active.total}
          </span>
        )}
      </header>
      {/* One column that scrolls as a whole; side by side once the panel is wide enough. */}
      <div className="flex-1 min-h-0 overflow-auto @3xl:overflow-hidden @3xl:grid @3xl:grid-cols-[26rem_minmax(0,1fr)]">
        <Builder />
        <div className="min-w-0 @3xl:overflow-auto @3xl:border-l border-line">
          <Jobs jobs={jobs} />
          <Datasets />
        </div>
      </div>
    </section>
  );
}
