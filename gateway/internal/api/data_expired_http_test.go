package api

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

const expiredRoute = "/data/jobs/expired-options"

// newExpiredFixture is the /data fixture with quant's expired-options prepare in front of the phase 1 fake.
func newExpiredFixture(t *testing.T) *dataFixture {
	t.Helper()
	f := newDataFixture(t)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/internal/download/expired-jobs" {
			f.quant(w, r)
			return
		}
		raw, _ := io.ReadAll(r.Body)
		if r.Header.Get("X-Vyuha-Internal") != "1" {
			w.WriteHeader(http.StatusForbidden)
			return
		}
		f.prepares.Add(1)
		f.mu.Lock()
		f.prepareBody = string(raw)
		f.mu.Unlock()
		if f.onPrepare != nil {
			f.onPrepare(w, r)
			return
		}
		var b map[string]any
		_ = json.Unmarshal(raw, &b)
		if b["expiry_to"] == nil {
			b["expiry_to"] = "2026-12-24"
		}
		id := f.expiredJob(b["account_id"], b["username"], "queued", map[string]any{
			"kind": "options_expired", "underlying_id": b["underlying_id"], "interval": b["interval"], "expiry_from": b["expiry_from"],
			"expiry_to": b["expiry_to"], "days_before_expiry": 7, "strike_min": b["strike_min"], "strike_max": b["strike_max"],
		}, `{"done": 1, "total": 0, "last_cursor": null, "new_bars": 0}`)
		if f.afterPrepare != nil {
			f.afterPrepare(id)
		}
		_, _ = fmt.Fprintf(w, `{"job_id":%q,"chunks":0,"total":0,"done":1,"estimated_minutes":null,"from":%q,"to":%q}`, id, b["expiry_from"], b["expiry_to"])
	}))
	t.Cleanup(srv.Close)
	f.serve(srv.URL)
	return f
}

func (f *dataFixture) expiredJob(account, username any, status string, spec map[string]any, progress string) string {
	f.t.Helper()
	raw, _ := json.Marshal(spec)
	return f.str(`INSERT INTO download_job (requested_by, account_id, spec, status, progress)
		SELECT id, $2::text::uuid, $3::text::jsonb, $4::text::job_status, $5::text::jsonb FROM app_user WHERE username = $1 RETURNING id::text`,
		username, account, string(raw), status, progress)
}

func (f *dataFixture) index(symbol string) string {
	f.t.Helper()
	return f.str(`INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, valid_from)
		VALUES ('NSE', 'IDX', $1, $1, 0.05, '2020-01-01') RETURNING id::text`, symbol)
}

// listed returns how many items a list route answers.
func (f *dataFixture) listed(user, path string) int {
	f.t.Helper()
	status, raw := f.call(user, "GET", path, nil)
	var out []any
	if status != 200 || json.Unmarshal(raw, &out) != nil {
		f.t.Fatalf("%s: %d %s", path, status, raw)
	}
	return len(out)
}

func expiredRequest(account string, change ...func(map[string]any)) map[string]any {
	b := map[string]any{"account_id": account, "underlying_id": 51, "interval": "1minute", "expiry_from": "2026-11-01"}
	for _, c := range change {
		c(b)
	}
	return b
}

func TestExpiredJobStart(t *testing.T) {
	f := newExpiredFixture(t)
	u := f.user("meera", "analyst")
	acct := f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)

	got := f.want(u, "POST", expiredRoute, expiredRequest(acct, set("expiry_to", "2026-12-01"), set("days_before_expiry", 0),
		set("strike_min", "21000"), set("strike_max", "22000.5")), 202, "")
	job, _ := got["job_id"].(string)
	minutes, present := got["estimated_minutes"]
	if job == "" || got["status"] != "queued" || got["total"] != 0.0 || got["done"] != 1.0 || !present || minutes != nil ||
		got["from"] != "2026-11-01" || got["to"] != "2026-12-01" {
		t.Fatalf("answer %v", got)
	}
	if f.startBody != `{"token":"`+dataToken+`"}` {
		t.Fatalf("quant got %q", f.startBody)
	}
	// Quant refuses unknown fields. Strikes go as the strings they came as.
	if want := `{"account_id":"` + acct + `","username":"meera","underlying_id":51,"interval":"1minute","expiry_from":"2026-11-01",` +
		`"expiry_to":"2026-12-01","days_before_expiry":0,"strike_min":"21000","strike_max":"22000.5"}`; f.prepareBody != want {
		t.Fatalf("prepare body %s\nwant         %s", f.prepareBody, want)
	}
	// Who asked, then the decrypt, in that order, and one of each.
	if s := f.str(`SELECT string_agg(action || ':' || actor_kind || ':' || COALESCE(actor_id::text, payload->>'requested_by') || ':' || entity_id, ' ' ORDER BY id)
		FROM audit_event WHERE action LIKE 'data.download.%' OR action LIKE 'broker.token.%'`); s !=
		"data.download.request:user:"+u+":"+job+" broker.token.opened:system:meera:"+acct {
		t.Fatalf("audit %q", s)
	}
	var payload map[string]any
	_ = json.Unmarshal([]byte(f.str(`SELECT payload::text FROM audit_event WHERE action = 'data.download.request'`)), &payload)
	if want := map[string]any{"account_id": acct, "kind": "options_expired", "underlying_id": 51.0, "interval": "1minute", "expiry_from": "2026-11-01",
		"expiry_to": "2026-12-01", "days_before_expiry": 0.0, "strike_min": "21000", "strike_max": "22000.5"}; fmt.Sprint(payload) != fmt.Sprint(want) {
		t.Fatalf("audit payload %v\nwant          %v", payload, want)
	}
	if f.opened() != 1 {
		t.Fatalf("%d decrypts", f.opened())
	}
	f.noLeaks()

	// What isn't set isn't sent, null included, but the days are: quant's own default never applies.
	f.exec(`DELETE FROM download_job`)
	f.want(u, "POST", expiredRoute, `{"account_id":"`+acct+`","underlying_id":51,"interval":"day","expiry_from":"2026-11-01",
		"expiry_to":null,"days_before_expiry":null,"strike_min":null,"strike_max":null}`, 202, "")
	if want := `{"account_id":"` + acct + `","username":"meera","underlying_id":51,"interval":"day","expiry_from":"2026-11-01","days_before_expiry":7}`; f.prepareBody != want {
		t.Fatalf("prepare body %s\nwant         %s", f.prepareBody, want)
	}
	if p := f.str(`SELECT payload::text FROM audit_event WHERE action = 'data.download.request' ORDER BY id DESC LIMIT 1`); strings.Contains(p, "null") ||
		!strings.Contains(p, `"2026-12-24"`) || !strings.Contains(p, `"days_before_expiry": 7`) { // the range quant settled on
		t.Fatalf("audit payload %s", p)
	}
}

func TestExpiredJobLongestWindow(t *testing.T) {
	f := newExpiredFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	f.want(u, "POST", expiredRoute, expiredRequest(acct, set("days_before_expiry", 90)), 202, "")
	if !strings.Contains(f.prepareBody, `"days_before_expiry":90`) {
		t.Fatalf("prepare body %s", f.prepareBody)
	}
}

// Nothing is decrypted, and quant is never given a token, unless every check has passed.
func TestExpiredJobRefusedBeforeDecrypting(t *testing.T) {
	f := newExpiredFixture(t)
	u, blind, stranger := f.user("meera", "trader"), f.user("blind", "trader"), f.user("stranger", "analyst")
	admin, rm, gone := f.user("root", "admin"), f.user("riskman", "risk_manager"), f.user("gone", "admin")
	acct := f.account("upstox", "UP1", true)
	unentitled, kite, disabled := f.account("upstox", "UP2", false), f.account("zerodha", "ZK1", true), f.account("upstox", "UP3", true)
	late := f.account("upstox", "UP4", true)
	for _, a := range []string{acct, unentitled, kite, disabled, late} {
		f.mapUser(a, u, true)
	}
	f.mapUser(acct, blind, false)
	f.mapUser(acct, gone, true)
	f.exec(`UPDATE app_user SET is_active = false WHERE id = $1`, gone)
	f.exec(`UPDATE broker_account SET status = 'disabled' WHERE id = $1`, disabled)
	f.exec(`UPDATE broker_account SET token_expires_at = $2 WHERE id = $1`, late, *f.now.Load())

	type refusal struct {
		name   string
		user   string
		body   any
		status int
		code   string
	}
	tests := []refusal{
		{"not signed in", "", expiredRequest(acct), 401, "AUTH_UNAUTHENTICATED"},
		{"unmapped", stranger, expiredRequest(acct), 404, "NOT_FOUND"},
		{"mapped without can_view", blind, expiredRequest(acct), 404, "NOT_FOUND"},
		{"admin has no exception", admin, expiredRequest(acct), 403, "FORBIDDEN"},
		{"nor has a risk manager", rm, expiredRequest(acct), 403, "FORBIDDEN"},
		{"deactivated since login", gone, expiredRequest(acct), 403, "FORBIDDEN"},
		{"not entitled", u, expiredRequest(unentitled), 403, "FORBIDDEN"},
		{"no such account", u, expiredRequest("0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b"), 404, "NOT_FOUND"},
		{"disabled", u, expiredRequest(disabled), 422, "DOWNLOAD_ACCOUNT_NOT_USABLE"},
		{"not upstox", u, expiredRequest(kite), 422, "DOWNLOAD_ACCOUNT_NOT_USABLE"},
		{"token expires now", u, expiredRequest(late), 423, "BROKER_LOGIN_REQUIRED"},
		{"to before from", u, expiredRequest(acct, set("expiry_to", "2026-10-31")), 422, "DOWNLOAD_SPEC_INVALID"},
		{"strikes crossed", u, expiredRequest(acct, set("strike_min", "9000.0001"), set("strike_max", "9000")), 422, "DOWNLOAD_SPEC_INVALID"},
		{"not json", u, "{", 400, "BAD_REQUEST"},
		{"no body", u, nil, 400, "BAD_REQUEST"},
		{"no account", u, expiredRequest(acct, set("account_id", nil)), 400, "BAD_REQUEST"},
		{"no underlying", u, expiredRequest(acct, set("underlying_id", nil)), 400, "BAD_REQUEST"},
		{"negative underlying", u, expiredRequest(acct, set("underlying_id", -1)), 400, "BAD_REQUEST"},
		{"bad interval", u, expiredRequest(acct, set("interval", "5minute")), 400, "BAD_REQUEST"},
		{"no expiry_from", u, expiredRequest(acct, set("expiry_from", nil)), 400, "BAD_REQUEST"},
		{"bad expiry_from", u, expiredRequest(acct, set("expiry_from", "01/11/2026")), 400, "BAD_REQUEST"},
		{"days below 0", u, expiredRequest(acct, set("days_before_expiry", -1)), 400, "BAD_REQUEST"},
		{"days above 90", u, expiredRequest(acct, set("days_before_expiry", 91)), 400, "BAD_REQUEST"},
	}
	for name, strike := range map[string]any{
		"a number": 21000, "zero": "0", "zero with decimals": "0.0000", "empty": "", "negative": "-1", "signed": "+1", "exponent": "1e5",
		"five decimals": "1.00001", "15 digits": "123456789012345", "no fraction": "1.", "no integer": ".5", "comma": "21,000", "space": " 1",
		"newline": "1\n", "NaN": "NaN", "other digits": "२१०००",
	} {
		tests = append(tests, refusal{"strike_min: " + name, u, expiredRequest(acct, set("strike_min", strike)), 400, "BAD_REQUEST"},
			refusal{"strike_max: " + name, u, expiredRequest(acct, set("strike_max", strike)), 400, "BAD_REQUEST"})
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) { f.want(tt.user, "POST", expiredRoute, tt.body, tt.status, tt.code) })
	}
	if got := f.want(u, "POST", expiredRoute, expiredRequest(acct, set("expiry_to", "2026-10-31")), 422, ""); got["detail"] != "expiry_to is before expiry_from" {
		t.Errorf("crossed expiries: %v", got)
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
		{"spec", 422, `{"code":"DOWNLOAD_SPEC_INVALID","detail":"51 is not a current index"}`, 422, "DOWNLOAD_SPEC_INVALID", "51 is not a current index"},
		{"static ip, without the address", 422, `{"code":"STATIC_IP_NOT_ON_HOST","detail":"10.1.2.3 is not"}`, 422, "STATIC_IP_NOT_ON_HOST", nil},
		{"a code only a run can give", 422, `{"code":"BROKER_PLAN_REQUIRED","detail":"x"}`, 503, "QUANT_UNAVAILABLE", nil},
		{"likewise", 422, `{"code":"EXPIRIES_NOT_AVAILABLE","detail":"x"}`, 503, "QUANT_UNAVAILABLE", nil},
		{"no total", 200, `{"job_id":"0b6f8d4e-2c1a-4f5e-9a7b-3c2d1e0f9a8b","chunks":0,"done":0,"from":"2026-11-01","to":"2026-12-01"}`, 503, "QUANT_UNAVAILABLE", nil},
	} {
		t.Run("quant: "+tt.name, func(t *testing.T) {
			f.onPrepare = func(w http.ResponseWriter, _ *http.Request) {
				w.WriteHeader(tt.quantStatus)
				_, _ = io.WriteString(w, tt.quantBody)
			}
			if got := f.want(u, "POST", expiredRoute, expiredRequest(acct), tt.status, tt.code); got["detail"] != tt.detail {
				t.Errorf("detail %v, want %v", got["detail"], tt.detail)
			}
		})
	}
	for _, target := range []string{"http://10.0.0.5:8090", "https://127.0.0.1:8090"} {
		f.serve(target)
		f.want(u, "POST", expiredRoute, expiredRequest(acct), 503, "QUANT_UNAVAILABLE")
	}
	if n := f.opened(); n != 0 || f.starts.Load() != 0 {
		t.Fatalf("%d decrypts, %d starts", n, f.starts.Load())
	}
	if n := f.count(`SELECT (SELECT count(*) FROM download_job) + (SELECT count(*) FROM audit_event WHERE action LIKE 'data.%')`); n != 0 {
		t.Fatalf("%d jobs or audit rows", n)
	}
}

// Strikes are compared as decimals: as strings, or as floats at the last digit, these would come out wrong.
func TestExpiredJobStrikesInOrder(t *testing.T) {
	f := newExpiredFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	for _, tt := range []struct {
		min, max string
		status   int
	}{
		{"9000", "10000", 202}, {"10000", "9000", 422}, {"100", "100.0000", 202}, {"00100", "99", 422}, {"99999999999999.9998", "99999999999999.9999", 202},
		{"99999999999999.9999", "99999999999999.9998", 422},
	} {
		got := f.want(u, "POST", expiredRoute, expiredRequest(acct, set("strike_min", tt.min), set("strike_max", tt.max)), tt.status, "")
		if tt.status == 422 && got["detail"] != "strike_min is above strike_max" {
			t.Errorf("%s..%s: %v", tt.min, tt.max, got)
		}
	}
}

// The checks around the decrypt are the phase 1 ones; this shows that the new route goes through them.
func TestExpiredJobChecksAgainBeforeDecrypting(t *testing.T) {
	for _, tt := range []struct {
		name, sql string // run on the user $1 and account $2 once the job is prepared
		status    int
		code      string
		job       string
	}{
		{"mapping deleted", `DELETE FROM account_user_map WHERE user_id = $1 AND account_id::text = $2`, 404, "NOT_FOUND", "failed FORBIDDEN: "},
		{"entitlement removed", `UPDATE broker_account SET data_entitled = false WHERE $1::uuid IS NOT NULL AND id::text = $2`, 403, "FORBIDDEN", "failed FORBIDDEN: "},
		{"job cancelled", `UPDATE download_job SET status = 'cancelled' WHERE requested_by = $1 AND account_id::text = $2`, 409, "DOWNLOAD_JOB_FINISHED", "cancelled "},
		{"no audit", `CREATE FUNCTION no_audit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'audit is down'; END $$;
			CREATE TRIGGER no_audit BEFORE INSERT ON audit_event FOR EACH ROW WHEN (NEW.action = 'data.download.request') EXECUTE FUNCTION no_audit()`, 500, "INTERNAL", "failed INTERNAL: "},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f := newExpiredFixture(t)
			u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
			f.mapUser(acct, u, true)
			f.afterPrepare = func(string) {
				if strings.HasPrefix(tt.sql, "CREATE") {
					f.exec(tt.sql)
					return
				}
				f.exec(tt.sql, u, acct)
			}
			f.want(u, "POST", expiredRoute, expiredRequest(acct), tt.status, tt.code)
			if s := f.str(`SELECT status || ' ' || COALESCE(error, '') FROM download_job`); !strings.HasPrefix(s, tt.job) {
				t.Errorf("job %q", s)
			}
			if f.opened() != 0 || f.starts.Load() != 0 {
				t.Errorf("%d decrypts, %d starts", f.opened(), f.starts.Load())
			}
		})
	}
}

func TestExpiredJobStartFailureIsRecorded(t *testing.T) {
	f := newExpiredFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	f.onStart = func(w http.ResponseWriter, _ *http.Request, _ string) {
		w.WriteHeader(http.StatusInternalServerError)
		_, _ = io.WriteString(w, dataToken)
	}
	f.want(u, "POST", expiredRoute, expiredRequest(acct), 503, "QUANT_UNAVAILABLE")
	if s := f.str(`SELECT status || ' ' || error FROM download_job`); !strings.HasPrefix(s, "failed QUANT_UNAVAILABLE: ") {
		t.Errorf("job %q", s)
	}
	if n := f.count(`SELECT count(*) FROM audit_event WHERE action = 'data.download.failed'`); n != 1 || f.opened() != 1 {
		t.Errorf("%d failure audit rows, %d decrypts", n, f.opened())
	}
	f.noLeaks()
}

// One start at a time, whichever route it came by.
func TestExpiredJobSharesTheOneStart(t *testing.T) {
	f := newExpiredFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	inPrepare, release := make(chan struct{}), make(chan struct{})
	f.afterPrepare = func(string) { close(inPrepare); <-release }
	first := make(chan int)
	go func() {
		status, _ := f.call(u, "POST", expiredRoute, expiredRequest(acct))
		first <- status
	}()
	<-inPrepare
	f.want(u, "POST", "/data/jobs", request(acct), 409, "DOWNLOAD_ALREADY_RUNNING")
	f.want(u, "POST", expiredRoute, expiredRequest(acct), 409, "DOWNLOAD_ALREADY_RUNNING")
	close(release)
	if status := <-first; status != 202 || f.prepares.Load() != 1 || f.opened() != 1 {
		t.Fatalf("first start: %d; %d prepares, %d decrypts", status, f.prepares.Load(), f.opened())
	}
}

func TestIncludeExpiredNamesTheNewRoute(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	got := f.want(u, "POST", "/data/jobs", request(acct, set("include_expired", true)), 422, "EXPIRED_NOT_SUPPORTED")
	if d, _ := got["detail"].(string); !strings.Contains(d, expiredRoute) {
		t.Errorf("detail %q", d)
	}
}

func TestDataJobKinds(t *testing.T) {
	f := newDataFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	nifty := f.index("NIFTY 50")
	spec := func(change ...func(map[string]any)) map[string]any {
		s := map[string]any{"kind": "options_expired", "underlying_id": json.Number(nifty), "interval": "1minute", "expiry_from": "2026-02-01",
			"expiry_to": "2026-02-15", "days_before_expiry": 7, "strike_min": nil, "strike_max": "22000.5"}
		for _, c := range change {
			c(s)
		}
		return s
	}
	check := func(id string, want map[string]any) {
		t.Helper()
		got := f.want(u, "GET", "/data/jobs/"+id, nil, 200, "")
		for k, v := range want {
			if g, present := got[k]; !present || g != v {
				t.Errorf("%s = %v (present: %v), want %v", k, g, present, v)
			}
		}
	}

	check(f.job(acct, u, "done", time.Hour), map[string]any{ // a phase 1 row
		"kind": "bars", "underlying": nil, "from": "2026-01-01", "to": "2026-02-01", "instrument_count": 3.0,
		"earliest_expiry_listed": nil, "days_before_first_bar": nil, "days_without_bars": nil,
	})
	bars := f.job(acct, u, "done", time.Hour) // these mean something for expired options only
	f.exec(`UPDATE download_job SET progress = progress || '{"earliest_expiry_listed": "2026-02-05", "days_before_first_bar": 3, "days_without_bars": 2}' WHERE id = $1`, bars)
	check(bars, map[string]any{"earliest_expiry_listed": nil, "days_before_first_bar": nil, "days_without_bars": nil})
	f.exec(`DELETE FROM download_job WHERE id = $1`, bars)
	// A bars spec that names an index is still a bars job.
	bars = f.job(acct, u, "done", time.Hour)
	f.exec(`UPDATE download_job SET spec = spec || jsonb_build_object('underlying_id', $2::text::bigint, 'days_before_expiry', 7, 'strike_min', '1', 'strike_max', '2') WHERE id = $1`, bars, nifty)
	check(bars, map[string]any{"kind": "bars", "underlying": nil, "days_before_expiry": nil, "strike_min": nil, "strike_max": nil})
	f.exec(`DELETE FROM download_job WHERE id = $1`, bars)
	fresh := f.expiredJob(acct, "meera", "running", spec(), `{"done": 0, "total": 0, "last_cursor": null, "new_bars": 0}`)
	check(fresh, map[string]any{
		"kind": "options_expired", "underlying": "NIFTY 50", "from": "2026-02-01", "to": "2026-02-15", "instrument_count": 1.0, "interval": "1minute",
		"days_before_expiry": 7.0, "strike_min": nil, "strike_max": "22000.5",
		"done": 0.0, "total": 0.0, "earliest_expiry_listed": nil, "days_before_first_bar": nil, "days_without_bars": nil, "can_cancel": true,
	})
	check(f.expiredJob(acct, "meera", "done", spec(),
		`{"done": 9, "total": 9, "last_cursor": "2026-02-10", "new_bars": 40, "earliest_expiry_listed": "2026-02-05", "days_before_first_bar": 0, "days_without_bars": 2}`),
		map[string]any{"earliest_expiry_listed": "2026-02-05", "days_before_first_bar": 0.0, "days_without_bars": 2.0, "done": 9.0, "new_bars": 40.0})
	if got := f.want(u, "POST", "/data/jobs/"+fresh+"/cancel", nil, 200, ""); got["kind"] != "options_expired" || got["underlying"] != "NIFTY 50" {
		t.Errorf("cancelled %v", got)
	}

	// Odd rows: each is listed without its underlying, or skipped. None hides the rest, and none is a 500.
	count := func() int { return f.listed(u, "/data/jobs") }
	for _, v := range []any{"ODD", 1.5, 1e30, json.Number("99999999999999999999"), -1, nil, 999999999, map[string]any{}} {
		id := f.expiredJob(acct, "meera", "done", spec(func(s map[string]any) { s["underlying_id"] = v }), `{}`)
		check(id, map[string]any{"kind": "options_expired", "underlying": nil})
		if n := count(); n != 4 {
			t.Errorf("underlying_id %v: %d jobs", v, n)
		}
		f.exec(`DELETE FROM download_job WHERE id = $1`, id)
	}
	for name, change := range map[string]func(map[string]any){
		"unknown kind, else readable": func(s map[string]any) { s["kind"], s["from"], s["to"] = "ODD", "2026-02-01", "2026-02-15" },
		"no first expiry":             set("expiry_from", nil), "bad last expiry": set("expiry_to", "2026-02-30"),
	} {
		id := f.expiredJob(acct, "meera", "done", spec(change), `{}`)
		if n := count(); n != 3 {
			t.Errorf("%s: %d jobs", name, n)
		}
		f.exec(`DELETE FROM download_job WHERE id = $1`, id)
	}
	f.expiredJob(acct, "meera", "done", spec(), `{"earliest_expiry_listed": "ODD"}`)
	if n := count(); n != 3 {
		t.Errorf("bad progress: %d jobs", n)
	}
	if strings.Contains(f.logs.String(), "ODD") {
		t.Error("a row's contents are in the log")
	}
}

func TestExpiredDatasets(t *testing.T) {
	f := newDataFixture(t)
	u, gone := f.user("asha", "analyst"), f.user("gone", "analyst")
	f.exec(`UPDATE app_user SET is_active = false WHERE id = $1`, gone)
	acct := f.account("upstox", "UP1", true)
	job := f.job(acct, u, "done", 0)
	nifty, bank := f.index("NIFTY 50"), f.index("NIFTY BANK")
	add := func(kind, id, interval, path string, rows int) {
		f.exec(`INSERT INTO dataset (kind, interval, source, instrument_id, from_ts, to_ts, path, row_count, sha256)
			VALUES ($1, $2, 'upstox', $3::text::bigint, '2026-02-03T03:45:00Z', '2026-02-10T09:59:00Z', $4, $5, 'deadbeefhash')`, kind, interval, id, path, rows)
	}
	path := func(symbol, expiry, interval string) string {
		return "options_expired/source=upstox/underlying=" + symbol + "/expiry=" + expiry + "/interval=" + interval + "/part-0.parquet"
	}
	source := "upstox"
	contract := func(underlying, expiry, strike string, ranges ...string) {
		id := f.str(`INSERT INTO expired_contract (source, underlying_id, expiry, strike, option_type, broker_key, tradingsymbol, lot_size, weekly, raw)
			VALUES ($4::text::broker_kind, $1::text::bigint, $2::text::date, $3::text::numeric, 'CE', $1 || $2 || $3, 'X', 75, true, '{}') RETURNING id::text`, underlying, expiry, strike, source)
		for _, r := range ranges { // interval:from
			interval, from, _ := strings.Cut(r, ":")
			f.exec(`INSERT INTO expired_coverage (contract_id, interval, from_date, to_date, job_id)
				VALUES ($1::text::bigint, $2, $3::text::date, '2026-02-17', $4::text::uuid)`, id, interval, from, job)
		}
	}
	add("options_expired", nifty, "1minute", path("NIFTY", "2026-02-10", "1minute"), 5000)
	add("options_expired", nifty, "day", path("NIFTY", "2026-02-10", "day"), 12)
	add("options_expired", nifty, "1minute", path("NIFTY", "2026-02-17", "1minute"), 700)
	add("options_expired", bank, "1minute", path("BANKNIFTY", "2026-02-10", "1minute"), 300)
	add("bars", nifty, "day", "bars/nifty/expiry=2026-02-10/x", 240)
	contract(nifty, "2026-02-10", "21000", "1minute:2026-02-03", "1minute:2026-01-20", "day:2026-02-03") // two ranges, one contract
	contract(nifty, "2026-02-10", "21050", "1minute:2026-02-03")
	contract(nifty, "2026-02-10", "21100") // listed, not downloaded
	contract(nifty, "2026-02-17", "21000", "1minute:2026-02-10")
	source = "zerodha" // the same contracts from elsewhere are not these files'
	contract(nifty, "2026-02-10", "21000", "1minute:2026-02-03")
	contract(nifty, "2026-02-10", "22000", "1minute:2026-02-03")
	source = "upstox"
	// Re-listed: an older expiry is under the index's former id, which sorts by expiry all the same.
	f.exec(`UPDATE instrument SET valid_to = '2026-01-31' WHERE id = $1::text::bigint`, nifty)
	relisted := f.str(`INSERT INTO instrument (exchange, segment, symbol, tradingsymbol, tick_size, valid_from)
		VALUES ('NSE', 'IDX', 'NIFTY 50', 'NIFTY 50', 0.05, '2026-02-01') RETURNING id::text`)
	add("options_expired", relisted, "1minute", path("NIFTY", "2026-02-24", "1minute"), 900)
	// Rows no job writes. Without a month and day they take no place under the limit: they would sort before the bank's.
	add("options_expired", nifty, "1minute", "options_expired/ODD", 1)
	add("options_expired", nifty, "1minute", path("ODD", "2026-13-01", "1minute"), 1)
	add("options_expired", nifty, "1minute", path("ODD", "2026-01-45", "1minute"), 1)
	for _, limit := range []int{1, 5} {
		if n := f.listed(u, fmt.Sprint("/data/datasets/expired-options?limit=", limit)); n != limit {
			t.Errorf("limit %d: %d rows", limit, n)
		}
	}
	// A day its month doesn't have is left out too, and takes nothing with it.
	add("options_expired", nifty, "1minute", path("ODD", "2026-02-31", "1minute"), 1)

	list := func(query string) (out []map[string]any) {
		t.Helper()
		status, raw := f.call(u, "GET", "/data/datasets/expired-options"+query, nil)
		if status != 200 || json.Unmarshal(raw, &out) != nil || out == nil {
			t.Fatalf("%s: %d %s", query, status, raw)
		}
		if s := string(raw); strings.Contains(s, "parquet") || strings.Contains(s, "options_expired") || strings.Contains(s, "deadbeef") {
			t.Errorf("a path or hash is in %s", raw)
		}
		return out
	}
	var got []string
	all := list("")
	for _, d := range all {
		got = append(got, fmt.Sprint(d["underlying"], " ", d["expiry"], " ", d["interval"], " ", d["contracts"], " ", d["row_count"]))
	}
	want := []string{"NIFTY 50 2026-02-24 1minute 0 900", "NIFTY 50 2026-02-17 1minute 1 700", "NIFTY 50 2026-02-10 1minute 2 5000", "NIFTY 50 2026-02-10 day 1 12", "NIFTY BANK 2026-02-10 1minute 0 300"}
	if strings.Join(got, "\n") != strings.Join(want, "\n") {
		t.Fatalf("got\n%s\nwant\n%s", strings.Join(got, "\n"), strings.Join(want, "\n"))
	}
	if d := all[1]; len(d) != 9 || fmt.Sprint(d["underlying_id"]) != nifty || d["source"] != "upstox" || d["from"] != "2026-02-03T03:45:00Z" || d["to"] != "2026-02-10T09:59:00Z" {
		t.Errorf("dataset %v", d)
	}
	if fmt.Sprint(all[0]["underlying_id"]) != relisted {
		t.Errorf("dataset %v, want it under %s", all[0], relisted)
	}
	if strings.Contains(f.logs.String(), "ODD") || strings.Contains(f.logs.String(), "2026-02-31") {
		t.Error("a row's contents are in the log")
	}
	// The bars list doesn't count them as the index's own.
	_, raw := f.call(u, "GET", "/data/datasets", nil)
	var bars []map[string]any
	if json.Unmarshal(raw, &bars) != nil || len(bars) != 1 || bars[0]["row_count"] != 240.0 || bars[0]["interval"] != "day" {
		t.Errorf("bars %s", raw)
	}

	for _, q := range []string{"?limit=0", "?limit=1001", "?limit=x"} {
		f.want(u, "GET", "/data/datasets/expired-options"+q, nil, 400, "BAD_REQUEST")
	}
	f.want(gone, "GET", "/data/datasets/expired-options", nil, 403, "FORBIDDEN")
	f.want("", "GET", "/data/datasets/expired-options", nil, 401, "AUTH_UNAUTHENTICATED")
}

// A finished job on a database that has never seen an expired option: an empty list, not null.
func TestExpiredDatasetsEmpty(t *testing.T) {
	f := newDataFixture(t)
	if status, raw := f.call(f.user("asha", "analyst"), "GET", "/data/datasets/expired-options", nil); status != 200 || strings.TrimSpace(string(raw)) != "[]" {
		t.Fatalf("%d %s", status, raw)
	}
}

// A browser that goes away doesn't leave a prepared job behind.
func TestExpiredJobOutlivesTheRequest(t *testing.T) {
	f := newExpiredFixture(t)
	u, acct := f.user("meera", "trader"), f.account("upstox", "UP1", true)
	f.mapUser(acct, u, true)
	ctx, cancel := context.WithCancel(context.Background())
	f.afterPrepare = func(string) { cancel() }
	raw, _ := json.Marshal(expiredRequest(acct))
	r := httptest.NewRequest("POST", "/api/v1"+expiredRoute, strings.NewReader(string(raw))).WithContext(ctx)
	r.Header.Set("Authorization", "Bearer "+f.bearer(u, "trader"))
	f.h.ServeHTTP(httptest.NewRecorder(), r)
	if f.starts.Load() != 1 {
		t.Fatal("the job was prepared but never started")
	}
}
