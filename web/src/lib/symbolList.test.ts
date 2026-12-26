import { describe, expect, it } from "vitest";
import type { Instrument } from "./api/types";
import { countSymbols, isPastedList, matchSymbol, parseSymbolList, parseToken, resolveSymbols, type SymbolToken } from "./symbolList";

let id = 0;
function inst(exchange: Instrument["exchange"], tradingsymbol: string, over: Partial<Instrument> = {}): Instrument {
  return { id: ++id, exchange, segment: "EQ", tradingsymbol, symbol: tradingsymbol, lot_size: 1, tick_size: "0.05", fo_ban: false, ...over };
}
const NSE = inst("NSE", "RELIANCE");
const BSE = inst("BSE", "RELIANCE");
const NIFTY = inst("NSE", "NIFTY 50", { segment: "IDX", symbol: "NIFTY" });
const BANK = inst("NSE", "NIFTY BANK", { segment: "IDX", symbol: "BANKNIFTY" });
const INFY = inst("NSE", "INFY");
const FUT = inst("NFO", "NIFTY26DECFUT", { segment: "FUT", symbol: "NIFTY" });

describe("parseSymbolList", () => {
  it.each<[string, string[]]>([
    ["RELIANCE", ["RELIANCE"]],
    ["reliance, infy;TCS\r\nSBIN\n\n", ["RELIANCE", "INFY", "TCS", "SBIN"]],
    ["NIFTY 50\tNIFTY BANK\tINFY", ["NIFTY 50", "NIFTY BANK", "INFY"]], // a spreadsheet row
    ["NIFTY BANK", ["NIFTY BANK"]],
    ["INFY\nnse:nifty   bank\nTCS", ["INFY", "NSE:NIFTY BANK", "TCS"]],
    ["INFY,infy, INFY", ["INFY"]],
    ["RELIANCE,NSE:RELIANCE", ["RELIANCE", "NSE:RELIANCE"]], // two ways to say it: both are looked up
    ["M&M;BAJAJ-AUTO", ["M&M", "BAJAJ-AUTO"]],
    ['"NIFTY 50","INFY"', ["NIFTY 50", "INFY"]],
    ['"NIFTY 50', ["NIFTY 50"]], // an unclosed quote loses nothing
    [" ,\n; ", []],
  ])("%j", (input, want) => {
    expect(parseSymbolList(input).map((t) => t.text)).toEqual(want);
  });

  it("counts a line too long to be one name by its words", () => {
    expect(countSymbols(parseSymbolList("NIFTY BANK\nINFY"))).toBe(2);
    expect(countSymbols(parseSymbolList(Array.from({ length: 501 }, (_, i) => `S${i}`).join(" ")))).toBe(501);
  });

  it.each<[string, boolean, boolean]>([
    ["INFY", true, false],
    ["INFY\r\n", true, false],
    ["INFY,TCS", false, true],
    ["INFY\nTCS", false, true],
    ["INFY\tTCS", false, true],
    ["INFY\t", true, false],
    ["NIFTY BANK", true, true],
    ["NIFTY BANK", false, false], // after "NSE:", say: part of what is being typed
  ])("isPastedList(%j, %s) = %s", (text, empty, want) => {
    expect(isPastedList(text, empty)).toBe(want);
  });

  it("splits off a known exchange only", () => {
    expect(parseToken("bse:tcs")).toEqual({ text: "BSE:TCS", symbol: "TCS", exchange: "BSE" });
    expect(parseToken("MCX:GOLD")).toEqual({ text: "MCX:GOLD", symbol: "MCX:GOLD" }); // finds nothing, and is shown whole
  });
});

describe("matchSymbol", () => {
  const match = (text: string, hits: Instrument[]) => matchSymbol(parseToken(text), hits);

  it("finds a single exact name", () => {
    expect(match("RELIANCE", [NSE, inst("NSE", "RELIANCEPP")])).toMatchObject({ kind: "found", instruments: [NSE] });
  });
  it("asks when it is listed twice, and the exchange settles it", () => {
    expect(match("RELIANCE", [NSE, BSE])).toMatchObject({ kind: "ambiguous", candidates: [NSE, BSE] });
    expect(match("BSE:RELIANCE", [NSE, BSE])).toMatchObject({ kind: "found", instruments: [BSE] });
    expect(match("NFO:RELIANCE", [NSE, BSE])).toMatchObject({ kind: "unknown" });
  });
  it("never settles for a longer name", () => {
    expect(match("RELI", [NSE])).toMatchObject({ kind: "unknown", token: { text: "RELI" } });
  });
  it("takes an index or share by its symbol, not that symbol's derivatives", () => {
    expect(match("NIFTY", [NIFTY, FUT])).toMatchObject({ kind: "found", instruments: [NIFTY] });
    expect(match("NFO:NIFTY", [FUT])).toMatchObject({ kind: "unknown" });
  });
});

describe("resolveSymbols", () => {
  const search = (t: SymbolToken): Promise<Instrument[]> =>
    t.symbol === "DOWN" ? Promise.reject(new Error("503")) : Promise.resolve([NSE, BSE, NIFTY, INFY, ...(t.exchange === "BSE" ? [] : [BANK])].filter((i) => i.tradingsymbol.startsWith(t.symbol) || i.symbol.startsWith(t.symbol)));

  it("answers for every token, in order, whatever happened to it", async () => {
    const tokens = parseSymbolList(`NSE:RELIANCE,DOWN,NOSUCH,RELIANCE,NSE:,${"X".repeat(41)}`);
    const steps: number[] = [];
    const out = await resolveSymbols(tokens, search, { concurrency: 2, onProgress: (n) => steps.push(n) });
    expect(out.map((r) => r.kind)).toEqual(["found", "failed", "unknown", "ambiguous", "unknown", "unknown"]);
    expect(out.map((r) => r.token)).toEqual(tokens);
    expect(steps).toEqual([1, 2, 3, 4, 5, 6]);
  });

  const resolve = (tokens: SymbolToken[]) => resolveSymbols(tokens, search);
  const typed = (text: string): SymbolToken => ({ ...parseToken(text), whole: true });

  it("takes NIFTY BANK for the bank index, typed, pasted alone or in a list", async () => {
    expect(await resolve([typed("nifty bank")])).toMatchObject([{ kind: "found", instruments: [BANK] }]);
    expect(await resolve(parseSymbolList("NIFTY BANK"))).toMatchObject([{ kind: "found", instruments: [BANK] }]);
    expect(await resolve(parseSymbolList("INFY\nNIFTY BANK\nBSE:RELIANCE"))).toMatchObject([
      { kind: "found", instruments: [INFY] },
      { kind: "found", instruments: [BANK] },
      { kind: "found", instruments: [BSE] },
    ]);
  });

  it("splits a line on spaces when the whole is no name and every word is one", async () => {
    expect(await resolve(parseSymbolList("NSE:RELIANCE INFY"))).toMatchObject([{ kind: "found", instruments: [NSE, INFY] }]);
  });

  it("takes no word of a name that isn't one unless all of them are found", async () => {
    // The index NIFTY is a name by itself: taking it would download the wrong thing.
    expect(await resolve(parseSymbolList("NIFTY BANKS"))).toMatchObject([
      { kind: "partial", token: { text: "NIFTY BANKS" }, words: [{ kind: "found", instruments: [NIFTY] }, { kind: "unknown" }] },
    ]);
    expect(await resolve(parseSymbolList("INFY RELIANCE"))).toMatchObject([{ kind: "partial", words: [{ kind: "found" }, { kind: "ambiguous" }] }]);
    expect(await resolve(parseSymbolList("INFY DOWN"))).toMatchObject([{ kind: "failed", token: { text: "INFY DOWN" } }]);
    expect(await resolve(parseSymbolList("NO SUCH"))).toMatchObject([{ kind: "unknown", token: { text: "NO SUCH" } }]);
  });

  it("never splits a typed or a quoted name", async () => {
    expect(await resolve([typed("NSE:RELIANCE INFY")])).toMatchObject([{ kind: "unknown" }]);
    expect(await resolve(parseSymbolList('"NSE:RELIANCE INFY"'))).toMatchObject([{ kind: "unknown" }]);
  });

  it("doesn't split a name whose own lookup failed", async () => {
    const out = await resolveSymbols(parseSymbolList("NIFTY BANK"), (t) => (t.text === "NIFTY BANK" ? Promise.reject(new Error("503")) : search(t)));
    expect(out).toMatchObject([{ kind: "failed", token: { text: "NIFTY BANK" } }]);
  });

  it("never has more lookups open than allowed, and stops when aborted", async () => {
    let open = 0;
    let most = 0;
    let asked = 0;
    const abort = new AbortController();
    const slow = async () => {
      most = Math.max(most, ++open);
      if (++asked === 8) abort.abort();
      await new Promise((r) => setTimeout(r, 1));
      open--;
      return [];
    };
    const tokens = parseSymbolList(Array.from({ length: 100 }, (_, i) => `S${i}`).join());
    await resolveSymbols(tokens, slow, { concurrency: 4, signal: abort.signal });
    expect(most).toBe(4);
    expect(asked).toBe(8);
  });
});
