import { useState } from "react";
import { BROKER_NAME, startBrokerLogin, useBrokerAccounts } from "../../lib/api/brokers";
import type { BrokerAccount } from "../../lib/api/types";
import { accountUse, nextAccount, NOT_ENTITLED } from "../../lib/downloads";
import { pushToast } from "../../stores/toasts";
import { BUTTON, Field, INPUT, LoadError } from "./ui";

export const accountLabel = (a: BrokerAccount) => `${BROKER_NAME[a.broker]} ${a.client_code}`;

/** Starts the same daily login as the status bar's button. */
export function LoginButton({ account }: { account: BrokerAccount }) {
  return (
    <button
      type="button"
      className={`${BUTTON} border-warn text-warn`}
      onClick={() =>
        void startBrokerLogin(account.id).catch((e: unknown) =>
          pushToast("error", `${accountLabel(account)}: login could not start — ${e instanceof Error ? e.message : String(e)}`),
        )
      }
    >
      Log in {accountLabel(account)}
    </button>
  );
}

/** Accounts a download can run through now, and why the others can't be used. */
export function useAccounts() {
  const q = useBrokerAccounts();
  const now = Date.now();
  const all = (q.data ?? []).map((account) => ({ account, use: accountUse(account, now) }));
  return {
    q,
    usable: all.filter((a) => a.use.ok).map((a) => a.account),
    unusable: all.flatMap(({ account, use }) => (use.ok ? [] : [{ account, ...use }])),
  };
}

/** One builder's account. The first usable one is only a starting value: later the user chooses, never the panel. */
export function useAccountChoice() {
  const accounts = useAccounts();
  const [shown, setShown] = useState<string | null>(null);
  const next = accounts.q.data ? nextAccount(shown, accounts.usable.map((a) => a.id)) : shown;
  if (next !== shown) setShown(next);
  const account = accounts.usable.find((a) => a.id === next);
  const accountProblem = account ? undefined : accounts.usable.length > 0 ? "Choose an account" : "No account to download through";
  return { accounts, account, accountProblem, choose: setShown };
}

export type AccountChoice = ReturnType<typeof useAccountChoice>;

interface Props {
  accounts: ReturnType<typeof useAccounts>;
  /** "" when the user has to choose. */
  value: string;
  onChange: (id: string) => void;
}

export function AccountField({ accounts: { q, usable, unusable }, value, onChange }: Props) {
  if (q.isPending) return <p className="text-muted">loading accounts…</p>;
  if (!q.data) return <LoadError what="Accounts" error={q.error} onRetry={() => void q.refetch()} />;
  const reasons = (
    <ul aria-label="Accounts that can't be used" className="space-y-0.5">
      {unusable.map(({ account, reason, needsLogin }) => (
        <li key={account.id}>
          <span className="text-fg">{accountLabel(account)}</span>: {reason} {needsLogin && account.can_login && <LoginButton account={account} />}
        </li>
      ))}
    </ul>
  );
  if (usable.length === 0) {
    return (
      <div role="alert" className="text-warn">
        {unusable.length === 0 ? (
          NOT_ENTITLED
        ) : (
          <>
            No account can run a download now.
            {reasons}
          </>
        )}
      </div>
    );
  }
  return (
    <>
      <Field label="Account">
        <select className={INPUT} value={value} onChange={(e) => onChange(e.target.value)}>
          {value === "" && (
            <option value="" disabled>
              choose an account
            </option>
          )}
          {usable.map((a) => (
            <option key={a.id} value={a.id}>
              {accountLabel(a)} · {a.holder_name}
            </option>
          ))}
        </select>
      </Field>
      {value === "" && (
        <p role="status" aria-label="Account" className="text-warn">
          Choose an account: the one shown before stopped being usable.
        </p>
      )}
      {unusable.length > 0 && (
        <details className="text-muted">
          <summary>
            {unusable.length} other account{unusable.length === 1 ? "" : "s"} can&apos;t be used
          </summary>
          {reasons}
        </details>
      )}
    </>
  );
}
