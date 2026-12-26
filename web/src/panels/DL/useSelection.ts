import { useEffect, useRef, useState } from "react";
import { searchToken } from "../../lib/api/downloads";
import type { Instrument } from "../../lib/api/types";
import { MAX_INSTRUMENTS, tooManyInstruments } from "../../lib/downloads";
import { countSymbols, parseSymbolList, parseToken, resolveSymbols, type Resolution, type SymbolProblem, type SymbolToken } from "../../lib/symbolList";

/** The builder's instruments, and the symbols still waiting for the user to settle them. */
export function useSelection() {
  const [selected, setSelected] = useState<readonly Instrument[]>([]);
  const [problems, setProblems] = useState<readonly SymbolProblem[]>([]);
  const [progress, setProgress] = useState<{ done: number; total: number }>();
  const [note, setNote] = useState("");
  const [refusal, setRefusal] = useState("");
  const lookup = useRef<AbortController | null>(null);
  const current = useRef(selected);
  current.current = selected;
  useEffect(() => () => lookup.current?.abort(), []);

  /** Adds what isn't there yet, and says what was. */
  const add = (instruments: readonly Instrument[]) => {
    setRefusal("");
    const byId = new Map(current.current.map((i) => [i.id, i]));
    const before = byId.size;
    for (const i of instruments) if (!byId.has(i.id)) byId.set(i.id, i);
    const added = byId.size - before;
    current.current = [...byId.values()];
    setSelected(current.current);
    const repeats = instruments.length - added;
    setNote(`Added ${added}${repeats > 0 ? `, ${repeats} already in the list` : ""}`);
  };

  const resolve = async (tokens: readonly SymbolToken[]) => {
    const abort = new AbortController();
    lookup.current = abort;
    setNote("");
    setProgress({ done: 0, total: tokens.length });
    const results = await resolveSymbols(tokens, searchToken, {
      signal: abort.signal,
      onProgress: (done, total) => {
        if (!abort.signal.aborted) setProgress({ done, total });
      },
    });
    if (abort.signal.aborted) return;
    lookup.current = null;
    setProgress(undefined);
    settle(tokens, results);
  };

  /** Takes what was found; the rest replaces whatever was open about the same tokens. */
  const settle = (asked: readonly SymbolToken[], results: readonly Resolution[]) => {
    add(results.flatMap((r) => (r.kind === "found" ? r.instruments : [])));
    const open = results.filter((r): r is SymbolProblem => r.kind !== "found");
    const texts = new Set([...asked, ...open.map((p) => p.token)].map((t) => t.text));
    setProblems((cur) => [...cur.filter((p) => !texts.has(p.token.text)), ...open]);
  };

  /** False when the text wasn't taken: `refusal` says why, and the caller must keep the text. */
  const take = (tokens: readonly SymbolToken[]): boolean => {
    const count = countSymbols(tokens);
    if (lookup.current) setRefusal("Not added yet: another lookup is running. The text is kept, add it when that ends.");
    else if (tooManyInstruments(count)) setRefusal(`That is ${count} symbols, and one job takes ${MAX_INSTRUMENTS}. Nothing was added and the text is kept: split it.`);
    else {
      setRefusal("");
      void resolve(tokens);
      return true;
    }
    return false;
  };

  const without = (gone: readonly SymbolProblem[]) => setProblems((cur) => cur.filter((p) => !gone.includes(p)));
  return {
    selected,
    problems,
    progress,
    note,
    /** Why the last text wasn't taken. */
    refusal,
    clearRefusal: () => setRefusal(""),
    add,
    /** A pasted list. */
    addList: (text: string) => take(parseSymbolList(text)),
    /** A typed name: one symbol, spaces and all. */
    addName: (text: string) => take([{ ...parseToken(text), whole: true }]),
    remove: (id: number) => {
      setNote("");
      setSelected((cur) => cur.filter((i) => i.id !== id));
    },
    clear: () => {
      setNote("");
      setSelected([]);
    },
    choose: (picks: readonly { problem: SymbolProblem; instrument: Instrument }[]) => {
      add(picks.map((p) => p.instrument));
      without(picks.map((p) => p.problem));
    },
    dismiss: without,
    /** Takes the words of a name that isn't one, as the user was shown them; those without a match stay open. */
    takeWords: (p: Extract<SymbolProblem, { kind: "partial" }>) => settle([p.token], p.words),
    retry: (failed: readonly SymbolProblem[]) => {
      if (lookup.current) return;
      without(failed); // back if they fail again; until then the running lookup blocks a start
      void resolve(failed.map((p) => p.token));
    },
  };
}

export type Selection = ReturnType<typeof useSelection>;
