package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"slices"
	"strings"
	"testing"
)

func get(t *testing.T, f *fake, path, token string) (int, string) {
	t.Helper()
	r := httptest.NewRequest(http.MethodGet, path, nil)
	r.Header.Set("Authorization", "Bearer "+token)
	w := httptest.NewRecorder()
	f.routes().ServeHTTP(w, r)
	return w.Code, w.Body.String()
}

func TestExpired(t *testing.T) {
	const (
		lists = "/v2/expired-instruments/"
		index = "?instrument_key=NSE_INDEX%7CNifty%2050"
		list  = lists + "option/contract" + index + "&expiry_date="
	)
	f := newFake("right")
	if status, body := get(t, f, lists+"expiries"+index, "right"); status != http.StatusOK || !strings.Contains(body, `["2024-08-08","2024-08-14","2024-08-22","2024-08-29"]`) {
		t.Fatalf("expiries: %d %s", status, body)
	}
	keys := func(expiry string) map[string]string { // by strike and side
		status, body := get(t, f, list+expiry, "right")
		var got struct {
			Data []struct {
				Key    string      `json:"instrument_key"`
				Expiry string      `json:"expiry"`
				Strike json.Number `json:"strike_price"`
				Side   string      `json:"instrument_type"`
			} `json:"data"`
		}
		if err := json.Unmarshal([]byte(body), &got); status != http.StatusOK || err != nil {
			t.Fatalf("contracts: %d %s", status, body)
		}
		out := map[string]string{}
		for _, c := range got.Data {
			if c.Expiry != expiry {
				t.Errorf("contract %+v listed for %s", c, expiry)
			}
			out[c.Strike.String()+c.Side] = c.Key
		}
		return out
	}
	first, second := keys("2024-08-08"), keys("2024-08-14")
	if len(first) != 8 || len(second) != 8 {
		t.Fatalf("%d and %d contracts", len(first), len(second))
	}
	seen := map[string]bool{}
	for _, m := range []map[string]string{first, second} {
		for _, k := range m {
			if seen[k] {
				t.Errorf("key %s twice", k)
			}
			seen[k] = true
		}
	}
	candles := func(key, interval, to, from string) string {
		return lists + "historical-candle/" + url.PathEscape(key) + "/" + interval + "/" + to + "/" + from
	}
	for _, tc := range []struct {
		name, path   string
		status, bars int
	}{
		{"nothing before the first day", candles(first["24100CE"], "1minute", "2024-08-08", "2024-08-01"), http.StatusOK, 12},
		{"nor on the missing day", candles(second["24100PE"], "day", "2024-08-14", "2024-08-07"), http.StatusOK, 5},
		{"nor after the expiry", candles(first["24100CE"], "day", "2024-08-30", "2024-08-08"), http.StatusOK, 1},
		{"an untraded strike", candles(first["24200PE"], "1minute", "2024-08-08", "2024-08-01"), http.StatusOK, 0},
		{"its call", candles(first["24200CE"], "1minute", "2024-08-08", "2024-08-01"), http.StatusOK, 12},
		{"an unknown contract", candles("NSE_FO|1", "day", "2024-08-08", "2024-08-01"), http.StatusBadRequest, 0},
		{"an interval it lacks", candles(first["24100CE"], "5minute", "2024-08-08", "2024-08-01"), http.StatusBadRequest, 0},
		{"an expiry it doesn't list", list + "2024-08-01", http.StatusBadRequest, 0},
		{"another index", lists + "expiries?instrument_key=NSE_INDEX%7CNifty%20Bank", http.StatusBadRequest, 0},
	} {
		status, body := get(t, f, tc.path, "right")
		if got := strings.Count(body, "+05:30"); status != tc.status || got != tc.bars {
			t.Errorf("%s: status %d with %d bars, want %d with %d", tc.name, status, got, tc.status, tc.bars)
		}
	}
	asked := f.requests.Load()
	paths := []string{lists + "expiries" + index, list + "2024-08-08", candles(first["24100CE"], "day", "2024-08-08", "2024-08-01")}
	if slices.ContainsFunc(paths, func(p string) bool { status, _ := get(t, f, p, "wrong"); return status != http.StatusUnauthorized }) {
		t.Error("a wrong token was accepted")
	}
	if f.refused.Load() != 3 || f.requests.Load() != asked {
		t.Errorf("%d refused, %d counted", f.refused.Load(), f.requests.Load()-asked)
	}
}
