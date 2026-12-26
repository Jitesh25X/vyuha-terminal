package api

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/auth"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/config"
	vcrypto "github.com/Jitesh25X/vyuha-terminal/gateway/internal/crypto"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/downloads"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/quantc"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/store"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/testdb"
)

const dataToken = "upstox-SECRET-access-token.abc_123"

// dataFixture is the /data routes on a throwaway database, with a fake quant server that keeps job rows as the real
// one does (the internal contract in quant/src/vyuha_quant/api).
type dataFixture struct {
	t    *testing.T
	pool *pgxpool.Pool
	env  *vcrypto.Envelope
	priv ed25519.PrivateKey
	h    http.Handler
	logs *lockedBuffer
	now  atomic.Pointer[time.Time]

	prepares, starts atomic.Int32
	mu               sync.Mutex
	prepareBody      string
	startBody        string
	onPrepare        http.HandlerFunc                                           // instead of recording a job
	afterPrepare     func(job string)                                           // once the row exists, before the answer
	onStart          func(w http.ResponseWriter, r *http.Request, jobID string) // instead of 202
}

type lockedBuffer struct {
	mu sync.Mutex
	b  bytes.Buffer
}

func (l *lockedBuffer) Write(p []byte) (int, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.b.Write(p)
}

func (l *lockedBuffer) String() string {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.b.String()
}

func newDataFixture(t *testing.T) *dataFixture {
	t.Helper()
	_, pool := testdb.New(t)
	key := make([]byte, 32)
	_, _ = rand.Read(key)
	env, err := vcrypto.NewEnvelope(base64.StdEncoding.EncodeToString(key))
	if err != nil {
		t.Fatal(err)
	}
	_, priv, _ := ed25519.GenerateKey(rand.Reader)
	f := &dataFixture{t: t, pool: pool, env: env, priv: priv, logs: &lockedBuffer{}}
	now := time.Now().UTC()
	f.now.Store(&now)
	srv := httptest.NewServer(http.HandlerFunc(f.quant))
	t.Cleanup(srv.Close)
	f.serve(srv.URL)
	return f
}

func (f *dataFixture) serve(quantURL string) {
	f.t.Helper()
	clock := func() time.Time { return *f.now.Load() }
	svc, err := auth.NewService(f.pool, f.env, auth.NewSigner(f.priv), auth.DefaultConfig(), time.Now)
	if err != nil {
		f.t.Fatal(err)
	}
	logger := slog.New(slog.NewJSONHandler(f.logs, &slog.HandlerOptions{Level: slog.LevelDebug}))
	f.h = NewHandler(NewServer("0.0.1", config.EnvDev, store.New(f.pool), svc, logger).
		WithDownloads(downloads.NewService(f.pool, f.env, quantc.New(quantURL), logger, clock)), logger)
}

func (f *dataFixture) quant(w http.ResponseWriter, r *http.Request) {
	raw, _ := io.ReadAll(r.Body)
	if r.Header.Get("X-Vyuha-Internal") != "1" {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	if r.URL.Path == "/internal/download/jobs" {
		f.prepares.Add(1)
		f.mu.Lock()
		f.prepareBody = string(raw)
		f.mu.Unlock()
		if f.onPrepare != nil {
			f.onPrepare(w, r)
			return
		}
		var b struct {
			AccountID   string  `json:"account_id"`
			Username    string  `json:"username"`
			Instruments []int64 `json:"instrument_ids"`
			Interval    string  `json:"interval"`
			From        string  `json:"from"`
			To          *string `json:"to"`
		}
		_ = json.Unmarshal(raw, &b)
		to := "2026-12-24"
		if b.To != nil {
			to = *b.To
		}
		spec, _ := json.Marshal(map[string]any{"interval": b.Interval, "from": b.From, "to": to, "instruments": b.Instruments, "include_expired": false})
		var id string
		if err := f.pool.QueryRow(context.Background(), `INSERT INTO download_job (requested_by, account_id, spec, status, progress)
			SELECT id, $2, $3, 'queued', '{"done": 1, "total": 4, "last_cursor": null, "new_bars": 0}' FROM app_user WHERE username = $1 RETURNING id::text`,
			b.Username, b.AccountID, spec).Scan(&id); err != nil {
			f.t.Errorf("fake quant: %v", err)
		}
		if f.afterPrepare != nil {
			f.afterPrepare(id)
		}
		_, _ = fmt.Fprintf(w, `{"job_id":%q,"chunks":3,"total":4,"done":1,"estimated_minutes":0.1,"from":%q,"to":%q}`, id, b.From, to)
		return
	}
	id := strings.TrimSuffix(strings.TrimPrefix(r.URL.Path, "/internal/download/jobs/"), "/start")
	f.starts.Add(1)
	f.mu.Lock()
	f.startBody = string(raw)
	onStart := f.onStart
	f.mu.Unlock()
	// The rule: by the time quant sees the token, its audit row is committed (this is another connection).
	if n := f.count(`SELECT count(*) FROM audit_event WHERE action = 'broker.token.opened'`); n == 0 {
		f.t.Error("quant has the token before its audit row is committed")
	}
	if onStart != nil {
		onStart(w, r, id)
		return
	}
	w.WriteHeader(http.StatusAccepted)
	_, _ = fmt.Fprintf(w, `{"job_id":%q}`, id)
}

func (f *dataFixture) exec(sql string, args ...any) {
	f.t.Helper()
	if _, err := f.pool.Exec(context.Background(), sql, args...); err != nil {
		f.t.Errorf("%s: %v", sql, err)
	}
}

func (f *dataFixture) count(sql string, args ...any) (n int) {
	f.t.Helper()
	if err := f.pool.QueryRow(context.Background(), sql, args...).Scan(&n); err != nil {
		f.t.Errorf("%s: %v", sql, err)
	}
	return n
}

func (f *dataFixture) str(sql string, args ...any) (s string) {
	f.t.Helper()
	if err := f.pool.QueryRow(context.Background(), sql, args...).Scan(&s); err != nil {
		f.t.Errorf("%s: %v", sql, err)
	}
	return s
}

func (f *dataFixture) user(name, role string) string {
	f.t.Helper()
	return f.str(`INSERT INTO app_user (username, display_name, role, password_hash) VALUES ($1, $1, $2, 'x') RETURNING id::text`, name, role)
}

// account makes an account with a live token.
func (f *dataFixture) account(broker, client string, entitled bool) string {
	f.t.Helper()
	id := f.str(`INSERT INTO broker_account (broker, client_code, holder_name, api_key_enc, api_secret_enc, static_ip, data_entitled, status)
		VALUES ($1, $2, 'Desk', '\x00', '\x00', '127.0.0.1', $3, 'connected') RETURNING id::text`, broker, client, entitled)
	sealed, err := f.env.Seal([]byte(dataToken), []byte("broker_account.access_token_enc:"+id))
	if err != nil {
		f.t.Fatal(err)
	}
	f.exec(`UPDATE broker_account SET access_token_enc = $1, token_expires_at = $2 WHERE id = $3`, sealed, f.now.Load().Add(time.Hour), id)
	return id
}

func (f *dataFixture) mapUser(account, user string, view bool) {
	f.exec(`INSERT INTO account_user_map (account_id, user_id, can_view) VALUES ($1, $2, $3)`, account, user, view)
}

func (f *dataFixture) job(account, user, status string, age time.Duration) string {
	f.t.Helper()
	return f.str(`INSERT INTO download_job (requested_by, account_id, spec, status, progress, created_at)
		VALUES ($1, $2, '{"interval": "day", "from": "2026-01-01", "to": "2026-02-01", "instruments": [1, 2, 3], "include_expired": false}',
		        $3, '{"done": 2, "total": 5, "new_bars": 40}', now() - $4::interval) RETURNING id::text`, user, account, status, age.String())
}

func (f *dataFixture) bearer(user, role string) string {
	f.t.Helper()
	pub, _ := f.priv.Public().(ed25519.PublicKey)
	sum := sha256.Sum256(pub)
	now := time.Now()
	tok := jwt.NewWithClaims(jwt.SigningMethodEdDSA, auth.Claims{Role: role, RegisteredClaims: jwt.RegisteredClaims{
		Issuer: "vyuha", Subject: user, Audience: jwt.ClaimStrings{"vyuha-api"}, IssuedAt: jwt.NewNumericDate(now), ExpiresAt: jwt.NewNumericDate(now.Add(time.Hour)),
	}})
	tok.Header["kid"] = hex.EncodeToString(sum[:8])
	s, err := tok.SignedString(f.priv)
	if err != nil {
		f.t.Fatal(err)
	}
	return s
}

// call returns the status and body. The JWT's role is always analyst: only the database's counts.
func (f *dataFixture) call(user, method, path string, body any) (int, []byte) {
	f.t.Helper()
	var rd io.Reader
	switch b := body.(type) {
	case nil:
	case string:
		rd = strings.NewReader(b)
	default:
		raw, _ := json.Marshal(b)
		rd = bytes.NewReader(raw)
	}
	r := httptest.NewRequest(method, "/api/v1"+path, rd)
	r.Header.Set("Content-Type", "application/json")
	if user != "" {
		r.Header.Set("Authorization", "Bearer "+f.bearer(user, "analyst"))
	}
	rec := httptest.NewRecorder()
	f.h.ServeHTTP(rec, r)
	if strings.Contains(rec.Body.String(), "SECRET") {
		f.t.Errorf("%s %s: the token is in the response", method, path)
	}
	return rec.Code, rec.Body.Bytes()
}

func (f *dataFixture) want(user, method, path string, body any, status int, code string) map[string]any {
	f.t.Helper()
	got, raw := f.call(user, method, path, body)
	out := map[string]any{}
	_ = json.Unmarshal(raw, &out)
	if got != status || (code != "" && out["code"] != code) {
		f.t.Errorf("%s %s = %d %s, want %d %s", method, path, got, raw, status, code)
	}
	return out
}

func (f *dataFixture) opened() int {
	return f.count(`SELECT count(*) FROM audit_event WHERE action = 'broker.token.opened'`)
}

func (f *dataFixture) noLeaks() {
	f.t.Helper()
	if strings.Contains(f.logs.String(), "SECRET") {
		f.t.Errorf("the token is in the logs: %s", f.logs.String())
	}
	if n := f.count(`SELECT (SELECT count(*) FROM audit_event WHERE payload::text LIKE '%SECRET%') +
		(SELECT count(*) FROM download_job j WHERE j::text LIKE '%SECRET%')`); n != 0 {
		f.t.Errorf("the token is in %d database rows", n)
	}
}

func request(account string, change ...func(map[string]any)) map[string]any {
	b := map[string]any{"account_id": account, "instrument_ids": []int64{7, 8}, "interval": "1minute", "from": "2026-11-01"}
	for _, c := range change {
		c(b)
	}
	return b
}

func set(key string, v any) func(map[string]any) {
	return func(b map[string]any) {
		if v == nil {
			delete(b, key)
			return
		}
		b[key] = v
	}
}

func TestDataJobStart(t *testing.T) {
	f := newDataFixture(t)
	u := f.user("meera", "analyst")
	acct := f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)

	got := f.want(u, "POST", "/data/jobs", request(acct, set("to", "2026-12-01")), 202, "")
	job, _ := got["job_id"].(string)
	if job == "" || got["status"] != "queued" || got["total"] != 4.0 || got["done"] != 1.0 || got["estimated_minutes"] != 0.1 ||
		got["from"] != "2026-11-01" || got["to"] != "2026-12-01" {
		t.Fatalf("answer %v", got)
	}
	if f.startBody != `{"token":"`+dataToken+`"}` {
		t.Fatalf("quant got %q", f.startBody)
	}
	var sent map[string]any
	_ = json.Unmarshal([]byte(f.prepareBody), &sent)
	if strings.Contains(f.prepareBody, "SECRET") || sent["username"] != "meera" || sent["account_id"] != acct || sent["to"] != "2026-12-01" {
		t.Fatalf("prepare body %s", f.prepareBody)
	}
	// Who asked, then the decrypt, in that order.
	if s := f.str(`SELECT string_agg(action || ':' || actor_kind || ':' || COALESCE(actor_id::text, payload->>'requested_by') || ':' || entity_id, ' ' ORDER BY id)
		FROM audit_event WHERE action LIKE 'data.download.%' OR action LIKE 'broker.token.%'`); s !=
		"data.download.request:user:"+u+":"+job+" broker.token.opened:system:meera:"+acct {
		t.Fatalf("audit %q", s)
	}
	if p := f.str(`SELECT payload->>'purpose' FROM audit_event WHERE action = 'broker.token.opened'`); p != "historical_download" {
		t.Fatalf("purpose %q", p)
	}
	f.noLeaks()
}

// Nothing is decrypted, and quant is never given a token, unless every check has passed.
func TestDataJobRefusedBeforeDecrypting(t *testing.T) {
	f := newDataFixture(t)
	u, blind, stranger := f.user("meera", "trader"), f.user("blind", "trader"), f.user("stranger", "analyst")
	admin, gone := f.user("root", "admin"), f.user("gone", "admin")
	acct := f.account("upstox", "UP1", true)
	unentitled, kite, disabled := f.account("upstox", "UP2", false), f.account("zerodha", "ZK1", true), f.account("upstox", "UP3", true)
	expired, never := f.account("upstox", "UP4", true), f.account("upstox", "UP5", true)
	for _, a := range []string{acct, unentitled, kite, disabled, expired, never} {
		f.mapUser(a, u, true)
	}
	f.mapUser(acct, blind, false)
	f.mapUser(acct, gone, true)
	f.exec(`UPDATE app_user SET is_active = false WHERE id = $1`, gone)
	f.exec(`UPDATE broker_account SET status = 'disabled' WHERE id = $1`, disabled)
	f.exec(`UPDATE broker_account SET token_expires_at = $2 WHERE id = $1`, expired, *f.now.Load())
	f.exec(`UPDATE broker_account SET access_token_enc = NULL, token_expires_at = NULL WHERE id = $1`, never)
	many := make([]int64, 501)
	for i := range many {
		many[i] = int64(i + 1)
	}

	for _, tt := range []struct {
		name   string
		user   string
		body   any
		status int
		code   string
	}{
		{"not signed in", "", request(acct), 401, "AUTH_UNAUTHENTICATED"},
		{"unmapped", stranger, request(acct), 404, "NOT_FOUND"},
		{"mapped without can_view", blind, request(acct), 404, "NOT_FOUND"},
		{"admin has no exception", admin, request(acct), 403, "FORBIDDEN"},
		{"deactivated since login", gone, request(acct), 403, "FORBIDDEN"},
		{"not entitled", u, request(unentitled), 403, "FORBIDDEN"},
		{"no such account", u, request("0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b"), 404, "NOT_FOUND"},
		{"disabled", u, request(disabled), 422, "DOWNLOAD_ACCOUNT_NOT_USABLE"},
		{"not upstox", u, request(kite), 422, "DOWNLOAD_ACCOUNT_NOT_USABLE"},
		{"token expires now", u, request(expired), 423, "BROKER_LOGIN_REQUIRED"},
		{"never logged in", u, request(never), 423, "BROKER_LOGIN_REQUIRED"},
		{"expired contracts", u, request(acct, set("include_expired", true)), 422, "EXPIRED_NOT_SUPPORTED"},
		{"to before from", u, request(acct, set("to", "2026-10-31")), 422, "DOWNLOAD_SPEC_INVALID"},
		{"not json", u, "{", 400, "BAD_REQUEST"},
		{"no body", u, nil, 400, "BAD_REQUEST"},
		{"no account", u, request(acct, set("account_id", nil)), 400, "BAD_REQUEST"},
		{"bad account", u, request("UP1"), 400, "BAD_REQUEST"},
		{"no instruments", u, request(acct, set("instrument_ids", []int64{})), 400, "BAD_REQUEST"},
		{"index instead of ids", u, request(acct, set("instrument_ids", nil), set("index", "NIFTY 50")), 400, "BAD_REQUEST"},
		{"too many", u, request(acct, set("instrument_ids", many)), 400, "BAD_REQUEST"},
		{"twice the same", u, request(acct, set("instrument_ids", []int64{7, 8, 7})), 400, "BAD_REQUEST"},
		{"negative id", u, request(acct, set("instrument_ids", []int64{7, -1})), 400, "BAD_REQUEST"},
		{"bad interval", u, request(acct, set("interval", "5minute")), 400, "BAD_REQUEST"},
		{"no from", u, request(acct, set("from", nil)), 400, "BAD_REQUEST"},
		{"bad from", u, request(acct, set("from", "01/11/2026")), 400, "BAD_REQUEST"},
	} {
		t.Run(tt.name, func(t *testing.T) { f.want(tt.user, "POST", "/data/jobs", tt.body, tt.status, tt.code) })
	}
	if n := f.prepares.Load(); n != 0 {
		t.Errorf("quant asked %d times", n)
	}

	// And refused by quant, still without a token.
	for _, tt := range []struct {
		name        string
		quantStatus int
		quantBody   string
		status      int
		code        string
		detail      any
	}{
		{"busy", 409, `{"code":"DOWNLOAD_ALREADY_RUNNING","detail":"x"}`, 409, "DOWNLOAD_ALREADY_RUNNING", nil},
		{"spec", 422, `{"code":"DOWNLOAD_SPEC_INVALID","detail":"no Upstox key: 7"}`, 422, "DOWNLOAD_SPEC_INVALID", "no Upstox key: 7"},
		{"account", 422, `{"code":"DOWNLOAD_ACCOUNT_NOT_USABLE","detail":"y"}`, 422, "DOWNLOAD_ACCOUNT_NOT_USABLE", "y"},
		{"static ip, without the address", 422, `{"code":"STATIC_IP_NOT_ON_HOST","detail":"10.1.2.3 is not"}`, 422, "STATIC_IP_NOT_ON_HOST", nil},
		{"unknown code", 422, `{"code":"BRAND_NEW","detail":"internals"}`, 503, "QUANT_UNAVAILABLE", nil},
		{"crash", 500, `Internal Server Error`, 503, "QUANT_UNAVAILABLE", nil},
	} {
		t.Run("quant: "+tt.name, func(t *testing.T) {
			f.onPrepare = func(w http.ResponseWriter, _ *http.Request) {
				w.WriteHeader(tt.quantStatus)
				_, _ = io.WriteString(w, tt.quantBody)
			}
			if got := f.want(u, "POST", "/data/jobs", request(acct), tt.status, tt.code); got["detail"] != tt.detail {
				t.Errorf("detail %v, want %v", got["detail"], tt.detail)
			}
		})
	}
	if n := f.opened(); n != 0 || f.starts.Load() != 0 {
		t.Fatalf("%d decrypts, %d starts", n, f.starts.Load())
	}
	if n := f.count(`SELECT count(*) FROM download_job`); n != 0 {
		t.Fatalf("%d jobs", n)
	}
}

func TestDataJobQuantMustBeOnLoopback(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	for _, target := range []string{"http://10.0.0.5:8090", "http://quant:8090", "https://127.0.0.1:8090", "http://127.0.0.1.evil.example"} {
		f.serve(target)
		f.want(u, "POST", "/data/jobs", request(acct), 503, "QUANT_UNAVAILABLE")
	}
	if n := f.count(`SELECT count(*) FROM audit_event WHERE action LIKE 'broker.token.%' OR action LIKE 'data.%'`); n != 0 {
		t.Fatalf("%d audit rows: something was opened or requested", n)
	}
}

func TestDataJobStartFailures(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	var elsewhere atomic.Int32
	other := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		elsewhere.Add(1)
		w.WriteHeader(http.StatusAccepted)
	}))
	defer other.Close()
	reply := func(status int, body string) func(http.ResponseWriter, *http.Request, string) {
		return func(w http.ResponseWriter, _ *http.Request, _ string) {
			w.WriteHeader(status)
			_, _ = io.WriteString(w, body)
		}
	}
	moveTo := func(status string, then func(http.ResponseWriter, *http.Request, string)) func(http.ResponseWriter, *http.Request, string) {
		return func(w http.ResponseWriter, r *http.Request, id string) {
			f.exec(`UPDATE download_job SET status = $2::job_status WHERE id = $1`, id, status)
			then(w, r, id)
		}
	}
	echo := `{"detail":[{"input":{"token":"` + dataToken + `"}}]}`
	for _, tt := range []struct {
		name      string
		onStart   func(http.ResponseWriter, *http.Request, string)
		status    int
		code      string
		jobStatus string
		jobError  string // prefix; "" = untouched
	}{
		{"busy", reply(409, `{"code":"DOWNLOAD_ALREADY_RUNNING"}`), 409, "DOWNLOAD_ALREADY_RUNNING", "failed", "DOWNLOAD_ALREADY_RUNNING: "},
		{"crash", reply(500, "boom"), 503, "QUANT_UNAVAILABLE", "failed", "QUANT_UNAVAILABLE: "},
		{"echoes the token", reply(422, echo), 503, "QUANT_UNAVAILABLE", "failed", "QUANT_UNAVAILABLE: "},
		{"connection dropped", func(http.ResponseWriter, *http.Request, string) { panic(http.ErrAbortHandler) }, 503, "QUANT_UNAVAILABLE", "failed", "QUANT_UNAVAILABLE: "},
		{"redirect", func(w http.ResponseWriter, r *http.Request, _ string) {
			http.Redirect(w, r, other.URL, http.StatusTemporaryRedirect)
		}, 503, "QUANT_UNAVAILABLE", "failed", "QUANT_UNAVAILABLE: "},
		{"another start won", moveTo("running", reply(409, `{"code":"DOWNLOAD_JOB_NOT_QUEUED"}`)), 409, "DOWNLOAD_ALREADY_RUNNING", "running", ""},
		{"cancelled meanwhile", moveTo("cancelled", reply(409, `{"code":"DOWNLOAD_JOB_NOT_QUEUED"}`)), 409, "DOWNLOAD_JOB_FINISHED", "cancelled", ""},
		{"started, answer lost", moveTo("running", reply(500, "")), 202, "", "running", ""},
		{"finished, answer lost", moveTo("done", reply(500, "")), 202, "", "done", ""},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f.exec(`DELETE FROM download_job`)
			opened, failed := f.opened(), f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.failed'`)
			f.mu.Lock()
			f.onStart = tt.onStart
			f.mu.Unlock()
			got := f.want(u, "POST", "/data/jobs", request(acct), tt.status, tt.code)
			if tt.status == 202 && got["status"] != tt.jobStatus {
				t.Errorf("answer %v", got)
			}
			if s := f.str(`SELECT status::text FROM download_job`); s != tt.jobStatus {
				t.Errorf("job is %s, want %s", s, tt.jobStatus)
			}
			e := f.str(`SELECT COALESCE(error, '') FROM download_job`)
			if (tt.jobError == "") != (e == "") || !strings.HasPrefix(e, tt.jobError) {
				t.Errorf("job error %q", e)
			}
			audits := 0
			if tt.jobStatus == "failed" {
				audits = 1
			}
			if n := f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.failed'`) - failed; n != audits {
				t.Errorf("%d failure audit rows, want %d", n, audits)
			}
			if n := f.opened() - opened; n != 1 {
				t.Errorf("%d decrypts", n)
			}
			f.noLeaks()
		})
	}
	if elsewhere.Load() != 0 {
		t.Fatal("a redirect was followed with the token")
	}
}

// Preparing takes time, and access can go away meanwhile. Every check runs again just before the decrypt.
func TestDataJobAccessLostDuringPrepare(t *testing.T) {
	for _, tt := range []struct {
		name, sql string // run on the user $1 and account $2 once the job is prepared
		status    int
		code      string
		jobError  string
	}{
		{"user deactivated", `UPDATE app_user SET is_active = false WHERE id = $1 AND $2 <> ''`, 403, "FORBIDDEN", "FORBIDDEN: "},
		{"mapping deleted", `DELETE FROM account_user_map WHERE user_id = $1 AND account_id::text = $2`, 404, "NOT_FOUND", "FORBIDDEN: "},
		{"can_view removed", `UPDATE account_user_map SET can_view = false WHERE user_id = $1 AND account_id::text = $2`, 404, "NOT_FOUND", "FORBIDDEN: "},
		{"entitlement removed", `UPDATE broker_account SET data_entitled = false WHERE $1::uuid IS NOT NULL AND id::text = $2`, 403, "FORBIDDEN", "FORBIDDEN: "},
		{"account disabled", `UPDATE broker_account SET status = 'disabled' WHERE $1::uuid IS NOT NULL AND id::text = $2`, 422, "DOWNLOAD_ACCOUNT_NOT_USABLE", "DOWNLOAD_ACCOUNT_NOT_USABLE: "},
		{"token expired", `UPDATE broker_account SET token_expires_at = now() - interval '1 hour' WHERE $1::uuid IS NOT NULL AND id::text = $2`, 423, "BROKER_LOGIN_REQUIRED", "BROKER_LOGIN_REQUIRED: "},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f := newDataFixture(t)
			u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
			f.mapUser(acct, u, true)
			f.afterPrepare = func(string) { f.exec(tt.sql, u, acct) }
			f.want(u, "POST", "/data/jobs", request(acct), tt.status, tt.code)
			if s := f.str(`SELECT status || ' ' || COALESCE(error, '') FROM download_job`); !strings.HasPrefix(s, "failed "+tt.jobError) {
				t.Errorf("job %q", s)
			}
			if n := f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.failed'`); n != 1 {
				t.Errorf("%d failure audit rows", n)
			}
			if f.opened() != 0 || f.starts.Load() != 0 {
				t.Errorf("%d decrypts, %d starts", f.opened(), f.starts.Load())
			}
		})
	}
}

// A job that is no longer queued has no use for a token.
func TestDataJobNotQueuedAfterPrepare(t *testing.T) {
	for status, code := range map[string]string{
		"cancelled": "DOWNLOAD_JOB_FINISHED", "running": "DOWNLOAD_ALREADY_RUNNING", "done": "DOWNLOAD_JOB_FINISHED", "failed": "DOWNLOAD_JOB_FINISHED",
	} {
		t.Run(status, func(t *testing.T) {
			f := newDataFixture(t)
			u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
			f.mapUser(acct, u, true)
			f.afterPrepare = func(id string) { f.exec(`UPDATE download_job SET status = $2::job_status WHERE id = $1`, id, status) }
			got := f.want(u, "POST", "/data/jobs", request(acct), 409, code)
			if status == "cancelled" && got["detail"] != "the job was cancelled before it began" {
				t.Errorf("answer %v", got)
			}
			if s := f.str(`SELECT status || ' ' || COALESCE(error, '') FROM download_job`); s != status+" " {
				t.Errorf("job %q", s)
			}
			if f.opened() != 0 || f.starts.Load() != 0 {
				t.Errorf("%d decrypts, %d starts", f.opened(), f.starts.Load())
			}
		})
	}
}

// If either audit row can't be written, quant never gets the token.
func TestDataJobNeedsItsAuditRows(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	f.exec(`CREATE FUNCTION no_audit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'audit is down'; END $$`)
	for _, action := range []string{"broker.token.opened", "data.download.request"} {
		f.exec(`DELETE FROM download_job`)
		f.exec(`CREATE TRIGGER no_audit BEFORE INSERT ON audit_event FOR EACH ROW WHEN (NEW.action = '` + action + `') EXECUTE FUNCTION no_audit()`)
		f.want(u, "POST", "/data/jobs", request(acct), 500, "INTERNAL")
		f.exec(`DROP TRIGGER no_audit ON audit_event`)
		if s := f.str(`SELECT status || ' ' || error FROM download_job`); !strings.HasPrefix(s, "failed INTERNAL: ") {
			t.Errorf("%s: job %q", action, s)
		}
	}
	if f.starts.Load() != 0 {
		t.Fatal("quant was given an unaudited token")
	}
	f.noLeaks()
}

func TestDataJobOneStartAtATime(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	inPrepare, release := make(chan struct{}), make(chan struct{})
	f.afterPrepare = func(string) { close(inPrepare); <-release }
	first := make(chan int)
	go func() {
		status, _ := f.call(u, "POST", "/data/jobs", request(acct))
		first <- status
	}()
	<-inPrepare
	f.want(u, "POST", "/data/jobs", request(acct), 409, "DOWNLOAD_ALREADY_RUNNING")
	close(release)
	if status := <-first; status != 202 {
		t.Fatalf("first start: %d", status)
	}
	if f.prepares.Load() != 1 || f.opened() != 1 {
		t.Fatalf("%d prepares, %d decrypts", f.prepares.Load(), f.opened())
	}
}

// Quant names the job its own child holds when it is busy. If that is this very job, a second start must not fail it.
func TestDataJobBusyWithThisJob(t *testing.T) {
	const other = "0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b"
	for _, tt := range []struct {
		name, jobID, want string
	}{
		{"this job", "self", "queued"},
		{"another job", `,"job_id":"` + other + `"`, "failed"},
		{"no job named", "", "failed"},
		{"null", `,"job_id":null`, "failed"},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f := newDataFixture(t)
			u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
			f.mapUser(acct, u, true)
			f.onStart = func(w http.ResponseWriter, _ *http.Request, id string) {
				extra := tt.jobID
				if extra == "self" {
					extra = `,"job_id":"` + id + `"`
				}
				w.WriteHeader(http.StatusConflict)
				_, _ = io.WriteString(w, `{"code":"DOWNLOAD_ALREADY_RUNNING","detail":"x"`+extra+`}`)
			}
			f.want(u, "POST", "/data/jobs", request(acct), 409, "DOWNLOAD_ALREADY_RUNNING")
			if s := f.str(`SELECT status::text FROM download_job`); s != tt.want {
				t.Errorf("job is %s, want %s", s, tt.want)
			}
		})
	}
}

// One bad row must not hide the others, nor have its contents logged.
func TestDataJobUnreadableRow(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	good := f.job(acct, u, "done", time.Hour)
	for _, spec := range []string{`{"interval": "day", "from": "ODD-VALUE", "to": "2026-02-01", "instruments": [1]}`, `{"interval": "day", "from": null}`, `["ODD-VALUE"]`} {
		bad := f.job(acct, u, "running", 0)
		f.exec(`UPDATE download_job SET spec = $2 WHERE id = $1`, bad, spec)
		status, raw := f.call(u, "GET", "/data/jobs", nil)
		var jobs []map[string]any
		if status != 200 || json.Unmarshal(raw, &jobs) != nil || len(jobs) != 1 || jobs[0]["id"] != good {
			t.Errorf("list: %d %s", status, raw)
		}
		if !strings.Contains(f.logs.String(), bad) {
			t.Error("the skipped job isn't in the log")
		}
		// Cancelling it fails, and then it isn't cancelled.
		f.want(u, "POST", "/data/jobs/"+bad+"/cancel", nil, 500, "INTERNAL")
		if s := f.str(`SELECT status::text FROM download_job WHERE id = $1`, bad); s != "running" {
			t.Errorf("answered 500 but the job is %s", s)
		}
		f.exec(`DELETE FROM download_job WHERE id = $1`, bad)
	}
	if n := f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.cancel'`); n != 0 {
		t.Errorf("%d cancel audit rows", n)
	}
	if strings.Contains(f.logs.String(), "ODD-VALUE") {
		t.Error("the row's contents are in the log")
	}
}

func TestDataJobErrorShowsNoAddress(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	id := f.job(acct, u, "failed", 0)
	for _, stored := range []string{"STATIC_IP_NOT_ON_HOST: 10.1.2.3 is not an address of this host", "STATIC_IP_NOT_ON_HOST"} {
		f.exec(`UPDATE download_job SET error = $2 WHERE id = $1`, id, stored)
		if got := f.want(u, "GET", "/data/jobs/"+id, nil, 200, ""); got["error"] != "STATIC_IP_NOT_ON_HOST: the account's static IP is not on this host" {
			t.Errorf("error %v", got["error"])
		}
	}
}

// A browser that goes away doesn't leave a prepared job behind.
func TestDataJobOutlivesTheRequest(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	ctx, cancel := context.WithCancel(context.Background())
	f.afterPrepare = func(string) { cancel() }
	raw, _ := json.Marshal(request(acct))
	r := httptest.NewRequest("POST", "/api/v1/data/jobs", bytes.NewReader(raw)).WithContext(ctx)
	r.Header.Set("Authorization", "Bearer "+f.bearer(u, "trader"))
	f.h.ServeHTTP(httptest.NewRecorder(), r)
	if f.starts.Load() != 1 {
		t.Fatal("the job was prepared but never started")
	}
}

func TestDataJobVisibility(t *testing.T) {
	f := newDataFixture(t)
	users := map[string]string{}
	for name, role := range map[string]string{"admin": "admin", "riskman": "risk_manager", "meera": "trader", "asha": "analyst", "blind": "trader", "stranger": "trader", "gone": "admin"} {
		users[name] = f.user(name, role)
	}
	f.exec(`UPDATE app_user SET is_active = false WHERE id = $1`, users["gone"])
	a, b := f.account("upstox", "UP1", true), f.account("upstox", "UP2", true)
	f.mapUser(a, users["meera"], true)
	f.mapUser(a, users["asha"], true)
	f.mapUser(b, users["asha"], true)
	f.mapUser(a, users["blind"], false)
	oldest := f.job(a, users["meera"], "done", 3*time.Hour)
	middle := f.job(b, users["asha"], "failed", 2*time.Hour)
	f.exec(`UPDATE download_job SET error = 'BROKER_REJECTED: x' WHERE id = $1`, middle)
	newest := f.job(a, users["blind"], "running", time.Hour) // asked for before losing can_view

	list := func(user, query string) (ids []string, jobs []map[string]any) {
		t.Helper()
		status, raw := f.call(users[user], "GET", "/data/jobs"+query, nil)
		if status != 200 || json.Unmarshal(raw, &jobs) != nil || jobs == nil { // [] and not null
			t.Fatalf("list as %s: %d %s", user, status, raw)
		}
		for _, j := range jobs {
			ids = append(ids, j["id"].(string))
		}
		return ids, jobs
	}
	for user, want := range map[string][]string{
		"admin": {newest, middle, oldest}, "riskman": {newest, middle, oldest}, "asha": {newest, middle, oldest},
		"meera": {newest, oldest}, "blind": nil, "stranger": nil,
	} {
		if ids, _ := list(user, ""); !slices.Equal(ids, want) {
			t.Errorf("%s sees %v, want %v", user, ids, want)
		}
		for _, id := range []string{oldest, middle, newest} {
			status, code := 404, "NOT_FOUND"
			if slices.Contains(want, id) {
				status, code = 200, ""
			}
			f.want(users[user], "GET", "/data/jobs/"+id, nil, status, code)
		}
	}
	if ids, _ := list("meera", "?limit=1"); !slices.Equal(ids, []string{newest}) {
		t.Errorf("limit 1: %v", ids)
	}
	for _, q := range []string{"?limit=0", "?limit=201", "?limit=-1", "?limit=x", "?limit=4294967297"} {
		f.want(users["admin"], "GET", "/data/jobs"+q, nil, 400, "BAD_REQUEST")
	}
	f.want(users["gone"], "GET", "/data/jobs", nil, 403, "FORBIDDEN")
	f.want(users["gone"], "GET", "/data/jobs/"+oldest, nil, 403, "FORBIDDEN")
	f.want("", "GET", "/data/jobs", nil, 401, "AUTH_UNAUTHENTICATED")
	f.want(users["admin"], "GET", "/data/jobs/0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b", nil, 404, "NOT_FOUND")
	f.want(users["admin"], "GET", "/data/jobs/not-an-id", nil, 400, "BAD_REQUEST")

	_, jobs := list("asha", "")
	j := jobs[1]
	if j["account_id"] != b || j["requested_by"] != "asha" || j["interval"] != "day" || j["from"] != "2026-01-01" || j["to"] != "2026-02-01" ||
		j["instrument_count"] != 3.0 || j["status"] != "failed" || j["done"] != 2.0 || j["total"] != 5.0 || j["new_bars"] != 40.0 ||
		j["error"] != "BROKER_REJECTED: x" || j["can_cancel"] != false {
		t.Errorf("job %v", j)
	}
	if e, present := jobs[0]["error"]; !present || e != nil {
		t.Errorf("no error must be null, got %v", jobs[0])
	}
	if jobs[0]["can_cancel"] != false { // running, but another's
		t.Error("asha may not cancel another's job")
	}
	if _, jobs := list("riskman", ""); jobs[0]["can_cancel"] != true || jobs[1]["can_cancel"] != false {
		t.Errorf("a risk manager may cancel the running one only: %v", jobs)
	}
}

func TestDataJobCancel(t *testing.T) {
	f := newDataFixture(t)
	meera, asha, rm, blind := f.user("meera", "trader"), f.user("asha", "analyst"), f.user("riskman", "risk_manager"), f.user("blind", "trader")
	acct := f.account("upstox", "UP1", true)
	f.mapUser(acct, meera, true)
	f.mapUser(acct, asha, true)
	f.mapUser(acct, blind, false)
	audits := func(id string) int {
		return f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.cancel' AND entity_id = $1 AND actor_kind = 'user' AND actor_id IS NOT NULL`, id)
	}
	for _, tt := range []struct {
		name, requester, user, from string
		status                      int
		code, after                 string
		audits                      int
	}{
		{"own, queued", meera, meera, "queued", 200, "", "cancelled", 1},
		{"own, running", meera, meera, "running", 200, "", "cancelled", 1},
		{"risk manager, another's", meera, rm, "running", 200, "", "cancelled", 1},
		{"already cancelled", meera, meera, "cancelled", 200, "", "cancelled", 0},
		{"done", meera, meera, "done", 409, "DOWNLOAD_JOB_FINISHED", "done", 0},
		{"failed", meera, rm, "failed", 409, "DOWNLOAD_JOB_FINISHED", "failed", 0},
		{"another's", meera, asha, "running", 403, "FORBIDDEN", "running", 0},
		{"own, no longer visible", blind, blind, "running", 404, "NOT_FOUND", "running", 0},
	} {
		t.Run(tt.name, func(t *testing.T) {
			id := f.job(acct, tt.requester, tt.from, 0)
			got := f.want(tt.user, "POST", "/data/jobs/"+id+"/cancel", nil, tt.status, tt.code)
			if tt.status == 200 && (got["id"] != id || got["status"] != "cancelled" || got["can_cancel"] != false || got["done"] != 2.0) {
				t.Errorf("answer %v", got)
			}
			if s := f.str(`SELECT status::text FROM download_job WHERE id = $1`, id); s != tt.after {
				t.Errorf("job is %s, want %s", s, tt.after)
			}
			if n := audits(id); n != tt.audits {
				t.Errorf("%d audit rows, want %d", n, tt.audits)
			}
		})
	}
	f.want(meera, "POST", "/data/jobs/0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b/cancel", nil, 404, "NOT_FOUND")

	// The status and its audit row go together.
	f.exec(`CREATE FUNCTION no_audit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'audit is down'; END $$`)
	f.exec(`CREATE TRIGGER no_audit BEFORE INSERT ON audit_event FOR EACH ROW WHEN (NEW.action = 'data.download.cancel') EXECUTE FUNCTION no_audit()`)
	id := f.job(acct, meera, "running", 0)
	f.want(meera, "POST", "/data/jobs/"+id+"/cancel", nil, 500, "INTERNAL")
	if s := f.str(`SELECT status::text FROM download_job WHERE id = $1`, id); s != "running" {
		t.Errorf("cancelled without an audit row: %s", s)
	}
}

// Cancel waits for the downloader's transaction, then sees what it left.
func TestDataJobCancelRacesTheFinish(t *testing.T) {
	f := newDataFixture(t)
	meera, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, meera, true)
	id := f.job(acct, meera, "running", 0)
	ctx := context.Background()
	tx, err := f.pool.Begin(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = tx.Rollback(ctx) }() // or a failure below would hang the cleanup on this connection
	if _, err := tx.Exec(ctx, `UPDATE download_job SET status = 'done' WHERE id = $1`, id); err != nil {
		t.Fatal(err)
	}
	answer := make(chan int, 1)
	go func() {
		status, _ := f.call(meera, "POST", "/data/jobs/"+id+"/cancel", nil)
		answer <- status
	}()
	deadline := time.Now().Add(3 * time.Second)
	for f.count(`SELECT count(*) FROM pg_stat_activity WHERE datname = current_database() AND wait_event_type = 'Lock'`) == 0 {
		if time.Now().After(deadline) {
			t.Fatal("the cancel never waited for the row")
		}
		time.Sleep(10 * time.Millisecond)
	}
	if err := tx.Commit(ctx); err != nil {
		t.Fatal(err)
	}
	if status := <-answer; status != 409 {
		t.Fatalf("cancel = %d", status)
	}
	if s := f.str(`SELECT status::text FROM download_job WHERE id = $1`, id); s != "done" {
		t.Fatalf("job is %s", s)
	}
}

func TestDatasets(t *testing.T) {
	f := newDataFixture(t)
	u, gone := f.user("asha", "analyst"), f.user("gone", "analyst")
	f.exec(`UPDATE app_user SET is_active = false WHERE id = $1`, gone)
	inst := func(symbol string) string {
		return f.str(`INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, valid_from)
			VALUES ('NSE', 'EQ', $1, $1, 0.05, '2020-01-01') RETURNING id::text`, symbol)
	}
	infy, tcs := inst("INFY"), inst("TCS")
	add := func(id, interval, from, to, path string, rows int) {
		f.exec(`INSERT INTO dataset (kind, interval, source, instrument_id, from_ts, to_ts, path, row_count, sha256)
			VALUES ('bars', $1, 'upstox', $2::text::bigint, $3::text::timestamptz, $4::text::timestamptz, $5, $6, 'deadbeefhash')`, interval, id, from, to, path, rows)
	}
	add(tcs, "day", "2025-12-31T18:30:00Z", "2026-12-23T18:30:00Z", "lake/tcs-day", 240)
	add(infy, "1minute", "2026-10-01T03:45:00Z", "2026-10-30T09:59:00Z", "lake/infy-10", 7000)
	add(infy, "1minute", "2026-11-02T03:45:00Z", "2026-11-30T09:59:00Z", "lake/infy-11", 6000)
	f.exec(`INSERT INTO dataset (kind, interval, source, instrument_id, from_ts, to_ts, path, row_count, sha256)
		VALUES ('ticks', '1minute', 'upstox', $1::text::bigint, '2020-01-01', now(), 'lake/ticks', 1, 'x')`, infy)

	list := func(query string) []map[string]any {
		t.Helper()
		status, raw := f.call(u, "GET", "/data/datasets"+query, nil)
		var out []map[string]any
		if status != 200 || json.Unmarshal(raw, &out) != nil || out == nil {
			t.Fatalf("%s: %d %s", query, status, raw)
		}
		if strings.Contains(string(raw), "lake/") || strings.Contains(string(raw), "deadbeef") {
			t.Errorf("a path or hash is in %s", raw)
		}
		return out
	}
	all := list("")
	if len(all) != 2 {
		t.Fatalf("datasets %v", all)
	}
	want := map[string]any{"instrument_id": all[0]["instrument_id"], "tradingsymbol": "INFY", "exchange": "NSE", "interval": "1minute", "source": "upstox",
		"from": "2026-10-01T03:45:00Z", "to": "2026-11-30T09:59:00Z", "row_count": 13000.0, "files": 2.0}
	if fmt.Sprint(all[0]) != fmt.Sprint(want) || fmt.Sprint(all[0]["instrument_id"]) != infy {
		t.Errorf("got  %v\nwant %v", all[0], want)
	}
	// A day bar is stamped 00:00 IST, which is 18:30 UTC the day before.
	if all[1]["tradingsymbol"] != "TCS" || all[1]["from"] != "2025-12-31T18:30:00Z" || all[1]["to"] != "2026-12-23T18:30:00Z" {
		t.Errorf("day dataset %v", all[1])
	}
	for query, n := range map[string]int{"?instrument_id=" + tcs: 1, "?interval=day": 1, "?limit=1": 1, "?instrument_id=" + tcs + "&interval=1minute": 0, "?limit=1000": 2} {
		if got := list(query); len(got) != n {
			t.Errorf("%s: %d rows, want %d", query, len(got), n)
		}
	}
	for _, q := range []string{"?limit=0", "?limit=1001", "?instrument_id=0", "?interval=5minute"} {
		f.want(u, "GET", "/data/datasets"+q, nil, 400, "BAD_REQUEST")
	}
	f.want(gone, "GET", "/data/datasets", nil, 403, "FORBIDDEN")
	f.want("", "GET", "/data/datasets", nil, 401, "AUTH_UNAUTHENTICATED")
}
