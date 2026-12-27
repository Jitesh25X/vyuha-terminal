import { useRef, useState, type FormEvent } from "react";
import { flushSync } from "react-dom";
import { instrumentLabel } from "../../components/MarketPanel";
import { useStartDownload } from "../../lib/api/downloads";
import type { DataInterval, DataJobRequest } from "../../lib/api/types";
import { dateProblem, downloadErrorText, isIsoDate, MAX_INSTRUMENTS, nameInstruments, startedText, tooManyInstruments } from "../../lib/downloads";
import { formatIstDate } from "../../lib/format/time";
import { AccountField, useAccountChoice } from "./AccountField";
import { Problems } from "./Problems";
import { Selected } from "./Selected";
import { StartArea } from "./StartArea";
import { SymbolSearch } from "./SymbolSearch";
import { BUTTON, Field, INPUT } from "./ui";
import { useSelection } from "./useSelection";

const DEFAULT_DAYS = 30;
const today = () => formatIstDate(new Date());

/** The job builder. Tab order: account, search, paste, selected, interval, from, to, start. */
export function Builder({ hidden }: { hidden: boolean }) {
  const { accounts, account, accountProblem, choose } = useAccountChoice();
  const selection = useSelection();
  const { selected, problems, progress, note, refusal } = selection;
  const [search, setSearch] = useState("");
  const [pasted, setPasted] = useState("");
  const [interval, setBars] = useState<DataInterval>("day");
  const [from, setFrom] = useState(() => formatIstDate(new Date(Date.now() - DEFAULT_DAYS * 86_400_000)));
  const [to, setTo] = useState("");
  const [tried, setTried] = useState(false);
  /** Names of the instruments last submitted: a refusal is about those, whatever is selected by then. */
  const [submitted, setSubmitted] = useState<ReadonlyMap<number, string>>(new Map());
  const start = useStartDownload();
  const searchBox = useRef<HTMLInputElement>(null);
  const settle = useRef<HTMLDivElement>(null);

  const addPasted = () => {
    if (pasted.trim() && selection.addList(pasted)) setPasted("");
  };
  // The control just used may go away with the change. The focus moves in the same event, so that no key or paste right
  // after it is lost: to what is left to settle, or back to the search box. To the group and never one of its buttons,
  // or a held Enter would go on choosing or leaving out.
  const refocusAfter = (change: () => void) => {
    flushSync(change);
    (settle.current?.querySelector<HTMLElement>('[role="group"]') ?? searchBox.current)?.focus();
  };

  const problemsNow = (): string[] => {
    const out: string[] = [];
    if (accountProblem) out.push(accountProblem);
    if (progress) out.push("Symbols are still being looked up");
    else if (search.trim() || pasted.trim()) out.push("Some symbols are typed but not added: press Enter in the search box, or Add list");
    if (problems.length > 0) out.push(`${problems.length} symbol${problems.length === 1 ? " is" : "s are"} not settled: choose one or leave ${problems.length === 1 ? "it" : "them"} out`);
    if (selected.length === 0) out.push("Add at least one symbol");
    if (tooManyInstruments(selected.length)) out.push(`One job takes ${MAX_INSTRUMENTS} instruments: remove ${selected.length - MAX_INSTRUMENTS}`);
    const dates = dateProblem(from.trim(), to.trim(), today());
    if (dates) out.push(dates);
    return out;
  };

  const submit = (e: FormEvent) => {
    e.preventDefault();
    if (start.isPending) return;
    const ready = account && problemsNow().length === 0;
    setTried(!ready);
    start.reset();
    if (!ready) return;
    setSubmitted(new Map(selected.map((i) => [i.id, instrumentLabel(i)])));
    const body: DataJobRequest = { account_id: account.id, instrument_ids: selected.map((i) => i.id), interval, from: from.trim() };
    if (to.trim()) body.to = to.trim();
    start.mutate(body);
  };

  const blocked = tried ? problemsNow() : []; // follows every change until a start goes through
  return (
    <form aria-label="New download" hidden={hidden} noValidate onSubmit={submit} className="p-2 space-y-2 min-w-0 @3xl:overflow-auto @3xl:col-start-1">
      <h3 className="text-amber">New download</h3>
      <AccountField accounts={accounts} value={account?.id ?? ""} onChange={choose} />
      <SymbolSearch
        label="Search symbols"
        placeholder="RELIANCE or NSE:RELIANCE, Enter adds"
        inputRef={searchBox}
        value={search}
        onChange={(text) => {
          setSearch(text);
          selection.clearRefusal();
        }}
        onPick={(i) => {
          selection.add([i]);
          setSearch("");
        }}
        onName={(text) => {
          if (selection.addName(text)) setSearch("");
        }}
        onList={(text) => {
          if (!selection.addList(text)) setPasted((kept) => (kept.trim() ? `${kept.trimEnd()}\n${text}` : text));
        }}
      />
      <Field label="Or paste a list (lines, commas or spaces)">
        <textarea
          className={`${INPUT} h-[48px] py-0.5 leading-normal uppercase resize-y`}
          spellCheck={false}
          value={pasted}
          onChange={(e) => {
            setPasted(e.target.value);
            selection.clearRefusal();
          }}
          onKeyDown={(e) => {
            if (e.key !== "Enter" || !(e.ctrlKey || e.metaKey)) return;
            e.preventDefault();
            addPasted();
          }}
        />
      </Field>
      <div className="flex items-center gap-2">
        <button type="button" className={BUTTON} aria-disabled={progress !== undefined || !pasted.trim()} onClick={addPasted}>
          Add list
        </button>
        <span role="status" aria-label="Symbols" className="text-muted min-w-0">
          {refusal && (search.trim() || pasted.trim()) && <span className="text-warn">{refusal} </span>}
          {progress ? `looking up ${progress.done} of ${progress.total}…` : note}
        </span>
      </div>
      <div ref={settle}>
        <Problems selection={selection} settle={refocusAfter} />
      </div>
      <Selected selection={selection} emptyWith={refocusAfter} />
      <div className="grid grid-cols-3 gap-2">
        <Field label="Interval">
          <select className={INPUT} value={interval} onChange={(e) => setBars(e.target.value as DataInterval)}>
            <option value="day">day</option>
            <option value="1minute">1minute</option>
          </select>
        </Field>
        <Field label="From">
          <input className={INPUT} placeholder="YYYY-MM-DD" aria-invalid={!isIsoDate(from.trim())} value={from} onChange={(e) => setFrom(e.target.value)} />
        </Field>
        <Field label="To">
          <input className={INPUT} placeholder="last day" aria-invalid={to.trim() !== "" && !isIsoDate(to.trim())} value={to} onChange={(e) => setTo(e.target.value)} />
        </Field>
      </div>
      <p className="text-muted">Dates are IST days, both included. Empty To: the last finished day.</p>
      <StartArea
        start={start}
        accounts={accounts}
        blocked={blocked}
        refused={start.error ? nameInstruments(downloadErrorText(start.error, "start"), submitted) : ""}
        started={start.data ? startedText(start.data, start.variables.to ?? "") : ""}
      />
    </form>
  );
}
