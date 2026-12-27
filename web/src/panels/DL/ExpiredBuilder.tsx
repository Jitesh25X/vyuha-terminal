import { useState, type FormEvent } from "react";
import { instrumentLabel } from "../../components/MarketPanel";
import { useStartExpiredOptions } from "../../lib/api/downloads";
import type { DataInterval, Instrument } from "../../lib/api/types";
import { downloadErrorText, isIsoDate, nameIndex } from "../../lib/downloads";
import { DEFAULT_DAYS_BEFORE_EXPIRY, expiredProblems, expiredRequest, expiredStartedText, isDaysBefore, isStrike, type ExpiredForm } from "../../lib/expiredOptions";
import { formatIstDate } from "../../lib/format/time";
import { AccountField, useAccountChoice } from "./AccountField";
import { StartArea } from "./StartArea";
import { SymbolSearch } from "./SymbolSearch";
import { Field, INPUT } from "./ui";
import { useIndexPick } from "./useIndexPick";

const DEFAULT_RANGE_DAYS = 30;

const firstForm = (): ExpiredForm => ({
  interval: "1minute",
  from: formatIstDate(new Date(Date.now() - DEFAULT_RANGE_DAYS * 86_400_000)),
  to: "",
  days: String(DEFAULT_DAYS_BEFORE_EXPIRY),
  strikeMin: "",
  strikeMax: "",
});

/** The builder for expired index options. Tab order: account, index, interval, days, expiries, strikes, start. */
export function ExpiredBuilder({ hidden }: { hidden: boolean }) {
  const { accounts, account, accountProblem, choose } = useAccountChoice();
  const pick = useIndexPick();
  const [form, setForm] = useState(firstForm);
  const [tried, setTried] = useState(false);
  /** The index last submitted: a refusal is about that one, whatever is chosen by then. */
  const [submitted, setSubmitted] = useState<Instrument>();
  const start = useStartExpiredOptions();
  const set = (change: Partial<ExpiredForm>) => setForm((f) => ({ ...f, ...change }));

  const problemsNow = (): string[] => {
    const out: string[] = [];
    if (accountProblem) out.push(accountProblem);
    if (pick.looking) out.push("The index is still being looked up");
    else if (pick.text.trim()) out.push("An index is typed but not chosen: press Enter in its box, or empty it");
    else if (!pick.index) out.push("Choose an index");
    return [...out, ...expiredProblems(form, formatIstDate(new Date()))];
  };

  const submit = (e: FormEvent) => {
    e.preventDefault();
    if (start.isPending) return;
    const ready = account && pick.index && problemsNow().length === 0;
    setTried(!ready);
    start.reset();
    if (!ready || !pick.index) return;
    setSubmitted(pick.index);
    start.mutate(expiredRequest(account.id, pick.index.id, form));
  };

  const strike = (s: string) => s.trim() !== "" && !isStrike(s.trim());
  return (
    <form aria-label="New expired options job" hidden={hidden} noValidate onSubmit={submit} className="p-2 space-y-2 min-w-0 @3xl:overflow-auto @3xl:col-start-1">
      <h3 className="text-amber">New download</h3>
      <AccountField accounts={accounts} value={account?.id ?? ""} onChange={choose} />
      <SymbolSearch label="Index" placeholder="NIFTY or BANKNIFTY, Enter chooses" indicesOnly value={pick.text} onChange={pick.type} onPick={pick.pick} onName={(name) => void pick.lookUp(name)} />
      <p role="status" aria-label="Chosen index" className="text-muted">
        {pick.index ? (
          <>
            Chosen: <span className="text-amber">{instrumentLabel(pick.index)}</span>
          </>
        ) : (
          "No index chosen yet."
        )}{" "}
        {pick.looking ? "looking up…" : <span className="text-warn">{pick.note}</span>}
      </p>
      <div className="grid grid-cols-2 gap-2 items-end">
        <Field label="Interval">
          <select className={INPUT} value={form.interval} onChange={(e) => set({ interval: e.target.value as DataInterval })}>
            <option value="1minute">1minute</option>
            <option value="day">day</option>
          </select>
        </Field>
        <Field label="Days before expiry">
          <input className={INPUT} inputMode="numeric" aria-invalid={!isDaysBefore(form.days.trim())} value={form.days} onChange={(e) => set({ days: e.target.value })} />
        </Field>
        <Field label="Expiries from">
          <input className={INPUT} placeholder="YYYY-MM-DD" aria-invalid={!isIsoDate(form.from.trim())} value={form.from} onChange={(e) => set({ from: e.target.value })} />
        </Field>
        <Field label="Expiries to">
          <input className={INPUT} placeholder="last day" aria-invalid={form.to.trim() !== "" && !isIsoDate(form.to.trim())} value={form.to} onChange={(e) => set({ to: e.target.value })} />
        </Field>
        <Field label="Strikes from (₹)">
          <input className={INPUT} inputMode="decimal" placeholder="no limit" aria-invalid={strike(form.strikeMin)} value={form.strikeMin} onChange={(e) => set({ strikeMin: e.target.value })} />
        </Field>
        <Field label="Strikes to (₹)">
          <input className={INPUT} inputMode="decimal" placeholder="no limit" aria-invalid={strike(form.strikeMax)} value={form.strikeMax} onChange={(e) => set({ strikeMax: e.target.value })} />
        </Field>
      </div>
      <p className="text-muted">
        Both ends of a range are included. Empty Expiries to: the last finished day. Upstox keeps about six months of expiries and needs its Plus plan
        for them. The size is known only once the job has listed the contracts.
      </p>
      <StartArea
        start={start}
        accounts={accounts}
        blocked={tried ? problemsNow() : []}
        refused={start.error ? nameIndex(downloadErrorText(start.error, "start"), submitted?.id, submitted ? instrumentLabel(submitted) : "") : ""}
        started={start.data ? expiredStartedText(start.data, start.variables.expiry_to ?? "") : ""}
      />
    </form>
  );
}
