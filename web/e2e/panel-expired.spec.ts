import { expect, test, type Page, type Request } from "@playwright/test";
import { account, fill, reopen, tabTo } from "./dl";
import { enrollAndSignIn } from "./session";

// F-RS-1, expired index options in the DL panel, keyboard only. The first test runs jobs through the real gateway and
// quant service against gateway/cmd/fakeupstox, whose expired.go says which expiries, days and strikes it lacks. The
// second, on stubbed answers, holds the form to never losing, guessing or rounding anything. Both share one signed-in
// page, and the file runs after downloads.spec.ts for the reason given in panel-downloads.spec.ts.
//
// scripts/e2e.sh looks for the broker token in every log and database row afterwards; here it is looked for in all
// that the browser gets.

const user = process.env["VYUHA_E2E_DLX_USER"] ?? "";
const password = process.env["VYUHA_E2E_PASSWORD"] ?? "";
const brokerToken = process.env["VYUHA_E2E_DL_TOKEN"] ?? "";
const upstox = `http://${process.env["VYUHA_E2E_FAKEUPSTOX"] ?? ""}`;

test.describe.configure({ mode: "serial" }); // a failure would restart the worker, and with it the enrolment
let page: Page;
test.beforeAll(async ({ browser }) => {
  expect(user && brokerToken, "run through make e2e").toBeTruthy();
  page = await browser.newPage();
  await enrollAndSignIn(page, user, password);
});
test.afterAll(() => page.close());

function panel() {
  const dl = page.getByRole("region", { name: "DL", exact: true });
  return {
    dl,
    index: dl.getByRole("combobox", { name: "Index", exact: true }),
    // Not by role: it is also read while its form is hidden.
    chosen: dl.locator('[aria-label="Chosen index"]'),
    matches: dl.getByRole("listbox", { name: "Index: matches" }).getByRole("option"),
    field: (label: string) => dl.getByRole("textbox", { name: label, exact: true }),
    kind: (label: string) => dl.getByRole("radio", { name: label }),
    start: dl.getByRole("button", { name: "Start download" }),
    alert: dl.getByRole("alert"),
    jobs: dl.getByRole("list", { name: "Download jobs" }).getByRole("listitem"),
  };
}

async function openExpired() {
  const { kind, index } = panel();
  await tabTo(page, kind("Instruments"));
  await page.keyboard.press("ArrowRight");
  await expect(kind("Expired index options")).toBeFocused();
  await expect(index).toBeVisible();
}

test("DL expired options: listing, progress, gaps, catalogue, a re-run that adds nothing, cancel and resume, no token", async ({ request }) => {
  test.setTimeout(120_000);
  const slow = async (ms: number) => expect((await request.post(`${upstox}/delay?ms=${ms}`)).status()).toBe(204);
  const broker = async () => (await (await request.get(`${upstox}/stats`)).json()) as { requests: number; refused: number }; // candles only
  const shown: Promise<string>[] = []; // all that the browser is told, bodies and headers
  const unread: string[] = []; // answers whose body couldn't be had, so not searched
  let reloaded = false;
  const sinceReload = new WeakSet<Request>();
  page.on("framenavigated", (frame) => {
    if (frame === page.mainFrame()) reloaded = true;
  });
  page.on("request", (r) => {
    if (reloaded) sinceReload.add(r);
  });
  page.on("response", (r) => {
    if (!r.url().includes("/api/v1/")) return;
    const body = r.text().catch((e: unknown) => {
      // The reload cuts off what the page before it had asked for. Nothing else may go unread.
      if (sinceReload.has(r.request())) unread.push(`${r.request().method()} ${r.url()} ${r.status()}: ${String(e)}`);
      return "";
    });
    shown.push(body.then((text) => `${r.url()} ${JSON.stringify(r.headers())} ${text}`));
  });
  page.on("console", (m) => shown.push(Promise.resolve(m.text())));

  await reopen(page);
  const { dl, index, chosen, matches, field, start, jobs } = panel();
  const stored = dl.getByRole("table", { name: "Stored expired options" });
  try {
    await openExpired();
    await tabTo(page, index);
    await page.keyboard.type("nifty");
    await expect(matches).toHaveText([/^NIFTY 50 NSE IDX/]);
    await page.keyboard.press("Enter");
    await expect(chosen).toContainText("Chosen: NIFTY 50 NSE IDX");
    await fill(page, field("Expiries from"), "2024-07-20"); // the first one listed is on 2024-08-08
    await fill(page, field("Expiries to"), "2024-08-15");
    await fill(page, field("Strikes from (₹)"), "24000.5"); // leaves out 24000 and 24300
    await fill(page, field("Strikes to (₹)"), "24200");

    // Two expiries of four contracts. The broker is slow, so that both stages can be seen: slowest for the listing,
    // which is only three requests.
    const before = (await broker()).requests;
    await slow(1500);
    await page.keyboard.press("Enter");
    await expect(dl.getByRole("status", { name: "Started" })).toHaveText(
      "Started: expiries 2024-07-20 to 2024-08-15. The size is known once the contracts are listed: see the job.",
    );
    const first = jobs.filter({ hasText: "2024-07-20 → 2024-08-15" });
    await expect(first).toContainText("strikes 24000.5 to 24200, 7 days before expiry");
    await expect(first).toContainText(/RUNNING.*listing contracts/, { timeout: 15_000 });
    await slow(900);
    await expect(first.getByRole("progressbar")).toHaveCount(0);
    await expect(first).toContainText(/RUNNING.*4\/8 contracts/, { timeout: 15_000 });
    await expect(first).toContainText(/DONE.*8\/8 contracts/, { timeout: 15_000 });
    const gaps = async (job: typeof first) => {
      await expect(job).toContainText("WITH GAPS");
      await expect(job).toContainText("Expiries before 2024-08-08 aren't available from Upstox");
      await expect(job).toContainText("1 trading day had no data from any contract, counted per expiry.");
      await expect(job).toContainText("2 trading days came before the first price, counted per expiry");
    };
    await gaps(first);
    // Three bars a day from three of the four contracts, on 4 and 5 days. The fourth never traded, which is no gap.
    await expect(first).toContainText("81 new bars, latest run");
    expect((await broker()).requests - before).toBe(8); // one a contract: 2 expiries of 4, each window within a month
    await expect(stored.getByRole("row", { name: "NIFTY 50 2024-08-08 1minute 4 2024-08-05 09:15 2024-08-08 15:29 36 upstox" })).toBeVisible();
    await expect(stored.getByRole("row", { name: "NIFTY 50 2024-08-14 1minute 4 2024-08-07 09:15 2024-08-14 15:29 45 upstox" })).toBeVisible();

    // The same again adds nothing. It does ask for the days no contract has a bar on (2024-08-01, -02 and -13), one
    // request a contract: 8 more. Stored bars prove none of those days, so no contract is asked for them as a check.
    await slow(0);
    await tabTo(page, start);
    await page.keyboard.press("Enter");
    await expect(first).toHaveCount(2);
    await expect(first.first()).toContainText(/DONE.*8\/8 contracts/, { timeout: 15_000 });
    await expect(first.first()).toContainText(/(^|\D)0 new bars, latest run/);
    await gaps(first.first());
    expect((await broker()).requests - before).toBe(16);

    // Two later expiries, every strike: cancelled after the first.
    await fill(page, field("Expiries from"), "2024-08-20", "Shift+Tab");
    await fill(page, field("Expiries to"), "2024-08-30");
    for (const label of ["Strikes from (₹)", "Strikes to (₹)"]) {
      await tabTo(page, field(label)); // tabbing into it selects what is there
      await page.keyboard.press("Backspace");
      await expect(field(label)).toHaveValue("");
    }
    await slow(1000); // time to see 8/16 and cancel; a restart waits only 3 s for the cancelled run to stop
    const beforeSecond = (await broker()).requests;
    await page.keyboard.press("Enter");
    const second = jobs.filter({ hasText: "2024-08-20 → 2024-08-30" });
    await expect(second).toContainText("all strikes, 7 days before expiry");
    await expect(second).toContainText(/RUNNING.*8\/16 contracts/, { timeout: 20_000 });
    await tabTo(page, dl.getByRole("button", { name: "Cancel NIFTY 50 expired options, 1minute, expiries 2024-08-20 to 2024-08-30" }));
    await page.keyboard.press("Enter");
    await expect(second).toContainText(/CANCELLED.*\d+\/16 contracts/);

    // Started again, it fetches what the cancelled run hadn't: each contract is asked for once in all, 2 expiries of 8.
    // That is so wherever the cancel fell, as a request under way is finished and kept. A resumed run asks for stored
    // bars once more, one request an expiry, only if its own replies leave a day unproven that they prove. Here they
    // never do: the contract that never traded is the second one asked for, so others that trade always come after it.
    await slow(0);
    const again = async (count: number) => {
      await tabTo(page, start, "Shift+Tab");
      await page.keyboard.press("Enter");
      await expect(second).toHaveCount(count);
      await expect(second.first()).toContainText(/DONE.*16\/16 contracts/, { timeout: 15_000 });
      await expect(second.first()).not.toContainText("WITH GAPS");
      expect((await broker()).requests - beforeSecond).toBe(16);
    };
    await again(2);
    await expect(stored.getByRole("row", { name: "NIFTY 50 2024-08-29 1minute 8 2024-08-22 09:15 2024-08-29 15:29 126 upstox" })).toBeVisible();
    await expect(stored.getByRole("row", { name: "NIFTY 50 2024-08-22 1minute 8 2024-08-15 09:15 2024-08-22 15:29 126 upstox" })).toBeVisible();
    await again(3); // all of it recorded: no request at all, so still 16
    await expect(second.first()).toContainText(/(^|\D)0 new bars, latest run/);

    // The options aren't listed as bars of the index itself.
    await expect(stored.getByRole("row")).toHaveCount(5); // with the heading
    await expect(dl.getByRole("table", { name: "Datasets" }).getByRole("row", { name: /^NIFTY/ })).toHaveCount(0);
    expect((await broker()).refused).toBe(0);
  } finally {
    await slow(0);
    for (const event of ["framenavigated", "request", "response"] as const) page.removeAllListeners(event);
    page.removeAllListeners("console");
  }
  const all = await Promise.all(shown);
  expect(unread, "answers that couldn't be read").toEqual([]);
  expect(all.some((s) => s.includes("/data/jobs/expired-options") && s.includes('"job_id"')), "the answers were read").toBe(true);
  expect(all.filter((s) => s.includes(brokerToken)).map((s) => s.split(" ")[0]), "answers that show the broker token").toEqual([]);
  expect((await page.content()).includes(brokerToken), "the page shows the broker token").toBe(false);
});

const index = (id: number, tradingsymbol: string, symbol: string, exchange = "NSE", segment = "IDX") => ({
  id, exchange, segment, tradingsymbol, symbol, lot_size: 1, tick_size: "0.05", fo_ban: false,
}); // prettier-ignore
const MASTER = [
  index(1, "NIFTY 50", "NIFTY"),
  index(2, "NIFTY BANK", "BANKNIFTY"),
  index(3, "SENSEX", "SENSEX", "BSE"),
  index(4, "NIFTYBEES", "NIFTYBEES", "NSE", "EQ"),
];

test("DL expired options form: gaps are told, nothing typed is lost or guessed, and strikes stay text", async () => {
  test.setTimeout(60_000);
  const posted: object[] = [];
  // Eight weeks ago in IST: the form takes at most 200 days up to yesterday.
  const expiryFrom = new Intl.DateTimeFormat("sv-SE", { timeZone: "Asia/Kolkata", dateStyle: "short" }).format(Date.now() - 56 * 86_400_000);
  const now = new Date().toISOString();
  const job = {
    id: "done", account_id: "a", requested_by: user, kind: "options_expired", underlying: "NIFTY 50", interval: "1minute", from: "2026-06-10", to: "2026-12-26",
    instrument_count: 1, days_before_expiry: 7, strike_min: null, strike_max: null, status: "done", done: 1250, total: 1250, new_bars: 0, earliest_expiry_listed: null,
    days_before_first_bar: 0, days_without_bars: 0, error: null, created_at: now, updated_at: now, can_cancel: false,
  }; // prettier-ignore
  let held: Promise<void> | undefined; // while set, answers about BANKNIFTY wait for it
  const hold = () => {
    let release = () => {};
    held = new Promise((done) => (release = done));
    return () => {
      held = undefined;
      release();
    };
  };
  await page.route("**/api/v1/brokers/accounts", (r) =>
    r.fulfill({ json: [account({ id: "a", client_code: "UPA", status: "connected", token_expires_at: "2099-01-01T00:00:00Z" })] }),
  );
  await page.route("**/api/v1/instruments/search?*", async (r) => {
    const query = new URL(r.request().url()).searchParams;
    const q = (query.get("q") ?? "").toUpperCase();
    if (q === "BANKNIFTY") await held;
    const hits = MASTER.filter((i) => i.segment === query.get("segment") && (i.tradingsymbol.startsWith(q) || i.symbol.startsWith(q)));
    await r.fulfill({ json: hits }).catch(() => {}); // the panel may have given the question up
  });
  await page.route("**/api/v1/data/**", (r) => {
    if (r.request().method() === "POST") {
      posted.push(r.request().postDataJSON() as object);
      const detail = "1 is not a current index in the instrument master with an Upstox key";
      return r.fulfill({ status: 422, contentType: "application/problem+json", json: { title: "x", status: 422, code: "DOWNLOAD_SPEC_INVALID", detail } });
    }
    if (!r.request().url().includes("/data/jobs")) return r.fulfill({ json: [] });
    return r.fulfill({
      json: [
        { ...job, days_without_bars: 2, days_before_first_bar: 5, earliest_expiry_listed: "2026-07-02", strike_min: "22000", strike_max: "25000.5" },
        { ...job, id: "clean" },
        { ...job, id: "plan", status: "failed", total: 0, done: 0, error: "BROKER_PLAN_REQUIRED: expired contracts need the Upstox Plus plan" },
      ],
    });
  });
  await reopen(page);
  const { dl, index: box, chosen, matches, field, kind, start, alert, jobs } = panel();
  const retype = async (text: string) => {
    await page.keyboard.press("ControlOrMeta+a");
    await page.keyboard.type(text);
  };

  // "Done" never reads as "all there" when it isn't.
  await expect(jobs).toHaveCount(3);
  await expect(jobs.nth(0)).toContainText("WITH GAPS");
  await expect(jobs.nth(0)).toContainText("2 trading days had no data from any contract");
  await expect(jobs.nth(0)).toContainText("5 trading days came before the first price");
  await expect(jobs.nth(0)).toContainText("Expiries before 2026-07-02 aren't available from Upstox");
  await expect(jobs.nth(0)).toContainText("strikes 22000 to 25000.5, 7 days before expiry");
  await expect(jobs.nth(1)).toContainText("DONE");
  await expect(jobs.nth(1)).not.toContainText("WITH GAPS");
  await expect(jobs.nth(2)).toContainText("need the Upstox Plus plan");

  // Something in the first form, to find again at the end.
  await tabTo(page, dl.getByRole("combobox", { name: "Search symbols" }));
  await page.keyboard.type("half typed");
  await fill(page, field("From"), "2024-01-01");
  await tabTo(page, kind("Instruments"), "Shift+Tab");
  await page.keyboard.press("ArrowRight");

  // Indices only, and no guess for a name that isn't one.
  await tabTo(page, box);
  await page.keyboard.type("nifty");
  await expect(matches).toHaveText([/^NIFTY 50/, /^NIFTY BANK/]);
  await retype("bogus");
  await page.keyboard.press("Enter");
  await expect(chosen).toContainText("No index is called BOGUS.");
  await expect(box).toHaveValue("bogus");

  // An answer that comes after the text has changed is dropped. The later question is answered after it.
  let release = hold();
  await retype("banknifty");
  await page.keyboard.press("Enter");
  await expect(chosen).toContainText("looking up");
  await retype("sens");
  release();
  await page.keyboard.type("e");
  await expect(matches).toHaveText([/^SENSEX BSE/]);
  await expect(box).toHaveValue("sense");
  await expect(chosen).toHaveText("No index chosen yet.");

  // One that comes while the other form is open is taken, but starts nothing and leaves the focus alone.
  release = hold();
  await retype("banknifty");
  await page.keyboard.press("Enter");
  await tabTo(page, start);
  await page.keyboard.press("Enter");
  await expect(alert).toContainText("still being looked up");
  await tabTo(page, kind("Expired index options"), "Shift+Tab");
  await page.keyboard.press("ArrowLeft");
  release();
  await expect(chosen).toContainText("Chosen: NIFTY BANK");
  await expect(kind("Instruments")).toBeFocused();
  await page.keyboard.press("ArrowRight");
  await expect(alert).toHaveCount(0);

  // Text left in the box blocks a start, with everything else that is wrong; the index stays chosen.
  await tabTo(page, box);
  await page.keyboard.type("sens");
  await fill(page, field("Days before expiry"), "91");
  await fill(page, field("Expiries from"), expiryFrom);
  await fill(page, field("Strikes from (₹)"), "22,000");
  await fill(page, field("Strikes to (₹)"), "9000");
  await page.keyboard.press("Enter");
  for (const problem of ["typed but not chosen", "0 to 90", "Strikes from must be"]) await expect(alert).toContainText(problem);
  await expect(chosen).toContainText("Chosen: NIFTY BANK");
  await fill(page, field("Strikes from (₹)"), "22000.50", "Shift+Tab");
  await expect(alert).toContainText("Strikes to is below Strikes from");
  expect(posted).toEqual([]);

  // Settled, it is sent as typed: strikes as strings, trailing zero and all.
  await fill(page, field("Strikes to (₹)"), "25000");
  await fill(page, field("Days before expiry"), "10", "Shift+Tab");
  await tabTo(page, box, "Shift+Tab");
  await retype("nifty 50");
  await page.keyboard.press("Enter");
  await expect(chosen).toContainText("Chosen: NIFTY 50 NSE IDX");
  await expect(alert).toHaveCount(0);
  await tabTo(page, start);
  await page.keyboard.press("Enter");
  await expect(alert).toContainText("NIFTY 50 NSE IDX is not a current index"); // the gateway names it by id
  expect(posted).toEqual([
    { account_id: "a", underlying_id: 1, interval: "1minute", expiry_from: expiryFrom, days_before_expiry: 10, strike_min: "22000.50", strike_max: "25000" },
  ]);

  // Both forms kept what was typed.
  await tabTo(page, kind("Expired index options"), "Shift+Tab");
  await page.keyboard.press("ArrowLeft");
  await expect(dl.getByRole("combobox", { name: "Search symbols" })).toHaveValue("half typed");
  await expect(field("From")).toHaveValue("2024-01-01");
  await page.keyboard.press("ArrowRight");
  await expect(field("Strikes from (₹)")).toHaveValue("22000.50");
  await expect(chosen).toContainText("Chosen: NIFTY 50 NSE IDX");
  await page.unrouteAll({ behavior: "ignoreErrors" });
});
