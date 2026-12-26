import { describe, expect, it } from "vitest";
import { formatIstDate, formatIstMinute, formatIstTime } from "./time";

describe("formatIstTime", () => {
  it.each([
    ["2026-10-28T09:02:07Z", "14:32:07"],
    ["2026-10-28T18:30:00Z", "00:00:00"], // crosses midnight into the next IST day
    ["2026-03-29T01:30:00Z", "07:00:00"], // no DST shift in IST
  ])("%s → %s", (iso, want) => {
    expect(formatIstTime(new Date(iso))).toBe(want);
  });
});

describe("formatIstDate and formatIstMinute", () => {
  it.each([
    ["2024-04-29T18:30:00Z", "2024-04-30", "2024-04-30 00:00"], // a day bar, stamped 00:00 IST
    ["2024-04-29T18:29:59Z", "2024-04-29", "2024-04-29 23:59"],
    ["2023-12-31T18:30:00Z", "2024-01-01", "2024-01-01 00:00"],
    ["2024-04-30T09:59:00Z", "2024-04-30", "2024-04-30 15:29"],
    ["nonsense", "—", "—"],
  ])("%s → %s, %s", (iso, date, minute) => {
    expect(formatIstDate(new Date(iso))).toBe(date);
    expect(formatIstMinute(new Date(iso))).toBe(minute);
  });
});
