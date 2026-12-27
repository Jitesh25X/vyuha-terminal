#!/usr/bin/env bash
# Playwright e2e (Chromium) against a throwaway gateway, quant service + Postgres database.
# Never touches the dev database or .env: a fresh database, an ephemeral JWT key, master key and data lake in a
# temp dir, and services on their own ports. No broker is involved (invariant 3): downloads go to
# gateway/cmd/fakeupstox with a made-up token. Needs uv (make bootstrap C=py) as well as the web and Go toolchains.
#   scripts/e2e.sh [playwright args…]      (via `make e2e`; needs `make up`)
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
compose=(docker compose -f "$root/deploy/docker-compose.dev.yml")
pg_base="${VYUHA_E2E_POSTGRES:-postgres://vyuha:vyuha@localhost:5432}"
gw_addr="127.0.0.1:${VYUHA_E2E_GATEWAY_PORT:-18080}"
web_port="${VYUHA_WEB_PORT:-5174}"
feed_addr="127.0.0.1:${VYUHA_E2E_FAKEFEED_PORT:-18091}"
upstox_addr="127.0.0.1:${VYUHA_E2E_FAKEUPSTOX_PORT:-18092}"
quant_addr="127.0.0.1:${VYUHA_E2E_QUANT_PORT:-18093}"

if ! "${compose[@]}" ps --status running -q postgres 2>/dev/null | grep -q .; then
  echo "✖ e2e: postgres is not running (make up)" >&2
  exit 1
fi
# A port someone else holds would have the tests talk to their service, not ours.
for addr in "$gw_addr" "$feed_addr" "$upstox_addr" "$quant_addr"; do
  if (exec 3<>"/dev/tcp/${addr%:*}/${addr##*:}") 2>/dev/null; then
    echo "✖ e2e: $addr is in use (another e2e run? VYUHA_E2E_*_PORT picks other ports)" >&2
    exit 1
  fi
done
command -v uv >/dev/null || { echo "✖ e2e: uv not found (make bootstrap C=py)" >&2; exit 1; }

db="vyuha_e2e_$$"
tmp="$(mktemp -d)"
gw_pid=""
quant_pid=""
feed_pid=""
upstox_pid=""
psql_admin() { "${compose[@]}" exec -T postgres psql -U vyuha -d postgres -qc "$1" >/dev/null; }
cleanup() {
  # In this order: quant stops its running download, if any, before the fake broker and the database go.
  for pid in "$gw_pid" "$quant_pid" "$upstox_pid" "$feed_pid"; do
    if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; fi
  done
  psql_admin "DROP DATABASE IF EXISTS \"$db\" WITH (FORCE)" || true
  rm -rf "$tmp"
}
trap cleanup EXIT

psql_admin "CREATE DATABASE \"$db\""
export VYUHA_ENV=dev POSTGRES_URL="$pg_base/$db?sslmode=disable"

# Generated protobuf code is gitignored: (re)generate when missing or older than a .proto file.
stale() { [ ! -f "$1" ] || [ -n "$(find "$root/proto" -name '*.proto' -newer "$1")" ]; }
if stale "$root/gateway/gen/.stamp" || stale "$root/web/src/gen/.stamp"; then
  make -C "$root" --no-print-directory proto >/dev/null
fi
cd "$root/gateway"
go build -o "$tmp/gateway" ./cmd/gateway
go build -o "$tmp/vyuhactl" ./cmd/vyuhactl
go build -o "$tmp/fakefeed" ./cmd/fakefeed # perf test data source (speaks the /ws protocol)
go build -o "$tmp/fakeupstox" ./cmd/fakeupstox # Upstox's historical candles and expired options, for the downloads
go build -o "$tmp/e2etoken" ./cmd/e2etoken # seals a made-up access token; refuses any other database
"$tmp/fakefeed" -addr "$feed_addr" -hz 4 >"$tmp/fakefeed.log" 2>&1 &
feed_pid=$!
"$tmp/vyuhactl" migrate up >/dev/null
"$tmp/vyuhactl" secrets init -env-file "$tmp/env" -env-example "$root/env.example" -jwt-key "$tmp/jwt.pem" >/dev/null

user="e2e_trader"
password="$(openssl rand -hex 16)"
printf '%s\n' "$password" | "$tmp/vyuhactl" user create -username "$user" -display-name "E2E Trader" -role trader >/dev/null
# Market panels (keyboard) and the perf test each enroll their own user (TOTP codes are single-use).
for u in e2e_md e2e_perf e2e_oc e2e_mov e2e_outage; do
  printf '%s\n' "$password" | "$tmp/vyuhactl" user create -username "$u" -display-name "E2E ${u#e2e_}" -role trader >/dev/null
done
# A Kite account mapped to e2e_md with trading rights but no data entitlement: the status bar offers
# its daily login (the test intercepts the broker URL; nothing reaches Kite), panels stay unentitled.
printf 'e2e-kite-key\ne2e-kite-secret\n' | VYUHA_MASTER_KEY="$(sed -n 's/^VYUHA_MASTER_KEY=//p' "$tmp/env")" \
  "$tmp/vyuhactl" account create -broker zerodha -client-code E2E001 -holder "E2E Desk" -static-ip 127.0.0.1 >/dev/null
"$tmp/vyuhactl" account map -account zerodha:E2E001 -user e2e_md -trade >/dev/null
# A few instruments for the market panels to resolve.
"${compose[@]}" exec -T postgres psql -U vyuha -d "$db" -qc "INSERT INTO instrument (id, exchange, segment, symbol, tradingsymbol, name, tick_size, lot_size, valid_from, kite_token, upstox_key) VALUES
  (1001, 'NSE', 'EQ', 'RELIANCE', 'RELIANCE', 'Reliance Industries', 0.10, 1, '2026-01-01', 738561, 'NSE_EQ|INE002A01018'),
  (1002, 'NSE', 'EQ', 'INFY', 'INFY', 'Infosys', 0.10, 1, '2026-01-01', 408065, 'NSE_EQ|INE009A01021')" >/dev/null
# OC/OI: a NIFTY index with one expiry a week out (3 strikes × CE/PE) and its same-expiry future.
"${compose[@]}" exec -T postgres psql -U vyuha -d "$db" -qc "
  INSERT INTO instrument (id, exchange, segment, symbol, tradingsymbol, name, tick_size, lot_size, valid_from, kite_token, upstox_key) VALUES
    (1100, 'NSE', 'IDX', 'NIFTY', 'NIFTY 50', 'Nifty 50', 0.05, 1, '2026-01-01', 256265, 'NSE_INDEX|Nifty 50');
  INSERT INTO instrument (id, exchange, segment, symbol, tradingsymbol, underlying_id, expiry, strike, option_type, tick_size, lot_size, valid_from, kite_token)
  SELECT 1200 + n, 'NFO', 'OPT', 'NIFTY', 'NIFTYE2E' || k || ot, 1100, CURRENT_DATE + 7, k, ot::option_type, 0.05, 75, '2026-01-01', 900000 + n
  FROM (VALUES (1, 24200, 'CE'), (2, 24200, 'PE'), (3, 24300, 'CE'), (4, 24300, 'PE'), (5, 24400, 'CE'), (6, 24400, 'PE')) AS v(n, k, ot);
  INSERT INTO instrument (id, exchange, segment, symbol, tradingsymbol, underlying_id, expiry, tick_size, lot_size, valid_from, kite_token) VALUES
    (1210, 'NFO', 'FUT', 'NIFTY', 'NIFTYE2EFUT', 1100, CURRENT_DATE + 7, 0.10, 75, '2026-01-01', 900010)" >/dev/null
# Downloads: e2e_dl, an analyst (the least role that may), can view (not trade) a data-entitled Upstox account whose
# daily login is done. e2e_dlui and e2e_dlx, traders, are mapped the same way for the DL panel's own tests (bars and
# expired options). Nobody else is mapped to it, so the other tests stay unentitled.
printf '%s\n' "$password" | "$tmp/vyuhactl" user create -username e2e_dl -display-name "E2E dl" -role analyst >/dev/null
for u in e2e_dlui e2e_dlx; do
  printf '%s\n' "$password" | "$tmp/vyuhactl" user create -username "$u" -display-name "E2E ${u#e2e_}" -role trader >/dev/null
done
printf 'e2e-upstox-key\ne2e-upstox-secret\n' | VYUHA_MASTER_KEY="$(sed -n 's/^VYUHA_MASTER_KEY=//p' "$tmp/env")" \
  "$tmp/vyuhactl" account create -broker upstox -client-code E2EUP1 -holder "E2E Desk" -static-ip 127.0.0.1 -data-entitled >/dev/null
"$tmp/vyuhactl" account map -account upstox:E2EUP1 -user e2e_dl >/dev/null
"$tmp/vyuhactl" account map -account upstox:E2EUP1 -user e2e_dlui >/dev/null
"$tmp/vyuhactl" account map -account upstox:E2EUP1 -user e2e_dlx >/dev/null
dummy_token="$(VYUHA_MASTER_KEY="$(sed -n 's/^VYUHA_MASTER_KEY=//p' "$tmp/env")" "$tmp/e2etoken" -client-code E2EUP1)"
# One old holiday, as in quant/tests: the calendar reaches back far enough, and every weekday is a session, which is
# what the fake serves. The real calendar would call the fake's bars on a holiday bad data.
"${compose[@]}" exec -T postgres psql -U vyuha -d "$db" -qc "INSERT INTO exchange_holiday (exchange, day) VALUES ('NSE', '2015-01-26')" >/dev/null

"$tmp/fakeupstox" -addr "$upstox_addr" <<<"$dummy_token" >"$tmp/fakeupstox.log" 2>&1 &
upstox_pid=$!
# The venv's own python, not `uv run`: $! must be the service, so cleanup stops it and nothing is left behind.
quant_py="$(cd "$root/quant" && uv run --frozen python -c 'import sys; print(sys.executable)')"
QUANT_HTTP_ADDR="$quant_addr" DATA_LAKE_DIR="$tmp/lake" UPSTOX_API_BASE="http://$upstox_addr" DOWNLOAD_PACE_S=0.01 \
  "$quant_py" -m vyuha_quant.cli serve >"$tmp/quant.log" 2>&1 &
quant_pid=$!

# LOG_LEVEL=debug: the downloads test looks for its token in everything the gateway can log.
VYUHA_MASTER_KEY="$(sed -n 's/^VYUHA_MASTER_KEY=//p' "$tmp/env")" \
  JWT_SIGNING_KEY_PATH="$tmp/jwt.pem" GATEWAY_HTTP_ADDR="$gw_addr" QUANT_URL="http://$quant_addr" LOG_LEVEL=debug OTEL_EXPORTER_OTLP_ENDPOINT= \
  "$tmp/gateway" >"$tmp/gateway.log" 2>&1 &
gw_pid=$!
wait_healthy() { # $1 name (its log is $tmp/$1.log), $2 pid, $3 URL
  for _ in $(seq 100); do
    kill -0 "$2" 2>/dev/null || break
    curl -fs "$3" >/dev/null && return
    sleep 0.2
  done
  echo "✖ e2e: $1 did not become healthy" >&2
  cat "$tmp/$1.log" >&2
  exit 1
}
wait_healthy fakeupstox "$upstox_pid" "http://$upstox_addr/stats"
wait_healthy quant "$quant_pid" "http://$quant_addr/health"
wait_healthy gateway "$gw_pid" "http://$gw_addr/api/v1/health"

cd "$root/web"
status=0
VYUHA_GATEWAY_URL="http://$gw_addr" VYUHA_WEB_PORT="$web_port" VYUHA_E2E_USER="$user" VYUHA_E2E_PASSWORD="$password" \
  VYUHA_E2E_MD_USER=e2e_md VYUHA_E2E_PERF_USER=e2e_perf VYUHA_E2E_OC_USER=e2e_oc VYUHA_E2E_MOV_USER=e2e_mov VYUHA_E2E_OUTAGE_USER=e2e_outage VYUHA_E2E_FAKEFEED="$feed_addr" \
  VYUHA_E2E_DL_USER=e2e_dl VYUHA_E2E_DLUI_USER=e2e_dlui VYUHA_E2E_DLX_USER=e2e_dlx VYUHA_E2E_DL_TOKEN="$dummy_token" VYUHA_E2E_FAKEUPSTOX="$upstox_addr" \
  VYUHA_E2E_GATEWAY_LOG="$tmp/gateway.log" VYUHA_E2E_QUANT_LOG="$tmp/quant.log" \
  pnpm exec playwright test "$@" || status=$?
# The made-up broker token may be stored sealed only: no row holds it as text, or as bytes (bytea dumps as hex), and no
# log shows it. The patterns go through a file, not argv. The account's row shows that the dump is the right one.
# A check that can't be made fails the run, after the logs below: only grep's 1 means that nothing was found.
printf '%s\n%s\n' "$dummy_token" "$(printf %s "$dummy_token" | od -An -v -tx1 | tr -d ' \n')" >"$tmp/token" || status=1
if ! "${compose[@]}" exec -T postgres pg_dump -U vyuha -d "$db" >"$tmp/dump.sql"; then
  echo "✖ e2e: the database could not be dumped, so it was not searched for the broker token" >&2
  status=1
elif ! grep -q E2EUP1 "$tmp/dump.sql"; then
  echo "✖ e2e: the database dump is not the one the tests used" >&2
  status=1
fi
searched=0
leaks="$(grep -lFf "$tmp/token" "$tmp/dump.sql" "$tmp"/*.log)" || searched=$?
if [ -n "$leaks" ]; then
  echo "✖ e2e: the broker token is readable in:" >&2
  while IFS= read -r file; do # line numbers only, never the text
    echo "  ${file##*/}, lines: $(grep -anFf "$tmp/token" "$file" | cut -d: -f1 | tr '\n' ' ')" >&2
  done <<<"$leaks"
  status=1
elif [ $searched -ne 1 ]; then
  echo "✖ e2e: the search for the broker token failed (grep: $searched)" >&2
  status=1
fi
if [ $status -ne 0 ]; then
  show() { if [ -n "$leaks" ]; then grep -avFf "$tmp/token" "$1" || true; else cat "$1"; fi; } # without the leaking lines
  echo "── gateway log (without its request lines) ──" >&2
  show "$tmp/gateway.log" | grep -v '"msg":"http request"' >&2 || true
  echo "── quant log ──" >&2
  show "$tmp/quant.log" >&2
fi
exit $status
