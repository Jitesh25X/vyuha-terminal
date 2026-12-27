import { useEffect, type ReactNode, type RefObject } from "react";
import { downloadErrorText } from "../../lib/downloads";

// Shared bits of the DL panel. The focus ring is the global one (theme/tokens.css).

export const INPUT = "bg-bg border border-line px-1 h-[20px] leading-none text-fg placeholder:text-muted aria-invalid:border-down";
export const BUTTON = "inline-flex items-center border border-line px-2 h-[18px] leading-none whitespace-nowrap hover:text-amber aria-disabled:text-muted aria-disabled:cursor-default";

/** Table header cells. */
export const LEFT = "text-left font-normal pr-4";
export const RIGHT = "text-right font-normal pr-4";

export function Field({ label, children }: { label: string; children: ReactNode }) {
  return (
    <label className="flex flex-col gap-0.5 min-w-0">
      <span className="text-muted">{label}</span>
      {children}
    </label>
  );
}

export function SkeletonRows({ label }: { label: string }) {
  return (
    <div role="status" aria-label={label} className="space-y-1 p-2">
      {[0, 1, 2].map((i) => (
        <div key={i} className="h-[18px] bg-grid animate-pulse" />
      ))}
    </div>
  );
}

export function LoadError({ what, error, onRetry }: { what: string; error: unknown; onRetry: () => void }) {
  return (
    <div role="alert" className="flex flex-wrap items-center gap-2 p-2 text-down">
      <span>
        {what} failed to load — {downloadErrorText(error, "load")}
      </span>
      <button type="button" className={BUTTON} onClick={onRetry}>
        Retry
      </button>
    </div>
  );
}

export function StaleTag() {
  return <span className="border border-warn text-warn px-1">STALE</span>;
}

/**
 * Keeps the active row of a listbox in view when `active` changes, and only then: not on every render, and never by
 * scrolling anything around the box.
 */
export function useActiveRowInView(box: RefObject<HTMLElement | null>, active: number) {
  useEffect(() => {
    const row = box.current?.querySelector('[role="option"][aria-selected="true"]');
    if (!box.current || !row) return;
    const [outer, inner] = [box.current.getBoundingClientRect(), row.getBoundingClientRect()];
    if (inner.top < outer.top) box.current.scrollTop -= outer.top - inner.top;
    else if (inner.bottom > outer.bottom) box.current.scrollTop += inner.bottom - outer.bottom;
  }, [box, active]);
}
