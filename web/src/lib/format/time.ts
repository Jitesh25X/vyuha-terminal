// Display time is IST (Asia/Kolkata); storage and wire formats stay UTC (CLAUDE.md invariant 9).

const istTime = new Intl.DateTimeFormat("en-IN", {
  timeZone: "Asia/Kolkata",
  hour: "2-digit",
  minute: "2-digit",
  second: "2-digit",
  hourCycle: "h23",
});

/** "14:32:07" in IST for any instant. */
export function formatIstTime(d: Date): string {
  return istTime.format(d);
}

// sv-SE writes dates the ISO way: "2024-04-30 15:29".
const istDate = new Intl.DateTimeFormat("sv-SE", { timeZone: "Asia/Kolkata", dateStyle: "short" });
const istMinute = new Intl.DateTimeFormat("sv-SE", { timeZone: "Asia/Kolkata", dateStyle: "short", timeStyle: "short" });

/** "2024-04-30": the IST calendar date of an instant (a day bar at 18:30Z belongs to the next UTC date). */
export function formatIstDate(d: Date): string {
  return Number.isNaN(d.getTime()) ? "—" : istDate.format(d);
}

/** "2024-04-30 15:29" in IST. */
export function formatIstMinute(d: Date): string {
  return Number.isNaN(d.getTime()) ? "—" : istMinute.format(d);
}
