import { readFileSync } from "node:fs";
import { expect, test, type APIRequestContext } from "@playwright/test";
import { enrollAndSignIn } from "./session";

// F-RS-1 through the real gateway and the real quant service, against gateway/cmd/fakeupstox: progress, a re-run
// that fetches nothing, cancel, resume, the catalogue, and the broker token staying out of answers and logs. It
// drives the API with a signed-in session.

const user = process.env["VYUHA_E2E_DL_USER"] ?? "";
const password = process.env["VYUHA_E2E_PASSWORD"] ?? "";
const brokerToken = process.env["VYUHA_E2E_DL_TOKEN"] ?? "";
const upstox = `http://${process.env["VYUHA_E2E_FAKEUPSTOX"] ?? ""}`;
const RELIANCE = 1001;
const INFY = 1002;
const BARS_A_DAY = 3; // what the fake serves for 1minute

type Status = "queued" | "running" | "done" | "failed" | "cancelled";
interface Started { job_id: string; status: Status; total: number; done: number; from: string; to: string } // prettier-ignore
interface Job extends Omit<Started, "job_id"> {
  id: string;
  requested_by: string;
  instrument_count: number;
  new_bars: number;
  error: string | null;
  can_cancel: boolean;
}
interface Dataset { instrument_id: number; tradingsymbol: string; interval: string; source: string; from: string; to: string; row_count: number } // prettier-ignore

function weekdays(from: string, to: string): number {
  let n = 0;
  for (const d = new Date(from); d <= new Date(to); d.setUTCDate(d.getUTCDate() + 1)) {
    if (d.getUTCDay() % 6 !== 0) n++;
  }
  return n;
}

/** Calls /api/v1 as the signed-in user. No answer, whatever its status, may hold the broker token. */
class Api {
  constructor(private readonly request: APIRequestContext, private readonly bearer: string) {} // prettier-ignore

  async call<T>(method: "GET" | "POST", path: string, status: number, data?: object): Promise<T> {
    const res = await this.request.fetch(`/api/v1${path}`, {
      method,
      headers: { Authorization: `Bearer ${this.bearer}` },
      ...(data && { data }),
    });
    const body = await res.text();
    expect(body.includes(brokerToken) || JSON.stringify(res.headers()).includes(brokerToken), `${method} ${path} shows the broker token`).toBe(false);
    expect(res.status(), `${method} ${path}: ${body}`).toBe(status);
    return JSON.parse(body) as T;
  }

  job(id: string): Promise<Job> {
    return this.call<Job>("GET", `/data/jobs/${id}`, 200);
  }

  /** Polls until the job has ended; returns every state seen, the last one first. */
  async untilEnded(id: string): Promise<[Job, ...Job[]]> {
    const seen: Job[] = [];
    await expect
      .poll(async () => (seen.unshift(await this.job(id)), seen[0]?.status), { timeout: 30_000, intervals: [100] })
      .toMatch(/^(done|failed|cancelled)$/);
    return seen as [Job, ...Job[]];
  }
}

test("downloads: progress, idempotent re-run, cancel, resume, datasets, and no token anywhere", async ({ page, request }) => {
  test.setTimeout(120_000);
  expect(user && brokerToken, "run through make e2e").toBeTruthy();
  const slow = async (ms: number) => expect((await request.post(`${upstox}/delay?ms=${ms}`)).status()).toBe(204);
  const broker = async () => (await (await request.get(`${upstox}/stats`)).json()) as { requests: number; refused: number };

  const session = page.waitForResponse((r) => r.url().endsWith("/api/v1/auth/mfa/enroll/confirm") && r.ok());
  await enrollAndSignIn(page, user, password);
  const api = new Api(request, ((await (await session).json()) as { access_token: string }).access_token);
  const accounts = await api.call<{ id: string }[]>("GET", "/brokers/accounts", 200);
  expect(accounts).toHaveLength(1);
  const spec = (instrument_ids: number[], from: string, to: string) => ({ account_id: accounts[0]?.id, instrument_ids, interval: "1minute", from, to });

  try {
    // Two symbols, four months: one request per symbol and month, slowed so that progress can be seen.
    await slow(300);
    const first = spec([RELIANCE, INFY], "2024-01-01", "2024-04-30");
    const started = await api.call<Started>("POST", "/data/jobs", 202, first);
    expect(started).toMatchObject({ total: 8, done: 0, from: "2024-01-01", to: "2024-04-30" });
    const [done, ...before] = await api.untilEnded(started.job_id);
    const bars = 2 * BARS_A_DAY * weekdays("2024-01-01", "2024-04-30");
    expect(done).toMatchObject({ status: "done", total: 8, done: 8, new_bars: bars, error: null, can_cancel: false, requested_by: user, instrument_count: 2 });
    const partial = before.filter((j) => j.status === "running" && j.done > 0 && j.done < 8);
    expect(new Set(partial.map((j) => j.done)).size, "distinct progress steps seen").toBeGreaterThan(1);
    expect(await broker()).toEqual({ requests: 8, refused: 0 });

    // The same again: nothing asked of the broker, nothing new.
    const again = await api.call<Started>("POST", "/data/jobs", 202, first);
    expect((await api.untilEnded(again.job_id))[0]).toMatchObject({ status: "done", total: 0, new_bars: 0, error: null });
    expect(await broker()).toEqual({ requests: 8, refused: 0 });

    // Two years, a second a month: cancelled part-way. Meanwhile nothing else may start.
    await slow(1_000);
    const long = spec([RELIANCE], "2022-01-01", "2023-12-31");
    const { job_id: id, total } = await api.call<Started>("POST", "/data/jobs", 202, long);
    expect(total).toBe(24);
    await expect.poll(async () => (await api.job(id)).done, { timeout: 15_000, intervals: [100] }).toBeGreaterThan(0);
    expect(await api.job(id)).toMatchObject({ status: "running", can_cancel: true });
    expect(await api.call<{ code: string }>("POST", "/data/jobs", 409, first)).toMatchObject({ code: "DOWNLOAD_ALREADY_RUNNING" });
    expect(await api.call<Job>("POST", `/data/jobs/${id}/cancel`, 200)).toMatchObject({ status: "cancelled", can_cancel: false });
    const asked = (await broker()).requests;
    await page.waitForTimeout(2_500); // time for two more requests, if it hadn't stopped
    expect((await broker()).requests, "one request may have been on its way").toBeLessThanOrEqual(asked + 1);
    const cancelled = await api.job(id);
    expect(cancelled.status).toBe("cancelled");
    expect(cancelled.done).toBeLessThan(24);

    // The same job once more is a new one, for only what the cancelled one hadn't recorded.
    await slow(0);
    const beforeRest = (await broker()).requests;
    const rest = await api.call<Started>("POST", "/data/jobs", 202, long);
    expect(rest.job_id).not.toBe(id);
    expect(rest.total).toBe(24 - cancelled.done);
    expect((await api.untilEnded(rest.job_id))[0]).toMatchObject({ status: "done", done: rest.total, error: null });
    expect((await broker()).requests - beforeRest).toBe(rest.total);

    const jobs = await api.call<Job[]>("GET", "/data/jobs", 200);
    expect(jobs.map((j) => [j.id, j.status])).toEqual([[rest.job_id, "done"], [id, "cancelled"], [again.job_id, "done"], [started.job_id, "done"]]); // prettier-ignore

    // The catalogue: every weekday's bars exactly once, whichever run brought them.
    const datasets = await api.call<Dataset[]>("GET", "/data/datasets", 200);
    const row = (instrument_id: number, tradingsymbol: string, from: string) => ({
      instrument_id, tradingsymbol, interval: "1minute", source: "upstox", row_count: BARS_A_DAY * weekdays(from, "2024-04-30"),
    }); // prettier-ignore
    expect(datasets).toHaveLength(2);
    expect(datasets[0]).toMatchObject(row(INFY, "INFY", "2024-01-01"));
    expect(datasets[1]).toMatchObject(row(RELIANCE, "RELIANCE", "2022-01-01"));
    expect(new Date(datasets[1]?.from ?? 0).toISOString()).toBe("2022-01-03T03:45:00.000Z"); // Monday 09:15 IST
    expect(new Date(datasets[1]?.to ?? 0).toISOString()).toBe("2024-04-30T09:59:00.000Z"); // Tuesday 15:29 IST

    // The logs are the real ones (each says something only it would), and the token is in neither.
    const logs = { gateway: process.env["VYUHA_E2E_GATEWAY_LOG"] ?? "", quant: process.env["VYUHA_E2E_QUANT_LOG"] ?? "" };
    const says = { gateway: `/api/v1/data/jobs/${id}/cancel`, quant: `download job ${id} started` };
    for (const service of ["gateway", "quant"] as const) {
      const text = readFileSync(logs[service], "utf8");
      expect(text).toContain(says[service]);
      expect(text.includes(brokerToken), `the ${service} log shows the broker token`).toBe(false);
    }
  } finally {
    await slow(0);
  }
});
