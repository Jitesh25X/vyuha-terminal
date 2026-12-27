import { useMutation, useQuery, useQueryClient } from "@tanstack/react-query";
import { useEffect, useRef } from "react";
import { DATASETS_LIMIT, endedKey, jobsPollMs } from "../downloads";
import { onlyIndices } from "../expiredOptions";
import { parseToken, searchable, type SymbolToken } from "../symbolList";
import { request } from "./client";
import { searchInstruments } from "./marketdata";
import type { DataInterval, DataJob, DataJobRequest, DataJobStarted, Dataset, ExpiredOptionsDataset, ExpiredOptionsJobRequest, Instrument } from "./types";

const JOBS = ["data", "jobs"] as const;
const DATASETS = ["data", "datasets"] as const;
export const JOBS_LIMIT = 50;

export function useDownloadJobs() {
  return useQuery({
    queryKey: JOBS,
    queryFn: () => request<DataJob[]>(`/data/jobs?limit=${JOBS_LIMIT}`, { auth: true }),
    refetchInterval: (q) => jobsPollMs(q.state.data, Date.now()),
  });
}

export function useDatasets(interval: DataInterval | undefined, instrumentId: number | undefined) {
  return useQuery({
    queryKey: [...DATASETS, interval, instrumentId],
    queryFn: () => {
      const p = new URLSearchParams({ limit: String(DATASETS_LIMIT) });
      if (interval) p.set("interval", interval);
      if (instrumentId !== undefined) p.set("instrument_id", String(instrumentId));
      return request<Dataset[]>(`/data/datasets?${p}`, { auth: true });
    },
  });
}

export function useExpiredDatasets() {
  return useQuery({
    queryKey: [...DATASETS, "expired-options"],
    queryFn: () => request<ExpiredOptionsDataset[]>(`/data/datasets/expired-options?limit=${DATASETS_LIMIT}`, { auth: true }),
  });
}

/** Re-reads the catalogue whenever a job in the list ends. */
export function useRefreshDatasets(jobs: DataJob[] | undefined) {
  const qc = useQueryClient();
  const key = jobs && endedKey(jobs);
  const seen = useRef(key);
  useEffect(() => {
    if (seen.current !== undefined && seen.current !== key) void qc.invalidateQueries({ queryKey: DATASETS });
    seen.current = key;
  }, [key, qc]);
}

function useStart<Body>(path: string) {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: (body: Body) => request<DataJobStarted>(path, { body, auth: true }),
    // After a refusal too: it may have left a failed job, or been about an account that changed.
    onSettled: () => {
      void qc.invalidateQueries({ queryKey: JOBS });
      void qc.invalidateQueries({ queryKey: ["brokers", "accounts"] });
    },
  });
}

export const useStartDownload = () => useStart<DataJobRequest>("/data/jobs");
export const useStartExpiredOptions = () => useStart<ExpiredOptionsJobRequest>("/data/jobs/expired-options");

export function useCancelDownload() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: (id: string) => request<DataJob>(`/data/jobs/${encodeURIComponent(id)}/cancel`, { method: "POST", auth: true }),
    onSuccess: async (job) => {
      await qc.cancelQueries({ queryKey: JOBS }); // a poll already on its way would bring the old status back
      qc.setQueryData<DataJob[]>(JOBS, (jobs) => jobs?.map((j) => (j.id === job.id ? job : j)));
    },
    onSettled: () => void qc.invalidateQueries({ queryKey: JOBS }),
  });
}

/** One symbol's candidates for lib/symbolList: exact names come first in the gateway's order. */
export function searchToken(t: SymbolToken): Promise<Instrument[]> {
  return searchInstruments(t.symbol, t.exchange, 50);
}

/** The same, among indices only. */
export async function searchIndices(t: SymbolToken): Promise<Instrument[]> {
  return onlyIndices(t, await searchInstruments(t.symbol, "IDX", 50));
}

/** Search-as-you-type; "NSE:REL" searches one exchange. */
export function useInstrumentSearch(text: string, indicesOnly = false) {
  const token = parseToken(text);
  return useQuery({
    queryKey: ["instrument-search", indicesOnly, token.text],
    queryFn: () => (indicesOnly ? searchIndices(token) : searchInstruments(token.symbol, token.exchange)),
    enabled: searchable(token),
    staleTime: 60_000,
  });
}
