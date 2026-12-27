import { ApiError } from "./api/client";
import type { BrokerAccount, DataJob, DataJobStarted, Dataset } from "./api/types";
import { formatQty } from "./format/num";
import { formatIstDate, formatIstMinute } from "./format/time";

// Rules and texts of the DL panel (docs/API.md §5).

export const MAX_INSTRUMENTS = 500;
export const tooManyInstruments = (n: number): boolean => n > MAX_INSTRUMENTS;
/** The most datasets the gateway gives. It cuts the list there with nothing to say so. */
export const DATASETS_LIMIT = 1000;

/** Whether the catalogue may hold more than these rows. */
export const datasetsMayBeCut = (rows: readonly unknown[]): boolean => rows.length >= DATASETS_LIMIT;

export const NOT_ENTITLED = "No market-data entitlement — ask admin to map a data-enabled account";

// ── accounts ─────────────────────────────────────────────────────────────────
export type AccountUse = { ok: true } | { ok: false; reason: string; needsLogin: boolean };

/**
 * Whether downloads can run through an account, by the gateway's own rules. The gateway checks again; it also needs
 * the user mapped to the account, which the account list doesn't say (admins and risk managers see every account).
 */
export function accountUse(a: BrokerAccount, now: number): AccountUse {
  const no = (reason: string, needsLogin = false): AccountUse => ({ ok: false, reason, needsLogin });
  if (a.broker !== "upstox") return no("not Upstox: downloads run through Upstox accounts only for now");
  if (a.status === "disabled") return no("the account is disabled — ask admin");
  if (!a.data_entitled) return no(NOT_ENTITLED);
  // The token's expiry decides, not `status`: a download needs no engine session. `now` is the browser's clock, so if
  // that is wrong this may be too, near the expiry: the gateway's own check settles it (423).
  if (!a.token_expires_at || Date.parse(a.token_expires_at) <= now) {
    return no(a.can_login ? "today's broker login is needed" : "today's broker login is needed — ask someone who trades this account, or admin", true);
  }
  return { ok: true };
}

/**
 * The account to show, given the one shown before: null when there was none yet, "" when the user has to choose. The
 * first usable one is only a starting value. An account that stops being usable is never swapped for another.
 */
export function nextAccount(shown: string | null, usable: readonly string[]): string | null {
  if (shown === null) return usable[0] ?? null;
  return usable.includes(shown) ? shown : "";
}

// ── polling ──────────────────────────────────────────────────────────────────
export const POLL_MS = 2_000;
const STALE_POLL_MS = 30_000;
const STALE_QUEUED_MS = 5 * 60_000;

/** Queued for over 5 minutes: its start was interrupted, and it won't run. `updated_at` is when it was last queued.
 *  `now` is the browser's clock: one over 5 minutes fast calls a fresh job stale, which only slows the polling. */
export function isStaleJob(j: Pick<DataJob, "status" | "updated_at">, now: number): boolean {
  return j.status === "queued" && now - Date.parse(j.updated_at) > STALE_QUEUED_MS;
}

/** Fast while a job is queued or running, slow while only stale ones are left, otherwise not at all. */
export function jobsPollMs(jobs: readonly DataJob[] | undefined, now: number): number | false {
  const open = (jobs ?? []).filter((j) => j.status === "queued" || j.status === "running");
  if (open.length === 0) return false;
  return open.every((j) => isStaleJob(j, now)) ? STALE_POLL_MS : POLL_MS;
}

/** Changes when a job ends, i.e. when the catalogue may have changed. */
export function endedKey(jobs: readonly DataJob[]): string {
  return jobs.filter((j) => j.status !== "queued" && j.status !== "running").map((j) => `${j.id}@${j.updated_at}`).join(); // prettier-ignore
}

// ── dates ────────────────────────────────────────────────────────────────────
/** A real calendar date written YYYY-MM-DD. */
export function isIsoDate(s: string): boolean {
  if (!/^\d{4}-\d{2}-\d{2}$/.test(s)) return false;
  const d = new Date(`${s}T00:00:00Z`);
  return !Number.isNaN(d.getTime()) && d.toISOString().startsWith(s);
}

/** What is wrong with the range, or undefined. `to` may be empty (the last finished day); `today` is the IST date. */
export function dateProblem(from: string, to: string, today: string): string | undefined {
  if (!isIsoDate(from)) return "From must be a date, YYYY-MM-DD";
  if (to && !isIsoDate(to)) return "To must be a date, YYYY-MM-DD, or empty for the last finished day";
  if (from >= today) return "From must be before today: only finished days can be downloaded";
  if (to && to < from) return "To is before From";
  return undefined;
}

/** First and last bar in IST: dates for day bars (stamped 00:00 IST), with the time for shorter ones. */
export function datasetSpan(d: Pick<Dataset, "interval" | "from" | "to">): { from: string; to: string } {
  const show = d.interval === "day" ? formatIstDate : formatIstMinute;
  return { from: show(new Date(d.from)), to: show(new Date(d.to)) };
}

// ── texts ────────────────────────────────────────────────────────────────────
/** null: the gateway doesn't know yet. */
export function minutesText(m: number | null): string {
  if (m === null) return "time not known yet";
  if (m < 1) return "under a minute";
  const all = Math.round(m);
  if (all < 60) return `about ${all} min`;
  return `about ${Math.floor(all / 60)} h${all % 60 ? ` ${all % 60} min` : ""}`;
}

/** How far a job is. No `pct` while the size isn't known: a job of expired options first has to list its contracts. */
export function jobProgress(j: Pick<DataJob, "kind" | "status" | "done" | "total">): { text: string; pct?: number } {
  const expired = j.kind === "options_expired";
  if (j.total > 0) return { text: `${formatQty(j.done)}/${formatQty(j.total)}${expired ? " contracts" : ""}`, pct: Math.min(100, (j.done / j.total) * 100) };
  if (!expired) return { text: "nothing to fetch", pct: j.status === "done" ? 100 : 0 };
  switch (j.status) {
    case "queued":
      return { text: "waiting" };
    case "running":
      return { text: "listing contracts" };
    case "done":
      return { text: "nothing new to fetch" };
    default: // resumed: `done` is from before, and `total` is 0 again until the contracts are listed
      if (j.done > 0) return { text: `stopped before the contracts were listed; ${formatQty(j.done)} ${j.done === 1 ? "was" : "were"} done before` };
      return { text: "stopped before fetching any contract" };
  }
}

/** The gateway's estimate for an accepted job of bars. `askedTo` is the date asked for, which may have been moved back. */
export function startedText(s: DataJobStarted, askedTo: string): string {
  const left = s.total - s.done;
  const range = `${s.from} to ${s.to}${askedTo && askedTo !== s.to ? " (the last finished day)" : ""}`;
  if (left <= 0) return `Started: ${range} is already downloaded, nothing to fetch.`;
  const before = s.done > 0 ? ` (${formatQty(s.done)} of ${formatQty(s.total)} were done before)` : "";
  return `Started: ${range}, ${formatQty(left)} request${left === 1 ? "" : "s"} to the broker${before}, ${minutesText(s.estimated_minutes)}.`;
}

const withDetail = (text: string, detail: string | undefined) => (detail ? `${text}: ${detail}` : `${text}.`);

/** User-facing text for a refused or failed call. */
export function downloadErrorText(err: unknown, action: "start" | "cancel" | "load"): string {
  if (!(err instanceof ApiError)) return "Network error. Check the gateway and try again.";
  switch (err.code) {
    case "BAD_REQUEST":
      return withDetail("The gateway couldn't read the request", err.detail);
    case "FORBIDDEN":
      if (action === "start") return NOT_ENTITLED;
      return action === "cancel" ? "Only whoever started this job, or a risk manager or admin, can cancel it." : "Your user may not see this.";
    case "NOT_FOUND":
      return action === "cancel"
        ? "This job is no longer visible to you."
        : "You aren't mapped to this account with view access — ask admin. That applies to admins and risk managers too.";
    case "DOWNLOAD_ALREADY_RUNNING":
      return "Another download is running, and only one runs at a time. Wait for it or cancel it, then start again. If it isn't in the list, it runs on an account you can't see.";
    case "DOWNLOAD_JOB_FINISHED":
      return action === "cancel" ? "The job had already ended, so there was nothing to cancel." : "The job was cancelled or ended before it began. Start it again.";
    case "DOWNLOAD_SPEC_INVALID":
      return withDetail("This download can't run", err.detail);
    case "DOWNLOAD_ACCOUNT_NOT_USABLE":
      return withDetail("This account can't be used for downloads", err.detail);
    case "EXPIRED_NOT_SUPPORTED":
      return "Expired contracts aren't part of this form: choose Expired index options above.";
    case "STATIC_IP_NOT_ON_HOST":
      return "The account's static IP is not configured on the server, so nothing was sent to the broker — ask admin.";
    case "BROKER_LOGIN_REQUIRED":
      return "The account needs today's broker login first. Log in, then start again.";
    case "QUANT_UNAVAILABLE":
      return "The download service is not available. Try again shortly; if it stays down, ask admin.";
    default:
      return withDetail(err.message, err.detail);
  }
}

/** A job's stored "CODE: text", split so the text can lead. */
export function jobError(error: string): { code?: string; text: string } {
  const m = /^([A-Z][A-Z0-9_]+):\s*(.+)$/s.exec(error);
  return m ? { code: m[1]!, text: m[2]! } : { text: error };
}

/** The quant service names refused instruments by id; show the symbols the user picked. */
export function nameInstruments(text: string, names: ReadonlyMap<number, string>): string {
  const at = text.indexOf("Upstox key:");
  if (at < 0) return text;
  return text.slice(0, at) + text.slice(at).replace(/\d+/g, (id) => names.get(Number(id)) ?? `#${id}`);
}

/** The same for the one index of an expired-options job. */
export function nameIndex(text: string, id: number | undefined, label: string): string {
  return id === undefined ? text : text.replace(`: ${id} is not a current index`, `: ${label} is not a current index`);
}
