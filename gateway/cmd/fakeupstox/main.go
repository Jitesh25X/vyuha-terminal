// Command fakeupstox stands in for Upstox's V3 historical candle API and its expired-instruments API (expired.go) in
// the e2e tests (scripts/e2e.sh, e2e/*downloads.spec.ts, e2e/panel-expired.spec.ts). It serves bars like FakeUpstox in
// quant/tests/test_download_integration.py: three a weekday for 1minute, one for day, newest first. It has no order
// endpoints. Loopback only; never deployed.
package main

import (
	"bufio"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"net/netip"
	"os"
	"strconv"
	"strings"
	"sync/atomic"
	"time"
)

const maxDelay = 10 * time.Second

type fake struct {
	bearer   []byte       // the only Authorization accepted
	delay    atomic.Int64 // ns added to every answer that needs the token
	requests atomic.Int64 // candle requests with the right token
	refused  atomic.Int64 // requests of any kind with a wrong one
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "fakeupstox:", err)
		os.Exit(1)
	}
}

func run() error {
	addr := flag.String("addr", "127.0.0.1:18092", "loopback listen address")
	flag.Parse()
	if ap, err := netip.ParseAddrPort(*addr); err != nil || !ap.Addr().IsLoopback() {
		return errors.New("-addr must be a loopback ip:port")
	}
	token, err := bufio.NewReader(os.Stdin).ReadString('\n') // on stdin, like every token here
	if err != nil || strings.TrimSpace(token) == "" {
		return errors.New("the token to expect must be a line on stdin")
	}
	ln, err := net.Listen("tcp", *addr) //nolint:noctx // lives as long as the process
	if err != nil {
		return err
	}
	slog.Info("fakeupstox listening", "addr", *addr)
	srv := &http.Server{Handler: newFake(strings.TrimSpace(token)).routes(), ReadHeaderTimeout: 5 * time.Second}
	return srv.Serve(ln)
}

func newFake(token string) *fake { return &fake{bearer: []byte("Bearer " + token)} }

func (f *fake) routes() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /v3/historical-candle/{key}/{unit}/{value}/{to}/{from}", f.withToken(f.candles))
	mux.HandleFunc("GET /v2/expired-instruments/expiries", f.withToken(expiries))
	mux.HandleFunc("GET /v2/expired-instruments/option/contract", f.withToken(contracts))
	mux.HandleFunc("GET /v2/expired-instruments/historical-candle/{key}/{interval}/{to}/{from}", f.withToken(f.expiredCandles))
	mux.HandleFunc("GET /stats", func(w http.ResponseWriter, _ *http.Request) {
		reply(w, http.StatusOK, map[string]int64{"requests": f.requests.Load(), "refused": f.refused.Load()})
	})
	mux.HandleFunc("POST /delay", func(w http.ResponseWriter, r *http.Request) {
		ms, err := strconv.Atoi(r.URL.Query().Get("ms"))
		d := time.Duration(ms) * time.Millisecond
		if err != nil || d < 0 || d > maxDelay {
			reply(w, http.StatusBadRequest, map[string]string{"status": "error"})
			return
		}
		f.delay.Store(int64(d))
		w.WriteHeader(http.StatusNoContent)
	})
	return mux
}

// withToken refuses any other token, and answers after the delay.
func (f *fake) withToken(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if subtle.ConstantTimeCompare([]byte(r.Header.Get("Authorization")), f.bearer) != 1 {
			f.refused.Add(1)
			reply(w, http.StatusUnauthorized, map[string]string{"status": "error"})
			return
		}
		select {
		case <-time.After(time.Duration(f.delay.Load())):
		case <-r.Context().Done():
			return
		}
		next(w, r)
	}
}

var (
	minuteTimes = []string{"15:29", "12:00", "09:15"}
	dayTimes    = []string{"00:00"}
)

func (f *fake) candles(w http.ResponseWriter, r *http.Request) {
	times := map[string][]string{"minutes/1": minuteTimes, "days/1": dayTimes}[r.PathValue("unit")+"/"+r.PathValue("value")]
	f.serveBars(w, r, times, func(time.Time) bool { return true })
}

// serveBars answers for the path's dates: bars at these times on every weekday that traded.
func (f *fake) serveBars(w http.ResponseWriter, r *http.Request, times []string, traded func(day time.Time) bool) {
	f.requests.Add(1)
	from, err1 := time.Parse(time.DateOnly, r.PathValue("from"))
	to, err2 := time.Parse(time.DateOnly, r.PathValue("to"))
	if err1 != nil || err2 != nil || times == nil {
		badRequest(w)
		return
	}
	bars := [][]any{}
	for d := to; !d.Before(from); d = d.AddDate(0, 0, -1) {
		if d.Weekday() == time.Saturday || d.Weekday() == time.Sunday || !traded(d) {
			continue
		}
		for _, t := range times {
			bars = append(bars, []any{d.Format(time.DateOnly) + "T" + t + ":00+05:30", 100.05, 101.1, 99.95, 100.1, 10, 0})
		}
	}
	reply(w, http.StatusOK, map[string]any{"status": "success", "data": map[string]any{"candles": bars}})
}

func badRequest(w http.ResponseWriter) {
	reply(w, http.StatusBadRequest, map[string]string{"status": "error"})
}

func reply(w http.ResponseWriter, status int, body any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(body)
}
