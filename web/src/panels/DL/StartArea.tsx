import type { useStartDownload } from "../../lib/api/downloads";
import { ApiError } from "../../lib/api/client";
import { LoginButton, type AccountChoice } from "./AccountField";
import { BUTTON } from "./ui";

interface Props {
  start: Pick<ReturnType<typeof useStartDownload>, "isPending" | "error" | "data"> & { variables: { account_id: string } | undefined };
  accounts: AccountChoice["accounts"];
  /** What stops a start now; empty until one was tried. */
  blocked: readonly string[];
  /** Text for the refusal, and for the accepted job. */
  refused: string;
  started: string;
}

/** The end of a builder: the start button, and what became of it. */
export function StartArea({ start, accounts, blocked, refused, started }: Props) {
  const account = accounts.q.data?.find((a) => a.id === start.variables?.account_id);
  const needsLogin = start.error instanceof ApiError && start.error.code === "BROKER_LOGIN_REQUIRED";
  return (
    <>
      <button type="submit" className={`${BUTTON} border-amber text-amber`} aria-disabled={start.isPending}>
        {start.isPending ? "Starting…" : "Start download"}
      </button>
      {blocked.length > 0 && (
        <ul role="alert" className="text-warn">
          {blocked.map((b) => (
            <li key={b}>{b}</li>
          ))}
        </ul>
      )}
      {start.error && (
        <div role="alert" className="text-down break-words">
          {refused} {needsLogin && account?.can_login && <LoginButton account={account} />}
        </div>
      )}
      {start.data && (
        <p role="status" aria-label="Started" className="text-up">
          {started}
        </p>
      )}
    </>
  );
}
