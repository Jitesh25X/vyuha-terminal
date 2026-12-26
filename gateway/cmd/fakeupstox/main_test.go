package main

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestCandles(t *testing.T) {
	const path = "/v3/historical-candle/NSE_EQ%7CINE002A01018/"
	for _, tc := range []struct {
		name, path, token string
		status, bars      int
	}{
		{"three bars a weekday", path + "minutes/1/2024-01-08/2024-01-05", "right", http.StatusOK, 6}, // Friday to Monday
		{"one day bar", path + "days/1/2024-01-08/2024-01-05", "right", http.StatusOK, 2},
		{"a weekend", path + "days/1/2024-01-07/2024-01-06", "right", http.StatusOK, 0},
		{"a wrong token", path + "days/1/2024-01-08/2024-01-05", "wrong", http.StatusUnauthorized, 0},
		{"an interval it lacks", path + "minutes/5/2024-01-08/2024-01-05", "right", http.StatusBadRequest, 0},
		{"a bad date", path + "days/1/2024-01-08/yesterday", "right", http.StatusBadRequest, 0},
		{"an order call", "/v2/order/place", "right", http.StatusNotFound, 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			r := httptest.NewRequest(http.MethodGet, tc.path, nil)
			r.Header.Set("Authorization", "Bearer "+tc.token)
			w := httptest.NewRecorder()
			newFake("right").routes().ServeHTTP(w, r)
			if got := strings.Count(w.Body.String(), "+05:30"); w.Code != tc.status || got != tc.bars {
				t.Errorf("status %d with %d bars, want %d with %d", w.Code, got, tc.status, tc.bars)
			}
		})
	}
}
