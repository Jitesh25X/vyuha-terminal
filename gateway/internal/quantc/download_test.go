package quantc

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

const (
	testJob   = "5f0c8a52-6a55-4f0e-9d0e-2f6f0c1f7a11"
	testToken = "eyJ-SECRET-TOKEN.abc_123"
	planJSON  = `{"job_id":"` + testJob + `","chunks":3,"total":5,"done":2,"estimated_minutes":0.1,"from":"2026-01-01","to":"2026-02-01"}`
)

func answer(status int, body string) http.HandlerFunc {
	return func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(status)
		_, _ = io.WriteString(w, body)
	}
}

func TestDownloadRoundTrip(t *testing.T) {
	var prepare, start map[string]any
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost || r.Header.Get("X-Vyuha-Internal") != "1" || r.Header.Get("Content-Type") != "application/json" {
			w.WriteHeader(http.StatusForbidden)
			return
		}
		switch r.URL.Path {
		case "/internal/download/jobs":
			_ = json.NewDecoder(r.Body).Decode(&prepare)
			_, _ = io.WriteString(w, planJSON)
		case "/internal/download/jobs/" + testJob + "/start":
			_ = json.NewDecoder(r.Body).Decode(&start)
			w.WriteHeader(http.StatusAccepted)
			_, _ = io.WriteString(w, `{"job_id":"`+testJob+`"}`)
		default:
			w.WriteHeader(http.StatusNotFound)
		}
	}))
	defer srv.Close()
	c := New(srv.URL)
	plan, err := c.PrepareDownload(context.Background(), &DownloadRequest{
		AccountID: "a", Username: "meera", InstrumentIDs: []int64{1, 2}, Interval: "day", From: "2026-01-01",
	})
	if err != nil {
		t.Fatal(err)
	}
	if plan.JobID != testJob || plan.Chunks != 3 || plan.Total != 5 || plan.Done != 2 || plan.EstimatedMinutes == nil || *plan.EstimatedMinutes != 0.1 ||
		plan.To.Format(time.DateOnly) != "2026-02-01" {
		t.Fatalf("plan %+v", plan)
	}
	if to, present := prepare["to"]; !present || to != nil || prepare["username"] != "meera" || prepare["from"] != "2026-01-01" {
		t.Fatalf("prepare body %v", prepare)
	}
	token := []byte(testToken)
	if err := c.StartDownload(context.Background(), plan.JobID, token); err != nil {
		t.Fatal(err)
	}
	if len(start) != 1 || start["token"] != testToken {
		t.Fatalf("start body %v", start)
	}
	if string(token) != testToken {
		t.Fatal("the caller's token is the caller's to zero")
	}
}

func TestPrepareExpired(t *testing.T) {
	var path, body string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		raw, _ := io.ReadAll(r.Body)
		path, body = r.Method+" "+r.URL.Path+" "+r.Header.Get("X-Vyuha-Internal"), string(raw)
		_, _ = io.WriteString(w, `{"job_id":"`+testJob+`","chunks":0,"total":0,"done":4,"estimated_minutes":null,"from":"2026-01-01","to":"2026-02-01"}`)
	}))
	defer srv.Close()
	plan, err := New(srv.URL).PrepareExpired(context.Background(), &ExpiredRequest{
		AccountID: "a", Username: "meera", UnderlyingID: 51, Interval: "day", ExpiryFrom: "2026-01-01", DaysBeforeExpiry: 0,
	})
	if err != nil {
		t.Fatal(err)
	}
	// Not 0 minutes: not known.
	if plan.JobID != testJob || plan.Total != 0 || plan.Done != 4 || plan.EstimatedMinutes != nil || plan.To.Format(time.DateOnly) != "2026-02-01" {
		t.Fatalf("plan %+v", plan)
	}
	// The days are sent even when 0, or quant would use its own default. What else isn't set isn't sent.
	if path != "POST /internal/download/expired-jobs 1" || body != `{"account_id":"a","username":"meera","underlying_id":51,"interval":"day","expiry_from":"2026-01-01","days_before_expiry":0}` {
		t.Fatalf("%s %s", path, body)
	}

	busy := httptest.NewServer(answer(http.StatusConflict, `{"code":"DOWNLOAD_ALREADY_RUNNING","job_id":"`+testJob+`"}`))
	defer busy.Close()
	var refused *RefusedError
	if _, err := New(busy.URL).PrepareExpired(context.Background(), &ExpiredRequest{}); !errors.As(err, &refused) || refused.JobID != testJob {
		t.Fatalf("err = %v", err)
	}
	if _, err := New("http://10.0.0.5:8090").PrepareExpired(context.Background(), &ExpiredRequest{}); !errors.Is(err, ErrNotLoopback) {
		t.Fatalf("err = %v", err)
	}
}

func TestDownloadRefusals(t *testing.T) {
	const secretish = "quant said " + testToken
	for _, tt := range []struct {
		name       string
		start      bool
		status     int
		body       string
		wantCode   string // "" = not a RefusedError
		wantDetail string
	}{
		{"prepare: busy", false, 409, `{"code":"DOWNLOAD_ALREADY_RUNNING","detail":"x"}`, CodeAlreadyRunning, "x"},
		{"prepare: spec", false, 422, `{"code":"DOWNLOAD_SPEC_INVALID","detail":"not in\n the master"}`, CodeSpecInvalid, "not in the master"},
		{"prepare: account", false, 422, `{"code":"DOWNLOAD_ACCOUNT_NOT_USABLE"}`, CodeAccountNotUsable, ""},
		{"prepare: ip", false, 422, `{"code":"STATIC_IP_NOT_ON_HOST"}`, CodeStaticIP, ""},
		{"prepare: unknown code", false, 422, `{"code":"SOMETHING_NEW","detail":"internal text"}`, "", ""},
		{"prepare: known code, wrong status", false, 500, `{"code":"DOWNLOAD_SPEC_INVALID","detail":"internal text"}`, "", ""},
		{"prepare: a start-only code", false, 409, `{"code":"DOWNLOAD_JOB_NOT_QUEUED"}`, "", ""},
		{"prepare: not json", false, 502, `<html>internal text`, "", ""},
		{"prepare: accepted is not ok", false, 202, planJSON, "", ""},
		{"prepare: ok without a job", false, 200, `{}`, "", ""},
		{"prepare: a job id that isn't one", false, 200, strings.Replace(planJSON, testJob, "../../x", 1), "", ""},
		{"start: busy", true, 409, `{"code":"DOWNLOAD_ALREADY_RUNNING","detail":"` + secretish + `"}`, CodeAlreadyRunning, ""},
		{"start: not queued", true, 409, `{"code":"DOWNLOAD_JOB_NOT_QUEUED","detail":"` + secretish + `"}`, CodeJobNotQueued, ""},
		{"start: unknown job", true, 404, `{"code":"NOT_FOUND","detail":"` + secretish + `"}`, "", ""},
		{"start: echoes its input", true, 422, `{"detail":[{"input":"` + testToken + `"}]}`, "", ""},
		{"start: echoes it as a code", true, 409, `{"code":"` + testToken + `"}`, "", ""},
		{"start: ok is not accepted", true, 200, `{}`, "", ""},
	} {
		t.Run(tt.name, func(t *testing.T) {
			srv := httptest.NewServer(answer(tt.status, tt.body))
			defer srv.Close()
			var err error
			if tt.start {
				err = New(srv.URL).StartDownload(context.Background(), testJob, []byte(testToken))
			} else {
				_, err = New(srv.URL).PrepareDownload(context.Background(), &DownloadRequest{})
			}
			if err == nil {
				t.Fatal("no error")
			}
			if strings.Contains(err.Error(), "SECRET") || strings.Contains(err.Error(), "internal text") {
				t.Fatalf("error carries quant's text: %v", err)
			}
			var refused *RefusedError
			if errors.As(err, &refused) != (tt.wantCode != "") {
				t.Fatalf("err = %v", err)
			}
			if refused != nil && (refused.Code != tt.wantCode || refused.Detail != tt.wantDetail) {
				t.Fatalf("refused %+v", refused)
			}
		})
	}
}

// Quant names the job its child holds, on either call; anything that isn't a job id is dropped.
func TestDownloadBusyNamesTheJob(t *testing.T) {
	for body, want := range map[string]string{
		`{"code":"DOWNLOAD_ALREADY_RUNNING","job_id":"` + strings.ToUpper(testJob) + `"}`: testJob,
		`{"code":"DOWNLOAD_ALREADY_RUNNING"}`:                                             "",
		`{"code":"DOWNLOAD_ALREADY_RUNNING","job_id":null}`:                               "",
		`{"code":"DOWNLOAD_ALREADY_RUNNING","job_id":"` + testToken + `"}`:                "",
	} {
		srv := httptest.NewServer(answer(http.StatusConflict, body))
		_, perr := New(srv.URL).PrepareDownload(context.Background(), &DownloadRequest{})
		serr := New(srv.URL).StartDownload(context.Background(), testJob, []byte(testToken))
		srv.Close()
		for _, err := range []error{perr, serr} {
			var refused *RefusedError
			if !errors.As(err, &refused) || refused.Code != CodeAlreadyRunning || refused.JobID != want {
				t.Errorf("%s: %+v, want job %q", body, err, want)
			}
		}
	}
}

// 202 means the job has started, whatever becomes of the body.
func TestStartDownloadAcceptedWithABrokenBody(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Length", "100")
		w.WriteHeader(http.StatusAccepted)
		_, _ = io.WriteString(w, `{"job`)
	}))
	defer srv.Close()
	if err := New(srv.URL).StartDownload(context.Background(), testJob, []byte(testToken)); err != nil {
		t.Fatalf("err = %v", err)
	}
}

// A 307 or 308 would send the same body to wherever it points.
func TestDownloadFollowsNoRedirect(t *testing.T) {
	var reached atomic.Int32
	other := httptest.NewServer(http.HandlerFunc(func(http.ResponseWriter, *http.Request) { reached.Add(1) }))
	defer other.Close()
	for _, status := range []int{302, 307, 308} {
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			_, _ = io.Copy(io.Discard, r.Body)
			http.Redirect(w, r, other.URL, status)
		}))
		if err := New(srv.URL).StartDownload(context.Background(), testJob, []byte(testToken)); err == nil {
			t.Errorf("%d: no error", status)
		}
		srv.Close()
	}
	if reached.Load() != 0 {
		t.Fatal("a redirect was followed")
	}
}

func TestDownloadIgnoresTheProxyEnvironment(t *testing.T) {
	if tr := New("http://127.0.0.1:1").download.Transport.(*http.Transport); tr.Proxy != nil {
		t.Fatal("the token could go through HTTP_PROXY")
	}
}

func TestCheckDownloadTarget(t *testing.T) {
	for base, ok := range map[string]bool{
		"http://127.0.0.1:8090":         true,
		"http://127.0.0.1:8090/":        true,
		"http://127.9.9.9:8090":         true,
		"http://[::1]:8090":             true,
		"http://localhost:8090":         true,
		"http://LOCALHOST:8090":         true,
		"https://127.0.0.1:8090":        false,
		"http://10.0.0.5:8090":          false,
		"http://0.0.0.0:8090":           false,
		"http://quant:8090":             false,
		"http://localhost.evil.example": false,
		"http://127.0.0.1.evil.example": false,
		"http://127.0.0.1@evil.example": false,
		"http://u:p@127.0.0.1:8090":     false,
		"http://127.0.0.1:8090/x":       false,
		"http://[::ffff:127.0.0.1]:80":  false,
		"http://2130706433:8090":        false,
		"":                              false,
		"://":                           false,
	} {
		if err := New(base).CheckDownloadTarget(); (err == nil) != ok {
			t.Errorf("%q: %v, want ok=%v", base, err, ok)
		}
	}
	for _, base := range []string{"http://10.0.0.5:8090", "http://quant:8090"} {
		c := New(base)
		if err := c.StartDownload(context.Background(), testJob, []byte(testToken)); !errors.Is(err, ErrNotLoopback) {
			t.Errorf("%s: start: %v", base, err)
		}
		if _, err := c.PrepareDownload(context.Background(), &DownloadRequest{}); !errors.Is(err, ErrNotLoopback) {
			t.Errorf("%s: prepare: %v", base, err)
		}
	}
	// The dialler checks for itself too.
	if _, err := dialLoopback(context.Background(), "tcp", "10.0.0.5:80"); !errors.Is(err, ErrNotLoopback) {
		t.Errorf("dial: %v", err)
	}
}

func TestLocalhostIsDialledOnLoopback(t *testing.T) {
	srv := httptest.NewServer(answer(http.StatusAccepted, `{}`)) // on 127.0.0.1
	defer srv.Close()
	_, port, _ := net.SplitHostPort(srv.Listener.Addr().String())
	if err := New("http://localhost:"+port).StartDownload(context.Background(), testJob, []byte(testToken)); err != nil {
		t.Fatal(err)
	}
}

func TestStartDownloadChecksTheTokenItSends(t *testing.T) {
	var calls atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		calls.Add(1)
		w.WriteHeader(http.StatusAccepted)
	}))
	defer srv.Close()
	for name, token := range map[string]string{
		"empty": "", "too long": strings.Repeat("a", maxToken+1), "newline": "SECRET\n", "space": "SEC RET", "quote": `SECRET"`,
		"backslash": `SECRET\`, "not ascii": "SECRETé", "nul": "SECRET\x00",
	} {
		err := New(srv.URL).StartDownload(context.Background(), testJob, []byte(token))
		if err == nil || strings.Contains(err.Error(), "SEC") {
			t.Errorf("%s: %v", name, err)
		}
	}
	if err := New(srv.URL).StartDownload(context.Background(), "../../x", []byte(testToken)); err == nil {
		t.Error("bad job id accepted")
	}
	if calls.Load() != 0 {
		t.Fatalf("%d requests sent", calls.Load())
	}
}

func TestTokenBodyIsZeroed(t *testing.T) {
	b, err := newTokenBody([]byte(testToken))
	if err != nil {
		t.Fatal(err)
	}
	p := make([]byte, 12)
	if n, err := b.Read(p); n != 12 || err != nil {
		t.Fatal(n, err)
	}
	b.wipe()
	for _, c := range b.buf {
		if c != 0 {
			t.Fatalf("left behind: %q", b.buf)
		}
	}
	if n, err := b.Read(p); n != 0 || err == nil || errors.Is(err, io.EOF) {
		t.Fatalf("read after the wipe: %d, %v", n, err)
	}
}

// The transport can still be reading the body when Do returns; run with -race.
func TestStartDownloadGivesUpOnASilentServer(t *testing.T) {
	release := make(chan struct{})
	srv := httptest.NewServer(http.HandlerFunc(func(http.ResponseWriter, *http.Request) { <-release }))
	defer srv.Close()
	defer close(release)
	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	err := New(srv.URL).StartDownload(ctx, testJob, []byte(testToken))
	if !errors.Is(err, context.DeadlineExceeded) || strings.Contains(err.Error(), "SECRET") {
		t.Fatalf("err = %v", err)
	}
}

// A broken server that sends our own request back: net/http would quote it.
func TestTransportErrorsQuoteNothing(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() {
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		_, _ = conn.Read(make([]byte, 1))
		_, _ = io.WriteString(conn, testToken+"\r\n\r\n")
	}()
	err = New("http://"+ln.Addr().String()).StartDownload(context.Background(), testJob, []byte(testToken))
	if err == nil || strings.Contains(err.Error(), "SECRET") {
		t.Fatalf("err = %v", err)
	}
}
