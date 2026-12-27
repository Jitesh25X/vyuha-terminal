import type { DataInterval, DataJob, DataJobStarted, ExpiredOptionsJobRequest, Instrument } from "./api/types";
import { formatQty } from "./format/num";
import { isIsoDate } from "./downloads";
import type { Resolution, SymbolToken } from "./symbolList";

// Expired index options in the DL panel (docs/API.md §5).

export const MAX_EXPIRY_SPAN_DAYS = 200;
export const MAX_DAYS_BEFORE_EXPIRY = 90;
export const DEFAULT_DAYS_BEFORE_EXPIRY = 7;
const DAY_MS = 86_400_000;

// ── the form ─────────────────────────────────────────────────────────────────
/** The fields as typed. Empty `to` and strikes mean no limit. */
export interface ExpiredForm {
  interval: DataInterval;
  from: string;
  to: string;
  days: string;
  strikeMin: string;
  strikeMax: string;
}

/** Rupees as the gateway takes them: at most 14 digits and 4 decimals, above 0. */
export const isStrike = (s: string): boolean => /^\d{1,14}(\.\d{1,4})?$/.test(s) && /[1-9]/.test(s);
export const isDaysBefore = (s: string): boolean => /^\d{1,3}$/.test(s) && Number(s) <= MAX_DAYS_BEFORE_EXPIRY;

/** Orders two strikes by their digits: a float can't tell every numeric(18,4) apart. Negative when `a` is lower. */
export function compareStrikes(a: string, b: string): number {
  const key = (s: string) => {
    const [whole = "", part = ""] = s.split(".");
    return whole.padStart(14, "0") + part.padEnd(4, "0");
  };
  const [x, y] = [key(a), key(b)];
  return x === y ? 0 : x < y ? -1 : 1;
}

const trimmed = (f: ExpiredForm): ExpiredForm => ({
  interval: f.interval, from: f.from.trim(), to: f.to.trim(), days: f.days.trim(), strikeMin: f.strikeMin.trim(), strikeMax: f.strikeMax.trim(),
}); // prettier-ignore

function expiryProblem(from: string, to: string, today: string): string | undefined {
  if (!isIsoDate(from)) return "Expiries from must be a date, YYYY-MM-DD";
  if (to && !isIsoDate(to)) return "Expiries to must be a date, YYYY-MM-DD, or empty for the last finished day";
  if (from >= today) return "Expiries from must be before today: only expired contracts can be downloaded";
  if (to && to < from) return "Expiries to is before Expiries from";
  // The gateway moves a later end back to yesterday, then counts.
  const end = to && to < today ? Date.parse(to) : Date.parse(today) - DAY_MS;
  const span = Math.round((end - Date.parse(from)) / DAY_MS);
  if (span > MAX_EXPIRY_SPAN_DAYS) return `The expiries may be at most ${MAX_EXPIRY_SPAN_DAYS} days apart, and these are ${span}`;
  return undefined;
}

/** What is wrong with the fields, all of it. `today` is the IST date. */
export function expiredProblems(form: ExpiredForm, today: string): string[] {
  const f = trimmed(form);
  const out: string[] = [];
  const dates = expiryProblem(f.from, f.to, today);
  if (dates) out.push(dates);
  if (!isDaysBefore(f.days)) out.push(`Days before expiry must be a whole number, 0 to ${MAX_DAYS_BEFORE_EXPIRY}`);
  for (const [label, s] of [["Strikes from", f.strikeMin], ["Strikes to", f.strikeMax]] as const) {
    if (s && !isStrike(s)) out.push(`${label} must be a price above 0 like 22000.5, without commas and with at most 4 decimals, or empty for no limit`);
  } // prettier-ignore
  if (isStrike(f.strikeMin) && isStrike(f.strikeMax) && compareStrikes(f.strikeMin, f.strikeMax) > 0) out.push("Strikes to is below Strikes from");
  return out;
}

/** The request for a form without problems. Strikes go as typed: strings, never numbers. */
export function expiredRequest(accountId: string, underlyingId: number, form: ExpiredForm): ExpiredOptionsJobRequest {
  const f = trimmed(form);
  return {
    account_id: accountId,
    underlying_id: underlyingId,
    interval: f.interval,
    expiry_from: f.from,
    ...(f.to && { expiry_to: f.to }),
    days_before_expiry: Number(f.days),
    ...(f.strikeMin && { strike_min: f.strikeMin }),
    ...(f.strikeMax && { strike_max: f.strikeMax }),
  };
}

// ── the index ────────────────────────────────────────────────────────────────
/** The search takes a segment or an exchange, not both: it is asked for indices, and this applies the exchange. */
export function onlyIndices(token: SymbolToken, hits: readonly Instrument[]): Instrument[] {
  return hits.filter((i) => i.segment === "IDX" && (token.exchange === undefined || i.exchange === token.exchange));
}

/** Why a typed name gave no single index. */
export function indexNote(r: Resolution): string {
  if (r.kind === "failed") return `Lookup failed for ${r.token.text}: press Enter to try again.`;
  if (r.kind === "ambiguous") return `${r.token.text} is listed more than once: choose one from the list.`;
  return `No index is called ${r.token.text}.`;
}

// ── jobs ─────────────────────────────────────────────────────────────────────
/** The answer to a start. Its `total` of 0 means not known yet, never "nothing to fetch". `askedTo` is the date asked for. */
export function expiredStartedText(s: DataJobStarted, askedTo: string): string {
  const range = `${s.from} to ${s.to}${askedTo && askedTo !== s.to ? " (the last finished day)" : ""}`;
  const before = s.done > 0 ? ` ${formatQty(s.done)} contract${s.done === 1 ? " was" : "s were"} done before.` : "";
  return `Started: expiries ${range}. The size is known once the contracts are listed: see the job.${before}`;
}

export const expiredTitle = (j: Pick<DataJob, "underlying">): string => `${j.underlying ?? "unknown index"} expired options`;

/** The part of the contracts a job asked for. Strikes are shown as stored, never through a float. */
export function expiredScope(j: Pick<DataJob, "days_before_expiry" | "strike_min" | "strike_max">): string {
  const { strike_min: min, strike_max: max, days_before_expiry: days } = j;
  const strikes = min && max ? (min === max ? `strike ${min}` : `strikes ${min} to ${max}`) : min ? `strikes from ${min}` : max ? `strikes up to ${max}` : "all strikes";
  if (days === null || days === undefined) return strikes;
  return `${strikes}, ${days === 0 ? "expiry day only" : `${days} day${days === 1 ? "" : "s"} before expiry`}`;
}

const tradingDays = (n: number) => `${formatQty(n)} trading day${n === 1 ? "" : "s"}`;

/** What a job of expired options couldn't get, so that "done" never reads as "nothing is missing". Empty for bars. */
export function missingData(j: DataJob): string[] {
  if (j.kind !== "options_expired") return [];
  const out: string[] = [];
  if (j.earliest_expiry_listed) out.push(`Expiries before ${j.earliest_expiry_listed} aren't available from Upstox: it no longer lists them.`);
  // A re-run keeps the last run's counts until its own contracts are listed: while it is under way they are about to change.
  const open = j.status === "queued" || j.status === "running";
  if (open && (j.status === "queued" || j.total === 0)) return out;
  const sofar = j.status === "done" ? "" : open ? " so far" : j.total === 0 ? " in an earlier run" : " by the time it stopped";
  const { days_without_bars: without, days_before_first_bar: before } = j;
  if (without) out.push(`${tradingDays(without)} had no data from any contract${sofar}, counted per expiry.`);
  if (before) out.push(`${tradingDays(before)} came before the first price${sofar}, counted per expiry: not listed yet, or missing at Upstox.`);
  if (j.status === "done" && (without === null || before === null)) out.push("Days without data were not recorded, so some may be missing.");
  return out;
}
