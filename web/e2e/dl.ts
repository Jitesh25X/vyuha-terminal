import { expect, type Page } from "@playwright/test";
import { run } from "./session";

// Shared by the DL panel's tests (panel-*.spec.ts).

/** An account as GET /brokers/accounts gives it, for stubbed answers. */
export const account = (over: object) => ({
  id: "00000000-0000-4000-8000-000000000001", broker: "upstox", client_code: "UP1", holder_name: "Desk", status: "awaiting_login", data_entitled: true, can_login: true, ...over,
}); // prettier-ignore

/** Reloads and opens the DL panel again. */
export async function reopen(page: Page) {
  await page.reload();
  await expect(page.getByLabel("Status")).toBeVisible(); // the session is back
  await run(page, "DL");
}

/** Presses Tab (or Shift+Tab) until the control has the focus, as a keyboard user would. */
export async function tabTo(page: Page, control: ReturnType<Page["locator"]>, key = "Tab") {
  await expect(control).toBeVisible(); // it may still be loading, and Tab would walk past
  for (let i = 0; i < 25; i++) {
    if (await control.evaluateAll((els) => els.includes(document.activeElement as HTMLElement))) return;
    await page.keyboard.press(key);
  }
  await expect(control, `not reached with ${key}`).toBeFocused();
}

/** Tabbing into a text box selects what is in it, so typing replaces it. */
export async function fill(page: Page, box: ReturnType<Page["locator"]>, text: string, key = "Tab") {
  await tabTo(page, box, key);
  await page.keyboard.type(text);
  await expect(box).toHaveValue(text);
}
