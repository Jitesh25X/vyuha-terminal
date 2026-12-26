import type { Instrument } from "./api/types";

// Turning typed or pasted symbols into instruments (DL panel). Nothing is ever dropped: a symbol that has no single
// match comes back as a problem for the user to settle.

export type Exchange = Instrument["exchange"];

export interface SymbolToken {
  /** As shown to the user: "RELIANCE" or "NSE:NIFTY BANK". Unique in a parsed list. */
  text: string;
  symbol: string;
  exchange?: Exchange;
  /** Typed or quoted: one name, never to be split on its spaces. */
  whole?: true;
}

export type Resolution =
  | { kind: "found"; token: SymbolToken; instruments: Instrument[] }
  | { kind: "ambiguous"; token: SymbolToken; candidates: Instrument[] }
  | { kind: "unknown"; token: SymbolToken }
  /** The lookup itself failed: it may well exist. */
  | { kind: "failed"; token: SymbolToken }
  /** No such name, and only some of its words are names by themselves. It may be one misspelt name, so none is taken. */
  | { kind: "partial"; token: SymbolToken; words: Resolution[] };

export type SymbolProblem = Exclude<Resolution, { kind: "found" }>;

/** The search API's limit on `q`; no trading symbol is longer. */
const MAX_SYMBOL = 40;
const EXCHANGE_PREFIX = /^(NSE|BSE|NFO|BFO):(.*)$/;

export function parseToken(raw: string): SymbolToken {
  const text = raw.trim().toUpperCase().replace(/\s+/g, " ");
  const m = EXCHANGE_PREFIX.exec(text);
  return m ? { text, symbol: m[2]!.trim(), exchange: m[1] as Exchange } : { text, symbol: text };
}

/**
 * Splits a list on lines, tabs, commas and semicolons. Not on spaces: "NIFTY BANK" is one name, and resolveSymbols looks at
 * the words only when the whole finds nothing. "Double quotes" keep even that from happening. Repeats are merged.
 */
export function parseSymbolList(input: string): SymbolToken[] {
  const out = new Map<string, SymbolToken>();
  for (const [piece] of input.matchAll(/"[^"]*"|[^\r\n\t,;"]+/g)) {
    const token = parseToken(piece.replaceAll('"', ""));
    if (token.text) out.set(token.text, piece.startsWith('"') ? { ...token, whole: true } : token);
  }
  return [...out.values()];
}

/** What a piece may still be split into; empty for a single word and for a name that must stay whole. */
function wordsOf(t: SymbolToken): SymbolToken[] {
  const words = t.whole ? [] : [...new Set(t.text.split(" "))];
  return t.text.includes(" ") ? words.map(parseToken) : [];
}

/** How many symbols a list may come to: a piece too long to be one name counts by its words. */
export function countSymbols(tokens: readonly SymbolToken[]): number {
  return tokens.reduce((n, t) => n + (searchable(t) ? 1 : Math.max(1, wordsOf(t).length)), 0);
}

/** Whether text pasted into the one-line search box is a list. `empty`: nothing was typed there before it. */
export function isPastedList(text: string, empty: boolean): boolean {
  return /[\r\n\t,;]/.test(text.trim()) || (empty && /\s/.test(text.trim()));
}

/** False for what the search can't look up, such as "NSE:" or a sentence. */
export function searchable(t: SymbolToken): boolean {
  return t.symbol.length > 0 && t.symbol.length <= MAX_SYMBOL;
}

/**
 * Picks a token's instrument out of a prefix search. Only an exact name counts: the trading symbol, or failing that
 * the symbol of a share or index (NIFTY is "NIFTY 50"), never a longer name that merely starts the same.
 */
export function matchSymbol(token: SymbolToken, hits: readonly Instrument[]): Resolution {
  const listed = hits.filter((i) => token.exchange === undefined || i.exchange === token.exchange);
  let exact = listed.filter((i) => i.tradingsymbol.toUpperCase() === token.symbol);
  if (exact.length === 0) {
    exact = listed.filter((i) => (i.segment === "EQ" || i.segment === "IDX") && i.symbol.toUpperCase() === token.symbol);
  }
  const [first, ...others] = exact;
  if (!first) return { kind: "unknown", token };
  return others.length === 0 ? { kind: "found", token, instruments: [first] } : { kind: "ambiguous", token, candidates: exact };
}

/** Lets at most `n` calls run at once. */
function limiter(n: number) {
  let open = 0;
  const waiting: (() => void)[] = [];
  return async <T>(f: () => Promise<T>): Promise<T> => {
    if (open >= n) await new Promise<void>((go) => waiting.push(go));
    else open++;
    try {
      return await f();
    } finally {
      const next = waiting.shift(); // it takes over this place
      if (next) next();
      else open--;
    }
  };
}

/**
 * Looks every piece up, a few at a time; answers are in the order of `tokens`. A piece that is no name as a whole is
 * tried word by word, and taken only if every word is one name. Stops asking once aborted.
 */
export async function resolveSymbols(
  tokens: readonly SymbolToken[],
  search: (t: SymbolToken) => Promise<Instrument[]>,
  opts: { concurrency?: number; onProgress?: (done: number, total: number) => void; signal?: AbortSignal } = {},
): Promise<Resolution[]> {
  const limited = limiter(opts.concurrency ?? 6);
  let total = tokens.length;
  let done = 0;
  const lookUp = (token: SymbolToken) =>
    limited(async (): Promise<Resolution> => {
      let r: Resolution = { kind: "failed", token }; // stays so if the search throws: the user can retry it
      if (!searchable(token)) r = { kind: "unknown", token };
      else if (!opts.signal?.aborted) {
        try {
          r = matchSymbol(token, await search(token));
        } catch {
          // failed
        }
      }
      opts.onProgress?.(++done, total);
      return r;
    });
  const resolve = async (token: SymbolToken): Promise<Resolution> => {
    const whole = await lookUp(token);
    const parts = whole.kind === "unknown" ? wordsOf(token) : [];
    if (parts.length === 0) return whole;
    total += parts.length;
    const words = await Promise.all(parts.map(lookUp));
    if (words.some((w) => w.kind === "failed")) return { kind: "failed", token };
    const found = words.flatMap((w) => (w.kind === "found" ? w.instruments : []));
    if (found.length === words.length) return { kind: "found", token, instruments: found };
    return words.every((w) => w.kind === "unknown") ? whole : { kind: "partial", token, words };
  };
  return Promise.all(tokens.map(resolve));
}
