import { describe, expect, it } from "vitest";
import type { DataJob, DataJobStarted, Instrument } from "./api/types";
import {
  compareStrikes, expiredProblems, expiredRequest, expiredScope, expiredStartedText, expiredTitle, indexNote, isDaysBefore, isStrike, missingData, onlyIndices, type ExpiredForm,
} from "./expiredOptions"; // prettier-ignore
import { parseToken } from "./symbolList";

const TODAY = "2026-12-27";
const form = (over: Partial<ExpiredForm> = {}): ExpiredForm => ({ interval: "1minute", from: "2026-11-01", to: "", days: "7", strikeMin: "", strikeMax: "", ...over });

describe("strikes", () => {
  it.each([
    ["22000", true], ["22000.5", true], ["0.0001", true], ["99999999999999.9999", true], // numeric(18,4)
    ["", false], ["0", false], ["0.0000", false], ["-5", false], ["22,000", false], ["1.23456", false], ["100000000000000", false], ["2e4", false], [".5", false], ["5.", false], ["22 000", false],
  ])("isStrike(%j) = %s", (s, want) => {
    expect(isStrike(s)).toBe(want);
  }); // prettier-ignore
  it.each<[string, string, number]>([
    ["9000", "22000", -1], // by size, not by text
    ["22000.5", "22000.50", 0],
    ["022000", "22000", 0],
    ["22000.5", "22000.45", 1],
    ["22000", "22000.0001", -1],
    ["99999999999999.0002", "99999999999999.0001", 1], // the same float
  ])("%s against %s: %i", (a, b, want) => {
    expect(compareStrikes(a, b)).toBe(want);
    expect(compareStrikes(b, a)).toBe(want === 0 ? 0 : -want);
  });
});

it.each([["0", true], ["90", true], ["91", false], ["", false], ["7.5", false], ["-1", false], ["1e1", false]])("isDaysBefore(%j) = %s", (s, want) => {
  expect(isDaysBefore(s)).toBe(want);
}); // prettier-ignore

describe("expiredProblems", () => {
  it.each<[string, Partial<ExpiredForm>]>([
    ["as it starts", {}],
    ["spaces around", { from: " 2026-11-01 ", to: " 2026-11-30 ", days: " 0 ", strikeMin: " 22000 ", strikeMax: " 22000.0 " }],
    ["one side of the strikes", { strikeMax: "25000" }],
    ["200 days to yesterday", { from: "2026-06-09" }],
    ["200 days, both given", { from: "2026-01-01", to: "2026-07-20" }],
    ["a later end counts as yesterday", { from: "2026-06-09", to: "2027-12-31" }],
  ])("fine: %s", (_name, over) => {
    expect(expiredProblems(form(over), TODAY)).toEqual([]);
  });
  it.each<[Partial<ExpiredForm>, string]>([
    [{ from: "01/11/2026" }, "Expiries from must be a date"],
    [{ from: "2026-02-30" }, "Expiries from must be a date"],
    [{ to: "soon" }, "Expiries to must be a date"],
    [{ from: TODAY }, "Expiries from must be before today"],
    [{ to: "2026-10-31" }, "Expiries to is before Expiries from"],
    [{ from: "2026-06-08" }, "at most 200 days apart, and these are 201"],
    [{ from: "2026-01-01", to: "2026-07-21" }, "at most 200 days apart, and these are 201"],
    [{ days: "" }, "whole number, 0 to 90"],
    [{ days: "91" }, "whole number, 0 to 90"],
    [{ strikeMin: "22,000" }, "Strikes from must be a price above 0"],
    [{ strikeMax: "0" }, "Strikes to must be a price above 0"],
    [{ strikeMin: "22000", strikeMax: "9000" }, "Strikes to is below Strikes from"],
    [{ strikeMin: "99999999999999.0002", strikeMax: "99999999999999.0001" }, "Strikes to is below Strikes from"],
  ])("%j: %s", (over, want) => {
    expect(expiredProblems(form(over), TODAY)).toEqual([expect.stringContaining(want)]);
  });
  it("names every problem at once", () => {
    expect(expiredProblems(form({ from: "", days: "x", strikeMin: "a", strikeMax: "b" }), TODAY)).toHaveLength(4);
  });
});

describe("expiredRequest", () => {
  it("sends strikes as the strings typed, and leaves out what is empty", () => {
    expect(expiredRequest("a", 7, form({ from: " 2026-11-01", strikeMin: "22000.50 " }))).toEqual({
      account_id: "a", underlying_id: 7, interval: "1minute", expiry_from: "2026-11-01", days_before_expiry: 7, strike_min: "22000.50",
    }); // prettier-ignore
    expect(expiredRequest("a", 7, form({ to: "2026-11-30", days: "0", strikeMax: "25000" }))).toEqual({
      account_id: "a", underlying_id: 7, interval: "1minute", expiry_from: "2026-11-01", expiry_to: "2026-11-30", days_before_expiry: 0, strike_max: "25000",
    }); // prettier-ignore
  });
});

describe("the index", () => {
  const hit = (id: number, segment: Instrument["segment"], exchange: Instrument["exchange"]) => ({ id, segment, exchange }) as Instrument;
  const hits = [hit(1, "IDX", "NSE"), hit(2, "EQ", "NSE"), hit(3, "OPT", "NFO"), hit(4, "IDX", "BSE")];
  it("offers indices only, on the exchange typed", () => {
    expect(onlyIndices(parseToken("nifty"), hits).map((i) => i.id)).toEqual([1, 4]);
    expect(onlyIndices(parseToken("BSE:SENSEX"), hits).map((i) => i.id)).toEqual([4]);
  });
  it("says why a name gave none", () => {
    const token = parseToken("niftee");
    expect(indexNote({ kind: "unknown", token })).toBe("No index is called NIFTEE.");
    expect(indexNote({ kind: "failed", token })).toContain("Lookup failed for NIFTEE");
    expect(indexNote({ kind: "ambiguous", token, candidates: [] })).toContain("choose one");
  });
});

describe("jobs", () => {
  const started: DataJobStarted = { job_id: "j", status: "queued", total: 0, done: 0, estimated_minutes: null, from: "2026-11-01", to: "2026-12-26" };
  it("a start with total 0 has something to fetch", () => {
    expect(expiredStartedText(started, "")).toBe("Started: expiries 2026-11-01 to 2026-12-26. The size is known once the contracts are listed: see the job.");
    expect(expiredStartedText({ ...started, done: 1250 }, "2027-01-31")).toBe(
      "Started: expiries 2026-11-01 to 2026-12-26 (the last finished day). The size is known once the contracts are listed: see the job. 1,250 contracts were done before.",
    );
  });
  it("names the index, or says it isn't known", () => {
    expect(expiredTitle({ underlying: "NIFTY 50" })).toBe("NIFTY 50 expired options");
    expect(expiredTitle({ underlying: null })).toBe("unknown index expired options");
  });

  it.each<[string | null, string | null, number | null, string]>([
    ["22000", "25000", 7, "strikes 22000 to 25000, 7 days before expiry"],
    [null, null, 7, "all strikes, 7 days before expiry"],
    ["22000", null, 1, "strikes from 22000, 1 day before expiry"],
    [null, "25000", 0, "strikes up to 25000, expiry day only"],
    ["22000.5", "22000.5", null, "strike 22000.5"],
    ["99999999999999.0001", "99999999999999.0002", null, "strikes 99999999999999.0001 to 99999999999999.0002"], // the same float
  ])("asked for %s to %s, %s days: %s", (strike_min, strike_max, days_before_expiry, want) => {
    expect(expiredScope({ strike_min, strike_max, days_before_expiry })).toBe(want);
  });
  it("a field the gateway doesn't send yet is like null", () => {
    expect(expiredScope({} as DataJob)).toBe("all strikes");
  });

  const job = (over: Partial<DataJob>) =>
    ({ kind: "options_expired", status: "done", total: 10, earliest_expiry_listed: null, days_before_first_bar: 0, days_without_bars: 0, ...over }) as DataJob;
  it.each<[string, Partial<DataJob>, string[]]>([
    ["nothing missing", {}, []],
    ["days without data", { days_without_bars: 2 }, ["2 trading days had no data from any contract, counted per expiry."]],
    ["days before the first price", { days_before_first_bar: 1 }, ["1 trading day came before the first price, counted per expiry: not listed yet"]],
    ["expiries no longer listed", { earliest_expiry_listed: "2026-07-02" }, ["Expiries before 2026-07-02 aren't available from Upstox"]],
    ["all three", { days_without_bars: 2, days_before_first_bar: 1, earliest_expiry_listed: "2026-07-02" }, ["2026-07-02", "no data", "first price"]],
    ["a finished re-run with nothing to fetch still says it", { total: 0, days_without_bars: 2 }, ["2 trading days"]],
    ["not recorded isn't none", { days_without_bars: null, days_before_first_bar: null }, ["not recorded"]],
    ["running", { status: "running", days_without_bars: 1 }, ["1 trading day had no data from any contract so far"]],
    ["running, not recorded yet", { status: "running", days_without_bars: null, days_before_first_bar: null }, []],
    ["failed", { status: "failed", days_without_bars: 3 }, ["by the time it stopped"]],
    ["failed while listing again", { status: "failed", total: 0, done: 900, days_without_bars: 3 }, ["3 trading days had no data from any contract in an earlier run"]],
    ["cancelled while listing again", { status: "cancelled", total: 0, done: 900, days_before_first_bar: 1 }, ["1 trading day came before the first price in an earlier run"]],
    ["failed while listing, the first time", { status: "failed", total: 0, days_without_bars: null, days_before_first_bar: null }, []],
    ["queued again: the last run's counts", { status: "queued", days_without_bars: 3 }, []],
    ["listing again: likewise", { status: "running", total: 0, days_without_bars: 3 }, []],
    ["bars", { kind: "bars", days_without_bars: null, days_before_first_bar: null }, []],
  ])("%s", (_name, over, want) => {
    expect(missingData(job(over))).toEqual(want.map((w) => expect.stringContaining(w)));
  });
});
