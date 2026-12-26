import { expect, test, type Page } from "@playwright/test";
import { enrollAndSignIn, run } from "./session";

// F-RS-1, the DL panel, keyboard only, against the real gateway and quant service and gateway/cmd/fakeupstox: build
// a job, watch it finish, find it in the catalogue, cancel a slow one. A second test, on stubbed answers, holds the
// builder to never losing, guessing or switching anything by itself. Both share one signed-in page: a user can enrol
// TOTP only once.
//
// Order: downloads.spec.ts counts every job, dataset and broker request, so nothing may have been downloaded before
// it. Files run one at a time in name order, hence "panel-…". This test counts only what it adds (dates that spec
// doesn't use) and leaves no job running, so it also passes alone and doesn't disturb what follows.

const user = process.env["VYUHA_E2E_DLUI_USER"] ?? "";
const password = process.env["VYUHA_E2E_PASSWORD"] ?? "";
const upstox = `http://${process.env["VYUHA_E2E_FAKEUPSTOX"] ?? ""}`;
const NOT_ENTITLED = "No market-data entitlement — ask admin to map a data-enabled account";

const account = (over: object) => ({
  id: "00000000-0000-4000-8000-000000000001", broker: "upstox", client_code: "UP1", holder_name: "Desk", status: "awaiting_login", data_entitled: true, can_login: true, ...over,
}); // prettier-ignore

async function reopen(page: Page) {
  await page.reload();
  await expect(page.getByLabel("Status")).toBeVisible(); // the session is back
  await run(page, "DL");
}

/** Presses Tab (or Shift+Tab) until the control has the focus, as a keyboard user would. */
async function tabTo(page: Page, control: ReturnType<Page["locator"]>, key = "Tab") {
  await expect(control).toBeVisible(); // it may still be loading, and Tab would walk past
  for (let i = 0; i < 25; i++) {
    if (await control.evaluateAll((els) => els.includes(document.activeElement as HTMLElement))) return;
    await page.keyboard.press(key);
  }
  await expect(control, `not reached with ${key}`).toBeFocused();
}

/** Tabbing into a text box selects what is in it, so typing replaces it. */
async function fill(page: Page, box: ReturnType<Page["locator"]>, text: string, key = "Tab") {
  await tabTo(page, box, key);
  await page.keyboard.type(text);
  await expect(box).toHaveValue(text);
}

test.describe.configure({ mode: "serial" }); // a failure would restart the worker, and with it the enrolment
let page: Page;
test.beforeAll(async ({ browser }) => {
  expect(user, "run through make e2e").not.toBe("");
  page = await browser.newPage();
  await enrollAndSignIn(page, user, password);
});
test.afterAll(() => page.close());

test("DL: build a job, progress, catalogue and cancel, by keyboard", async ({ request }) => {
  test.setTimeout(120_000);
  const slow = async (ms: number) => expect((await request.post(`${upstox}/delay?ms=${ms}`)).status()).toBe(204);

  // Why there is no account to use (stubbed: this user's own account is fine).
  const accounts = "**/api/v1/brokers/accounts";
  await page.route(accounts, (r) =>
    r.fulfill({ json: [account({}), account({ id: "2", broker: "zerodha", client_code: "KT1" }), account({ id: "3", client_code: "UP2", data_entitled: false })] }),
  );
  await reopen(page);
  const dl = page.getByRole("region", { name: "DL", exact: true });
  const why = dl.getByRole("list", { name: "Accounts that can't be used" });
  await expect(why).toContainText("Upstox UP1: today's broker login is needed");
  await expect(why).toContainText("Kite KT1: not Upstox");
  await expect(why).toContainText(`Upstox UP2: ${NOT_ENTITLED}`);
  await tabTo(page, dl.getByRole("button", { name: "Log in Upstox UP1" }));
  await page.unroute(accounts);
  await reopen(page);

  const search = dl.getByRole("combobox", { name: "Search symbols" });
  const paste = dl.getByLabel("Or paste a list");
  const picked = dl.getByRole("listbox", { name: "Selected instruments" });
  const start = dl.getByRole("button", { name: "Start download" });
  const jobs = dl.getByRole("list", { name: "Download jobs" }).getByRole("listitem");
  const running = jobs.filter({ hasText: "RUNNING" });
  try {
    await slow(400);
    // Search, choose with the arrows, Enter.
    await tabTo(page, dl.getByRole("combobox", { name: "Account" }));
    await expect(dl.getByRole("combobox", { name: "Account" })).toHaveText("Upstox E2EUP1 · E2E Desk");
    await tabTo(page, search);
    await page.keyboard.type("rel");
    await expect(dl.getByRole("option", { name: /^RELIANCE NSE/ })).toBeVisible();
    await page.keyboard.press("ArrowDown"); // the only match: stays on it
    await page.keyboard.press("Enter");
    await expect(picked.getByRole("option")).toHaveCount(1);
    await expect(search).toBeFocused();

    // A list: one is new, one is there already, one doesn't exist. That one must be settled before a start.
    await tabTo(page, paste);
    await page.keyboard.type("NSE:INFY, reliance\nNOSUCH");
    await page.keyboard.press("Control+Enter");
    await expect(dl.getByRole("status", { name: "Symbols" })).toHaveText("Added 1, 1 already in the list");
    await expect(picked.getByRole("option")).toHaveText([/^RELIANCE NSE/, /^INFY NSE/]);
    await fill(page, dl.getByLabel("From", { exact: true }), "2024-06-01");
    await fill(page, dl.getByLabel("To", { exact: true }), "2024-05-01");
    await page.keyboard.press("Enter");
    await expect(dl.getByRole("alert")).toContainText("1 symbol is not settled");
    await expect(dl.getByRole("alert")).toContainText("To is before From");
    await expect(dl.getByRole("group", { name: "Symbols to settle" })).toContainText("No instrument is called NOSUCH");
    await tabTo(page, dl.getByRole("button", { name: "Leave out 1" }), "Shift+Tab");
    await page.keyboard.press("Enter");
    await expect(search).toBeFocused(); // the button is gone, the focus isn't lost

    // 1minute, four months, two symbols: eight requests.
    await tabTo(page, dl.getByRole("combobox", { name: "Interval", exact: true }));
    await page.keyboard.type("1");
    await expect(dl.getByRole("combobox", { name: "Interval", exact: true })).toHaveValue("1minute");
    await fill(page, dl.getByLabel("To", { exact: true }), "2024-09-30");
    await tabTo(page, start);
    await page.keyboard.press("Enter");
    await expect(dl.getByRole("status", { name: "Started" })).toHaveText("Started: 2024-06-01 to 2024-09-30, 8 requests to the broker, under a minute.");
    const first = jobs.filter({ hasText: "2024-06-01 → 2024-09-30" });
    await expect(first).toContainText(`2 instruments`);
    await expect(first).toContainText(`by ${user}`);
    await expect(first).toContainText(/RUNNING.*[1-7]\/8/);
    await expect(first).toContainText(/DONE.*8\/8/, { timeout: 15_000 });
    await expect(first).toContainText(/[1-9]\d* new bars, latest run/);
    await expect(first.getByRole("button")).toHaveCount(0);

    // The catalogue follows by itself.
    const datasets = dl.getByRole("table", { name: "Datasets" });
    await expect(datasets.getByRole("row", { name: /^INFY NSE 1minute .* 2024-09-30 15:29 .* upstox$/ })).toBeVisible();
    await expect(datasets.getByRole("row", { name: /^RELIANCE NSE 1minute .* 2024-09-30 15:29 .* upstox$/ })).toBeVisible();

    // A slow one: a second start is refused, then it is cancelled part-way.
    await slow(1_500);
    await fill(page, dl.getByLabel("From", { exact: true }), "2025-01-01", "Shift+Tab");
    await fill(page, dl.getByLabel("To", { exact: true }), "2025-12-31");
    await page.keyboard.press("Enter");
    await expect(running).toContainText(/[1-9]\d*\/24/, { timeout: 15_000 });
    await tabTo(page, start);
    await page.keyboard.press("Enter");
    await expect(dl.getByRole("alert")).toContainText("Another download is running, and only one runs at a time.");
    const cancel = dl.getByRole("button", { name: "Cancel 1minute download 2025-01-01 to 2025-12-31" });
    await tabTo(page, cancel);
    await page.keyboard.press("Enter");
    const second = jobs.filter({ hasText: "2025-01-01 → 2025-12-31" });
    await expect(second).toContainText(/CANCELLED.*\d+\/24/);
    await expect(second.getByRole("button", { name: /^Cancel/ })).toBeFocused(); // still there while it has the focus
    await page.keyboard.press("Tab");
    await expect(second.getByRole("button")).toHaveCount(0);
    await expect(jobs.first()).toContainText("CANCELLED"); // newest first

    // Day bars show their IST date, though they are stamped 18:30 UTC the day before.
    await slow(0);
    await tabTo(page, dl.getByRole("combobox", { name: "Interval", exact: true }), "Shift+Tab");
    await page.keyboard.type("d");
    await fill(page, dl.getByLabel("From", { exact: true }), "2024-07-01"); // a Monday
    await fill(page, dl.getByLabel("To", { exact: true }), "2024-07-05");
    await page.keyboard.press("Enter");
    await expect(datasets.getByRole("row", { name: "INFY NSE day 2024-07-01 2024-07-05 5 upstox" })).toBeVisible({ timeout: 15_000 });
    await expect(running).toHaveCount(0);
  } finally {
    await slow(0);
  }
});

const instrument = (id: number, tradingsymbol: string, symbol = tradingsymbol) => ({
  id, exchange: "NSE", segment: symbol === tradingsymbol ? "EQ" : "IDX", tradingsymbol, symbol, lot_size: 1, tick_size: "0.05", fo_ban: false,
}); // prettier-ignore
const MASTER = [
  instrument(1, "NIFTY 50", "NIFTY"),
  instrument(2, "NIFTY BANK", "BANKNIFTY"),
  ...["AAA", "BBB", "CCC", "DDD", "EEE", "FFF"].map((s, i) => instrument(10 + i, s)),
  ...Array.from({ length: 12 }, (_, i) => instrument(30 + i, `GGG${String.fromCharCode(65 + i)}`)),
  ...["HHH", "JJJ"].flatMap((s, i) => [instrument(50 + i, s), { ...instrument(60 + i, s), exchange: "BSE" }]),
];

/** A paste event on the focused element, without touching the machine's clipboard. */
async function pasteText(page: Page, text: string) {
  await page.evaluate((t) => {
    const clipboardData = new DataTransfer();
    clipboardData.setData("text", t);
    document.activeElement?.dispatchEvent(new ClipboardEvent("paste", { clipboardData, bubbles: true, cancelable: true }));
  }, text);
}

test("DL: no text is lost, no name guessed, no account switched, and polls don't scroll", async () => {
  test.setTimeout(90_000);
  const live = { status: "connected", token_expires_at: "2099-01-01T00:00:00Z" };
  let accounts = [account({ ...live, id: "a", client_code: "UPA" }), account({ ...live, id: "b", client_code: "UPB" })];
  let lookupMs = 0;
  let down = false;
  let polls = 0;
  let refusal = {};
  const posted: { account_id: string }[] = [];
  await page.route("**/api/v1/brokers/accounts", (r) => r.fulfill({ json: accounts }));
  await page.route("**/api/v1/instruments/search?*", async (r) => {
    const q = new URL(r.request().url()).searchParams.get("q") ?? "";
    await new Promise((done) => setTimeout(done, lookupMs));
    if (down) return r.fulfill({ status: 503, json: { title: "down" } });
    await r.fulfill({ json: MASTER.filter((i) => i.tradingsymbol.startsWith(q) || i.symbol.startsWith(q)) });
  });
  await page.route("**/api/v1/data/jobs*", (r) => {
    if (r.request().method() === "POST") {
      posted.push(r.request().postDataJSON() as { account_id: string });
      return r.fulfill({ status: 422, contentType: "application/problem+json", json: refusal });
    }
    const now = new Date().toISOString();
    const job = { account_id: "a", requested_by: user, interval: "day", from: "2024-01-01", to: "2024-02-01", instrument_count: 1, total: 999, new_bars: 0, error: null, created_at: now, updated_at: now };
    polls++;
    return r.fulfill({ json: Array.from({ length: 15 }, (_, i) => ({ ...job, id: `j${i}`, status: i ? "done" : "running", done: polls, can_cancel: !i })) });
  });
  await reopen(page);

  const dl = page.getByRole("region", { name: "DL", exact: true });
  const search = dl.getByRole("combobox", { name: "Search symbols" });
  const paste = dl.getByLabel("Or paste a list");
  const picked = dl.getByRole("listbox", { name: "Selected instruments" });
  const note = dl.getByRole("status", { name: "Symbols" });
  const settle = dl.getByRole("group", { name: "Symbols to settle" });
  const start = dl.getByRole("button", { name: "Start download" });
  const chosen = dl.getByRole("combobox", { name: "Account" });
  const clear = async () => {
    await tabTo(page, dl.getByRole("button", { name: "Clear all" }));
    await page.keyboard.press("Enter");
    await expect(picked).toHaveCount(0);
  };

  // NIFTY BANK is the bank index: typed (Enter before any match shows), pasted alone, and in a list.
  await tabTo(page, search);
  await page.keyboard.type("nifty bank");
  await page.keyboard.press("Enter");
  await expect(picked.getByRole("option")).toHaveText([/^NIFTY BANK NSE IDX/]);
  await clear();
  await pasteText(page, "NIFTY BANK");
  await expect(picked.getByRole("option")).toHaveText([/^NIFTY BANK NSE IDX/]);
  await clear();
  await pasteText(page, "AAA\nNIFTY BANK\nBBB");
  await expect(picked.getByRole("option")).toHaveText([/^AAA/, /^NIFTY BANK NSE IDX/, /^BBB/]);
  await clear();

  // A name that isn't one: its words are shown, none is taken, and leaving it out leaves all of it out.
  await pasteText(page, "NIFTY BANKS");
  await expect(settle).toContainText("No instrument is called NIFTY BANKS. Word by word: NIFTY is NIFTY 50 NSE IDX; BANKS is not a name.");
  await expect(picked).toHaveCount(0);
  await tabTo(page, settle.getByRole("button", { name: "Leave out NIFTY BANKS" }));
  await page.keyboard.press("Enter");
  await expect(settle).toHaveCount(0);
  await expect(picked).toHaveCount(0);

  // A lookup that failed isn't "no such name": it can be retried, and the focus doesn't go down with the button.
  down = true;
  await pasteText(page, "AAA,BBB");
  await expect(settle).toContainText("Lookup failed for AAA, BBB");
  down = false;
  await tabTo(page, settle.getByRole("button", { name: "Retry 2" }));
  await page.keyboard.press("Enter");
  await expect(search).toBeFocused();
  await expect(picked.getByRole("option")).toHaveText([/^AAA/, /^BBB/]);
  await expect(settle).toHaveCount(0);
  await clear();

  // Lists pasted while a lookup runs wait in the paste box, one below the other.
  lookupMs = 1_000;
  await pasteText(page, "AAA,BBB");
  await expect(note).toContainText("looking up");
  await pasteText(page, "CCC,DDD");
  await pasteText(page, "EEE,FFF");
  await expect(note).toContainText("Not added yet: another lookup is running.");
  await expect(paste).toHaveValue("CCC,DDD\nEEE,FFF");
  await expect(picked.getByRole("option")).toHaveText([/^AAA/, /^BBB/]);
  await expect(paste).toHaveValue("CCC,DDD\nEEE,FFF");
  lookupMs = 0;
  await tabTo(page, paste);
  await page.keyboard.press("Control+Enter");
  await expect(picked.getByRole("option")).toHaveCount(6);
  await expect(paste).toHaveValue("");

  // So does a list that is too long, and it blocks a start until it is dealt with.
  const long = Array.from({ length: 501 }, (_, i) => `S${i}`).join();
  await tabTo(page, search, "Shift+Tab");
  await pasteText(page, long);
  await expect(note).toContainText("That is 501 symbols, and one job takes 500.");
  await expect(paste).toHaveValue(long);
  await tabTo(page, start);
  await page.keyboard.press("Enter");
  await expect(dl.getByRole("alert")).toHaveText(/^Some symbols are typed but not added/);
  await tabTo(page, paste, "Shift+Tab");
  await page.keyboard.press("ControlOrMeta+a");
  await page.keyboard.type("x");
  await expect(paste).toHaveValue("x");
  await expect(note).not.toContainText("501"); // the note goes with its cause
  await page.keyboard.press("Backspace");
  await expect(paste).toHaveValue("");
  await expect(dl.getByRole("alert")).toHaveCount(0); // the list of what blocks a start follows the form
  expect(posted).toHaveLength(0);

  // Settling with a held Enter: the first press leaves one out, and the repeats do nothing to the other.
  const all = await picked.getByRole("option").count();
  await tabTo(page, search, "Shift+Tab");
  await pasteText(page, "HHH,JJJ");
  await tabTo(page, settle.getByRole("button", { name: "Leave out HHH" }));
  for (let i = 0; i < 4; i++) await page.keyboard.down("Enter");
  await page.keyboard.up("Enter");
  await expect(settle).toBeFocused();
  await expect(settle).toContainText("JJJ: which one?");
  await expect(settle).not.toContainText("HHH");
  await expect(picked.getByRole("option")).toHaveCount(all);
  await tabTo(page, settle.getByRole("button", { name: "Leave out JJJ" }));
  await page.keyboard.press("Enter");
  await expect(search).toBeFocused();

  // "Clear all" and a paste in one go, with no time between them for the focus to come back.
  await dl.getByRole("button", { name: "Clear all" }).evaluate((button) => {
    (button as HTMLButtonElement).click();
    const clipboardData = new DataTransfer();
    clipboardData.setData("text", "AAA,BBB,CCC");
    document.activeElement?.dispatchEvent(new ClipboardEvent("paste", { clipboardData, bubbles: true, cancelable: true }));
  });
  await expect(picked.getByRole("option")).toHaveText([/^AAA/, /^BBB/, /^CCC/]);

  // The highlight stays on its instrument when the list grows after a Delete at its end.
  await tabTo(page, picked);
  await page.keyboard.press("End");
  await page.keyboard.press("Delete");
  await expect(picked.getByRole("option", { selected: true })).toHaveText(/^BBB/);
  await tabTo(page, search, "Shift+Tab");
  await pasteText(page, "DDD,EEE");
  await expect(picked.getByRole("option")).toHaveCount(4);
  await expect(picked.getByRole("option", { selected: true })).toHaveText(/^BBB/);
  await tabTo(page, picked);
  await page.keyboard.press("Delete");
  await expect(picked.getByRole("option")).toHaveText([/^AAA/, /^DDD/, /^EEE/]);
  await clear();

  // The matches: polls don't scroll them, and reopening starts at the top, so Enter picks a row in view.
  const matches = dl.getByRole("listbox", { name: "Search symbols: matches" });
  const box = matches.locator("..");
  await page.keyboard.type("ggg");
  await expect(matches.getByRole("option")).toHaveCount(12);
  await box.evaluate((el) => el.scrollTo(0, 40));
  const open = polls;
  await expect(dl.getByText(`${open + 2}/999`).first()).toBeAttached({ timeout: 10_000 });
  expect(await box.evaluate((el) => el.scrollTop)).toBe(40);
  for (let i = 0; i < 11; i++) await page.keyboard.press("ArrowDown");
  await expect(matches.getByRole("option", { selected: true })).toHaveText(/^GGGL/);
  await page.keyboard.press("Escape");
  await expect(matches).toHaveCount(0);
  await page.keyboard.press("ArrowDown");
  await expect(matches.getByRole("option", { selected: true })).toHaveText(/^GGGA/);
  await page.keyboard.press("ArrowDown");
  await page.keyboard.press("Tab"); // away and back
  await expect(paste).toBeFocused();
  await page.keyboard.press("Shift+Tab");
  await page.keyboard.press("ArrowDown");
  await page.keyboard.press("Enter");
  await expect(picked.getByRole("option")).toHaveText([/^GGGA/]);

  // The mouse's × on the last one gives the focus back too.
  await picked.getByText("×").click();
  await expect(picked).toHaveCount(0);
  await expect(search).toBeFocused();
  await pasteText(page, "AAA,BBB,CCC,DDD,EEE,FFF");
  await expect(picked.getByRole("option")).toHaveCount(6);

  // Polls redraw the panel; they don't move it.
  const top = () => dl.locator("form").evaluate((form) => form.parentElement?.scrollTop ?? -1);
  await dl.locator("form").evaluate((form) => form.parentElement?.scrollTo(0, 1e6));
  const before = await top();
  expect(before, "the panel is too tall to need scrolling").toBeGreaterThan(300);
  const seen = polls;
  await expect(dl.getByText(`${seen + 2}/999`).first()).toBeVisible({ timeout: 10_000 });
  expect(await top()).toBe(before);

  // A refusal names what was submitted, even once that is no longer selected.
  refusal = { title: "x", status: 422, code: "DOWNLOAD_SPEC_INVALID", detail: "not current in the instrument master with an Upstox key: 10" };
  await expect(chosen).toHaveValue("a");
  await tabTo(page, start);
  await page.keyboard.press("Enter");
  await expect(dl.getByRole("alert")).toContainText("Upstox key: AAA NSE");
  await tabTo(page, picked, "Shift+Tab");
  await page.keyboard.press("Home");
  await page.keyboard.press("Delete");
  await expect(picked.getByRole("option")).toHaveCount(5);
  await expect(dl.getByRole("alert")).toContainText("Upstox key: AAA NSE");

  // The account stops being usable: the panel asks, and doesn't go on with the other one.
  accounts = [account({ id: "a", client_code: "UPA" }), accounts[1]!];
  await tabTo(page, start);
  await page.keyboard.press("Enter"); // refused again, which re-reads the accounts
  await expect(dl.getByRole("status", { name: "Account" })).toContainText("Choose an account: the one shown before stopped being usable.");
  await expect(chosen).toHaveValue("");
  expect(posted.map((p) => p.account_id)).toEqual(["a", "a"]);
  await page.keyboard.press("Enter");
  await expect(dl.getByRole("alert")).toHaveText("Choose an account");
  expect(posted).toHaveLength(2);
  await tabTo(page, chosen, "Shift+Tab");
  await page.keyboard.type("Upstox UPB");
  await expect(chosen).toHaveValue("b");
  await expect(dl.getByRole("alert")).toHaveCount(0);
  await page.unrouteAll({ behavior: "ignoreErrors" });
});
