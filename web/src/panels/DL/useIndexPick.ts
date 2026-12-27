import { useEffect, useRef, useState } from "react";
import { searchIndices } from "../../lib/api/downloads";
import type { Instrument } from "../../lib/api/types";
import { indexNote } from "../../lib/expiredOptions";
import { parseToken, resolveSymbols } from "../../lib/symbolList";

/** The one index of a job. Typed text stays in the box until it is one: picked from the matches, or an exact name. */
export function useIndexPick() {
  const [index, setIndex] = useState<Instrument>();
  const [text, setText] = useState("");
  const [note, setNote] = useState("");
  const [looking, setLooking] = useState(false);
  const lookup = useRef<AbortController | null>(null);
  const stop = () => {
    lookup.current?.abort();
    setLooking(false);
    setNote("");
  };
  useEffect(() => () => lookup.current?.abort(), []);

  const pick = (i: Instrument) => {
    stop();
    setIndex(i);
    setText("");
  };
  return {
    index,
    text,
    note,
    looking,
    pick,
    /** An answer about text that has changed since is dropped. */
    type: (value: string) => {
      stop();
      setText(value);
    },
    /** Enter before the matches show, or with none. */
    lookUp: async (name: string) => {
      stop();
      const abort = new AbortController();
      lookup.current = abort;
      setLooking(true);
      const [result] = await resolveSymbols([{ ...parseToken(name), whole: true }], searchIndices, { signal: abort.signal });
      if (abort.signal.aborted || !result) return;
      if (result.kind === "found") return pick(result.instruments[0]!);
      setLooking(false);
      setNote(indexNote(result));
    },
  };
}
