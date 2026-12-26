import { instrumentLabel } from "../../components/MarketPanel";
import type { Resolution, SymbolProblem } from "../../lib/symbolList";
import { BUTTON } from "./ui";
import type { Selection } from "./useSelection";

const names = (ps: readonly SymbolProblem[]) => ps.map((p) => p.token.text).join(", ");

const outcome = (w: Resolution) =>
  `${w.token.text} is ${w.kind === "found" ? w.instruments.map(instrumentLabel).join(", ") : w.kind === "ambiguous" ? "listed more than once" : "not a name"}`;

/** Symbols without a single match: choose, retry or dismiss each. `settle` makes the change and moves the focus on. */
export function Problems({ selection, settle }: { selection: Selection; settle: (change: () => void) => void }) {
  const { problems, progress, choose, dismiss, retry, takeWords } = selection;
  const unknown = problems.filter((p) => p.kind === "unknown");
  const failed = problems.filter((p) => p.kind === "failed");
  const ambiguous = problems.filter((p) => p.kind === "ambiguous");
  const partial = problems.filter((p) => p.kind === "partial");
  const onNse = ambiguous.flatMap((problem) => {
    const nse = problem.candidates.filter((i) => i.exchange === "NSE");
    return nse.length === 1 ? [{ problem, instrument: nse[0]! }] : [];
  });
  const act = (change: () => void) => () => settle(change);
  if (problems.length === 0) return null;
  return (
    <div role="group" tabIndex={-1} aria-label="Symbols to settle" className="border border-warn p-1 space-y-1 max-h-40 overflow-auto">
      {unknown.length > 0 && (
        <div>
          <span className="text-warn">No instrument is called </span>
          <span className="break-words">{names(unknown)}</span>{" "}
          <button type="button" className={BUTTON} onClick={act(() => dismiss(unknown))}>
            Leave out {unknown.length}
          </button>
        </div>
      )}
      {failed.length > 0 && (
        <div>
          <span className="text-down">Lookup failed for </span>
          <span className="break-words">{names(failed)}</span>{" "}
          <button type="button" className={BUTTON} aria-disabled={progress !== undefined} onClick={act(() => retry(failed))}>
            Retry {failed.length}
          </button>{" "}
          <button type="button" className={BUTTON} onClick={act(() => dismiss(failed))}>
            Leave out {failed.length}
          </button>
        </div>
      )}
      {partial.map((p) => (
        <div key={p.token.text} className="space-y-0.5">
          <div>
            <span className="text-warn">No instrument is called </span>
            {p.token.text}. <span className="text-muted">Word by word: {p.words.map(outcome).join("; ")}.</span>
          </div>
          <div className="flex flex-wrap gap-1">
            <button type="button" className={BUTTON} aria-label={`Leave out ${p.token.text}`} onClick={act(() => dismiss([p]))}>
              Leave out
            </button>
            <button type="button" className={BUTTON} aria-label={`Take ${p.token.text} word by word`} onClick={act(() => takeWords(p))}>
              Take word by word
            </button>
          </div>
        </div>
      ))}
      {onNse.length > 1 && (
        <button type="button" className={BUTTON} onClick={act(() => choose(onNse))}>
          Use NSE for {onNse.length} listed more than once
        </button>
      )}
      {ambiguous.map((p) => (
        <div key={p.token.text} className="flex flex-wrap items-center gap-1">
          <span className="text-warn">{p.token.text}: which one?</span>
          {p.candidates.map((i) => (
            <button key={i.id} type="button" className={BUTTON} onClick={act(() => choose([{ problem: p, instrument: i }]))}>
              {instrumentLabel(i)}
            </button>
          ))}
          <button type="button" className={BUTTON} aria-label={`Leave out ${p.token.text}`} onClick={act(() => dismiss([p]))}>
            Leave out
          </button>
        </div>
      ))}
    </div>
  );
}
