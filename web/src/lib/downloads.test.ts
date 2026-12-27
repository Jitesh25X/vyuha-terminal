import { describe, expect, it } from "vitest";
import { ApiError } from "./api/client";
import type { BrokerAccount, DataJob, DataJobStarted } from "./api/types";
import {
  accountUse, DATASETS_LIMIT, dateProblem, datasetSpan, datasetsMayBeCut, downloadErrorText, endedKey, isIsoDate, isStaleJob, jobError, jobProgress, jobsPollMs, minutesText, nameIndex, nameInstruments, nextAccount, NOT_ENTITLED, startedText, tooManyInstruments,
} from "./downloads"; // prettier-ignore

const NOW = Date.parse("2026-12-26T06:00:00Z");
const ago = (ms: number) => new Date(NOW - ms).toISOString();
const MIN = 60_000;

describe("accountUse", () => {
  const ok: BrokerAccount = {
    id: "a", broker: "upstox", client_code: "UP1", holder_name: "Desk", status: "connected", data_entitled: true, token_expires_at: ago(-60 * MIN), can_login: true,
  }; // prettier-ignore
  const { token_expires_at: _, ...neverLoggedIn } = ok;

  it("goes by the token, not by the engine session's status", () => {
    expect(accountUse(ok, NOW)).toEqual({ ok: true });
    expect(accountUse({ ...ok, status: "disconnected" }, NOW)).toEqual({ ok: true });
  });
  it.each<[string, BrokerAccount, string, boolean]>([
    ["another broker", { ...ok, broker: "zerodha" }, "not Upstox", false],
    ["disabled", { ...ok, status: "disabled" }, "disabled", false],
    ["not entitled", { ...ok, data_entitled: false }, NOT_ENTITLED, false],
    ["expired token", { ...ok, token_expires_at: ago(0) }, "login is needed", true],
    ["never logged in", neverLoggedIn, "login is needed", true],
    ["may not log in", { ...neverLoggedIn, can_login: false }, "ask someone who trades this account", true],
  ])("%s", (_name, account, reason, needsLogin) => {
    expect(accountUse(account, NOW)).toEqual({ ok: false, reason: expect.stringContaining(reason), needsLogin });
  });
});

describe("nextAccount", () => {
  it.each<[string, string | null, string[], string | null]>([
    ["nothing usable yet", null, [], null],
    ["starts with the first", null, ["a", "b"], "a"],
    ["keeps the one shown, wherever it is in the list", "b", ["a", "b"], "b"],
    ["never moves to another by itself", "a", ["b"], ""],
    ["asks when none is left", "a", [], ""],
    ["goes on asking until the user chooses", "", ["a", "b"], ""],
  ])("%s", (_name, shown, usable, want) => {
    expect(nextAccount(shown, usable)).toBe(want);
  });
});

it("one job takes exactly 500 instruments, and no more", () => {
  expect(tooManyInstruments(500)).toBe(false);
  expect(tooManyInstruments(501)).toBe(true);
});

it("a full page of datasets may be cut, a shorter one isn't", () => {
  const rows = (n: number) => Array.from({ length: n }, () => ({}));
  expect(datasetsMayBeCut(rows(DATASETS_LIMIT))).toBe(true);
  expect(datasetsMayBeCut(rows(DATASETS_LIMIT - 1))).toBe(false);
  expect(datasetsMayBeCut([])).toBe(false);
});

describe("polling", () => {
  const job = (status: DataJob["status"], updated_at = ago(0)) => ({ id: status, status, updated_at }) as DataJob;
  const stale = job("queued", ago(5 * MIN + 1));

  it("calls a job stale only when it has been queued for over 5 minutes", () => {
    expect(isStaleJob(stale, NOW)).toBe(true);
    expect(isStaleJob(job("queued", ago(5 * MIN)), NOW)).toBe(false);
    expect(isStaleJob(job("running", ago(60 * MIN)), NOW)).toBe(false);
  });
  it.each<[string, DataJob[] | undefined, number | false]>([
    ["nothing loaded", undefined, false],
    ["no jobs", [], false],
    ["all ended", [job("done"), job("failed"), job("cancelled")], false],
    ["running", [job("done"), job("running")], 2_000],
    ["queued", [job("queued")], 2_000],
    ["only a stale one", [stale, job("done")], 30_000],
    ["a stale one beside a running one", [stale, job("running")], 2_000],
  ])("%s", (_name, jobs, want) => {
    expect(jobsPollMs(jobs, NOW)).toBe(want);
  });
  it("notices a job ending, and a re-run of the same job ending again", () => {
    const [running, done] = [endedKey([job("running")]), endedKey([job("done")])];
    expect(running).not.toBe(done);
    expect(endedKey([job("done", ago(MIN))])).not.toBe(done);
    expect(endedKey([job("running", ago(MIN))])).toBe(running); // progress alone doesn't count
  });
});

describe("dates", () => {
  it.each([["2024-02-29", true], ["2023-02-29", false], ["2024-13-01", false], ["2024-1-1", false], ["", false]])("isIsoDate(%j) = %s", (s, want) => {
    expect(isIsoDate(s)).toBe(want);
  }); // prettier-ignore
  it.each<[string, string, string | undefined]>([
    ["2024-01-01", "2024-01-31", undefined],
    ["2024-01-01", "2024-01-01", undefined],
    ["2026-12-25", "", undefined],
    ["2026-12-25", "2027-01-31", undefined], // the server moves it back, and the answer says so
    ["2026-12-26", "", "From must be before today"],
    ["2024-01-31", "2024-01-01", "To is before From"],
    ["01/02/2024", "", "From must be a date"],
    ["2024-01-01", "soon", "To must be a date"],
  ])("from %j to %j", (from, to, want) => {
    const got = dateProblem(from, to, "2026-12-26");
    if (want === undefined) expect(got).toBeUndefined();
    else expect(got).toContain(want);
  });
  it("shows a day bar's IST date, not the UTC one before it", () => {
    expect(datasetSpan({ interval: "day", from: "2023-12-31T18:30:00Z", to: "2024-04-29T18:30:00Z" })).toEqual({ from: "2024-01-01", to: "2024-04-30" });
    expect(datasetSpan({ interval: "1minute", from: "2024-01-01T03:45:00Z", to: "2024-04-30T09:59:00Z" })).toEqual({ from: "2024-01-01 09:15", to: "2024-04-30 15:29" });
  });
});

describe("texts", () => {
  it.each([[0, "under a minute"], [0.9, "under a minute"], [1, "about 1 min"], [59.6, "about 1 h"], [80.2, "about 1 h 20 min"]])("%s minutes: %s", (m, want) => {
    expect(minutesText(m)).toBe(want);
  }); // prettier-ignore

  it("never makes a number of an unknown estimate", () => {
    expect(minutesText(null)).toBe("time not known yet");
  });
  it.each<[DataJob["kind"], DataJob["status"], number, number, string, number | undefined]>([
    ["bars", "running", 3, 8, "3/8", 37.5],
    ["bars", "done", 0, 0, "nothing to fetch", 100],
    ["bars", "running", 0, 0, "nothing to fetch", 0],
    ["options_expired", "queued", 0, 0, "waiting", undefined],
    ["options_expired", "running", 0, 0, "listing contracts", undefined],
    ["options_expired", "running", 25, 0, "listing contracts", undefined], // resumed: 25 from before, the size not known again
    ["options_expired", "running", 25, 1200, "25/1,200 contracts", 25 / 12],
    ["options_expired", "done", 0, 0, "nothing new to fetch", undefined],
    ["options_expired", "failed", 0, 0, "stopped before fetching any contract", undefined],
    ["options_expired", "cancelled", 0, 0, "stopped before fetching any contract", undefined],
    ["options_expired", "failed", 900, 0, "stopped before the contracts were listed; 900 were done before", undefined],
    ["options_expired", "cancelled", 1, 0, "stopped before the contracts were listed; 1 was done before", undefined],
    ["options_expired", "cancelled", 900, 1200, "900/1,200 contracts", 75],
  ])("%s job, %s, %i of %i: %s", (kind, status, done, total, text, pct) => {
    const got = jobProgress({ kind, status, done, total });
    expect(got.text).toBe(text);
    if (pct === undefined) expect(got).not.toHaveProperty("pct");
    else expect(got.pct).toBeCloseTo(pct);
  });

  it("gives the estimate of what is left", () => {
    const s: DataJobStarted = { job_id: "j", status: "queued", total: 24, done: 4, estimated_minutes: 2.3, from: "2024-01-01", to: "2026-12-25" };
    expect(startedText(s, "")).toBe("Started: 2024-01-01 to 2026-12-25, 20 requests to the broker (4 of 24 were done before), about 2 min.");
    expect(startedText({ ...s, total: 1, done: 0 }, "2026-12-31")).toBe("Started: 2024-01-01 to 2026-12-25 (the last finished day), 1 request to the broker, about 2 min.");
    expect(startedText({ ...s, total: 0, done: 0 }, "")).toContain("already downloaded, nothing to fetch");
  });

  const err = (status: number, code: string, detail?: string) => new ApiError(status, { title: "Title", code, ...(detail && { detail }) });
  it.each<[number, string, "start" | "cancel", string]>([
    [400, "BAD_REQUEST", "start", "couldn't read the request: because"],
    [403, "FORBIDDEN", "start", NOT_ENTITLED],
    [403, "FORBIDDEN", "cancel", "Only whoever started this job"],
    [404, "NOT_FOUND", "start", "aren't mapped to this account"],
    [404, "NOT_FOUND", "cancel", "no longer visible"],
    [409, "DOWNLOAD_ALREADY_RUNNING", "start", "only one runs at a time"],
    [409, "DOWNLOAD_JOB_FINISHED", "start", "Start it again"],
    [409, "DOWNLOAD_JOB_FINISHED", "cancel", "already ended"],
    [422, "DOWNLOAD_SPEC_INVALID", "start", "can't run: because"],
    [422, "DOWNLOAD_ACCOUNT_NOT_USABLE", "start", "can't be used for downloads: because"],
    [422, "EXPIRED_NOT_SUPPORTED", "start", "Expired contracts"],
    [422, "STATIC_IP_NOT_ON_HOST", "start", "static IP is not configured"],
    [423, "BROKER_LOGIN_REQUIRED", "start", "today's broker login"],
    [503, "QUANT_UNAVAILABLE", "start", "not available"],
    [500, "INTERNAL", "start", "Title: because"],
  ])("%s %s on %s", (status, code, action, want) => {
    expect(downloadErrorText(err(status, code, "because"), action)).toContain(want);
  });
  it("copes without a detail and without an answer", () => {
    expect(downloadErrorText(err(422, "DOWNLOAD_SPEC_INVALID"), "start")).toBe("This download can't run.");
    expect(downloadErrorText(new TypeError("fetch failed"), "load")).toContain("Network error");
  });

  it("splits a job's stored error", () => {
    expect(jobError("DOWNLOAD_INTERRUPTED: the job stopped: run it again")).toEqual({ code: "DOWNLOAD_INTERRUPTED", text: "the job stopped: run it again" });
    expect(jobError("something else")).toEqual({ text: "something else" });
  });
  it("names refused instruments, and leaves dates alone", () => {
    const names = new Map([[1001, "RELIANCE NSE"]]);
    expect(nameInstruments("Not current in the master with an Upstox key: 1001, 7", names)).toBe("Not current in the master with an Upstox key: RELIANCE NSE, #7");
    expect(nameInstruments("Upstox has 1minute data only from 2022-01-01", names)).toBe("Upstox has 1minute data only from 2022-01-01");
  });
  it("names a refused index, and nothing else", () => {
    const text = "This download can't run: 7 is not a current index in the instrument master with an Upstox key";
    expect(nameIndex(text, 7, "NIFTY 50 NSE IDX")).toBe("This download can't run: NIFTY 50 NSE IDX is not a current index in the instrument master with an Upstox key");
    expect(nameIndex(text, 8, "X")).toBe(text);
    expect(nameIndex(text, undefined, "X")).toBe(text);
  });
});
