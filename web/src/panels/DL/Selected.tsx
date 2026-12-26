import { useId, useRef, useState, type KeyboardEvent } from "react";
import { instrumentLabel } from "../../components/MarketPanel";
import { formatQty } from "../../lib/format/num";
import { MAX_INSTRUMENTS } from "../../lib/downloads";
import { BUTTON, useActiveRowInView } from "./ui";
import type { Selection } from "./useSelection";

/** The chosen instruments: one tab stop, arrows to move, Delete to remove. `emptyWith` empties it and moves the focus on. */
export function Selected({ selection, emptyWith }: { selection: Selection; emptyWith: (change: () => void) => void }) {
  const id = useId();
  const [at, setAt] = useState(0);
  const { selected, remove, clear } = selection;
  const active = Math.min(at, selected.length - 1);
  const list = useRef<HTMLUListElement>(null);
  useActiveRowInView(list, active);

  const removeAt = (n: number) => {
    const row = selected[n];
    if (!row) return;
    // Stored as it will be shown, so the highlight stays on its instrument when the list grows again.
    setAt(Math.max(0, Math.min(n < active ? active - 1 : active, selected.length - 2)));
    if (selected.length === 1) emptyWith(clear);
    else remove(row.id);
  };

  const onKeyDown = (e: KeyboardEvent) => {
    const to = { ArrowDown: active + 1, ArrowUp: active - 1, Home: 0, End: selected.length - 1 }[e.key];
    if (to !== undefined) setAt(Math.max(0, Math.min(to, selected.length - 1)));
    else if (e.key === "Delete" || e.key === "Backspace") removeAt(active);
    else return;
    e.preventDefault();
  };

  if (selected.length === 0) return null;
  return (
    <div>
      <div className="flex items-center gap-2 text-muted">
        <span className={`whitespace-nowrap ${selected.length > MAX_INSTRUMENTS ? "text-down" : ""}`}>
          {formatQty(selected.length)} of {MAX_INSTRUMENTS}
        </span>
        <span className="truncate">· Del removes</span>
        <button
          type="button"
          className={`${BUTTON} ml-auto`}
          onClick={() => {
            setAt(0);
            emptyWith(clear);
          }}
        >
          Clear all
        </button>
      </div>
      <ul
        ref={list}
        role="listbox"
        aria-label="Selected instruments"
        tabIndex={0}
        aria-activedescendant={`${id}-${active}`}
        onKeyDown={onKeyDown}
        className="group mt-1 border border-line max-h-28 overflow-auto"
      >
        {selected.map((i, n) => (
          <li
            key={i.id}
            id={`${id}-${n}`}
            role="option"
            aria-selected={n === active}
            className="flex px-1 h-[18px] group-focus:aria-selected:bg-grid"
            onClick={() => setAt(n)}
          >
            <span className="truncate">
              <span className="text-amber">{instrumentLabel(i)}</span> <span className="text-muted">{i.name}</span>
            </span>
            <span
              aria-hidden
              className="ml-auto px-1 text-muted cursor-pointer hover:text-down"
              onClick={(e) => {
                e.stopPropagation(); // the row's own click would move the highlight
                removeAt(n);
              }}
            >
              ×
            </span>
          </li>
        ))}
      </ul>
    </div>
  );
}
