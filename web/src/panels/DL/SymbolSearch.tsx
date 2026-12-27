import { useEffect, useId, useRef, useState, type ClipboardEvent, type KeyboardEvent, type Ref } from "react";
import { instrumentLabel } from "../../components/MarketPanel";
import { useInstrumentSearch } from "../../lib/api/downloads";
import type { Instrument } from "../../lib/api/types";
import { isPastedList } from "../../lib/symbolList";
import { Field, INPUT, useActiveRowInView } from "./ui";

const DEBOUNCE_MS = 150;

interface Props {
  label: string;
  placeholder: string;
  value: string;
  onChange: (text: string) => void;
  onPick: (i: Instrument) => void;
  /** Enter with no match to pick: the text is one name, spaces and all. */
  onName?: (text: string) => void;
  /** A pasted list. The box doesn't keep it. */
  onList?: (text: string) => void;
  indicesOnly?: boolean;
  inputRef?: Ref<HTMLInputElement>;
}

/** Instrument search box: type, up/down to choose, Enter to pick, Esc to close. */
export function SymbolSearch({ label, placeholder, value, onChange, onPick, onName, onList, indicesOnly = false, inputRef }: Props) {
  const listId = useId();
  const [open, setOpen] = useState(false);
  const [active, setActive] = useState(0);
  const [query, setQuery] = useState("");
  const text = value.trim();
  useEffect(() => {
    const t = setTimeout(() => setQuery(text), DEBOUNCE_MS);
    return () => clearTimeout(t);
  }, [text]);
  const search = useInstrumentSearch(query, indicesOnly);
  const settled = query === text; // never offer matches for text that has since changed
  const hits = (settled && search.data) || [];
  const shown = open && text !== "";
  const popup = useRef<HTMLDivElement>(null);
  useActiveRowInView(popup, active);

  /** Reopening starts at the top again: Enter must never pick a row the user can't see. */
  const close = () => {
    setOpen(false);
    setActive(0);
  };

  const pick = (i: Instrument) => {
    onPick(i);
    setActive(0);
  };

  const onKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Enter") {
      e.preventDefault(); // never submits the form
      const hit = shown ? hits[active] : undefined;
      if (hit) pick(hit);
      else if (text) onName?.(text);
    } else if (e.key === "Escape" && shown) {
      e.preventDefault();
      close();
    } else if ((e.key === "ArrowDown" || e.key === "ArrowUp") && hits.length > 0) {
      e.preventDefault();
      setOpen(true);
      if (shown) setActive((a) => (a + (e.key === "ArrowDown" ? 1 : hits.length - 1)) % hits.length);
    }
  };

  // A one-line box would join pasted lines into one word.
  const onPaste = (e: ClipboardEvent) => {
    const pasted = e.clipboardData.getData("text");
    if (!onList || !isPastedList(pasted, text === "")) return;
    e.preventDefault();
    onList(pasted);
  };

  return (
    <div className="relative">
      <Field label={label}>
        <input
          ref={inputRef}
          role="combobox"
          aria-expanded={shown}
          aria-controls={listId}
          aria-autocomplete="list"
          aria-activedescendant={shown && hits[active] ? `${listId}-${active}` : undefined}
          className={`${INPUT} uppercase placeholder:normal-case`}
          placeholder={placeholder}
          spellCheck={false}
          autoComplete="off"
          value={value}
          onChange={(e) => {
            onChange(e.target.value);
            setActive(0);
            setOpen(true);
          }}
          onBlur={close}
          onKeyDown={onKeyDown}
          onPaste={onPaste}
        />
      </Field>
      {shown && (
        // Not a Tab stop, which a scrolling box is by default: Tab would close it with the focus inside.
        <div ref={popup} tabIndex={-1} className="absolute z-20 inset-x-0 top-full bg-panel-header border border-line max-h-48 overflow-auto">
          <ul id={listId} role="listbox" aria-label={`${label}: matches`}>
            {hits.map((i, n) => (
              <li
                key={i.id}
                id={`${listId}-${n}`}
                role="option"
                aria-selected={n === active}
                className="px-2 h-[18px] truncate cursor-pointer aria-selected:bg-grid"
                onMouseDown={(e) => e.preventDefault()} // keep the focus in the box
                onClick={() => pick(i)}
              >
                <span className="text-amber">{instrumentLabel(i)}</span> <span className="text-muted">{i.name}</span>
              </li>
            ))}
          </ul>
          {hits.length === 0 && (
            <p role="status" className={`px-2 ${search.isError ? "text-down" : "text-muted"}`}>
              {settled && search.isError ? "Search failed" : settled && search.data ? `${indicesOnly ? "No index" : "Nothing"} starts with ${text.toUpperCase()}` : "searching…"}
            </p>
          )}
        </div>
      )}
    </div>
  );
}
