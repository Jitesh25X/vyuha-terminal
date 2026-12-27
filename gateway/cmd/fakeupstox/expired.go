package main

import (
	"fmt"
	"net/http"
	"time"
)

// The expired options of one index, as Upstox documents them (URLs in quant/src/vyuha_quant/data/limits.py). Dates are
// fixed, so the tests can name them. Four strikes, call and put, for each expiry, with what a download has to cope with:
// the oldest expiry has no bars before its firstDay, no contract traded on missingDay, and untradedStrike's put never did.
const (
	expiredIndex   = "NSE_INDEX|Nifty 50"
	missingDay     = "2024-08-13"
	untradedStrike = 24200
)

// expiryDays is each listed expiry and the first day its contracts have bars. Anything older isn't listed.
var expiryDays = []struct{ expiry, firstDay string }{
	{"2024-08-08", "2024-08-05"},
	{"2024-08-14", "2024-08-01"},
	{"2024-08-22", "2024-08-01"},
	{"2024-08-29", "2024-08-01"},
}

type contract struct {
	key, expiry, firstDay, side string
	strike                      int
}

func contractsOf(expiry string) []contract {
	var out []contract
	for i, e := range expiryDays {
		if e.expiry != expiry {
			continue
		}
		for n, strike := range []int{24000, 24100, 24200, 24300} {
			for s, side := range []string{"CE", "PE"} {
				key := fmt.Sprintf("NSE_FO|%d|%s", 50000+100*i+2*n+s, expiry)
				out = append(out, contract{key: key, expiry: expiry, firstDay: e.firstDay, side: side, strike: strike})
			}
		}
	}
	return out
}

func expiries(w http.ResponseWriter, r *http.Request) {
	if r.URL.Query().Get("instrument_key") != expiredIndex {
		badRequest(w)
		return
	}
	days := make([]string, len(expiryDays))
	for i, e := range expiryDays {
		days[i] = e.expiry
	}
	reply(w, http.StatusOK, map[string]any{"status": "success", "data": days})
}

func contracts(w http.ResponseWriter, r *http.Request) {
	list := contractsOf(r.URL.Query().Get("expiry_date"))
	if r.URL.Query().Get("instrument_key") != expiredIndex || list == nil {
		badRequest(w)
		return
	}
	rows := make([]map[string]any, len(list))
	for i, c := range list {
		rows[i] = map[string]any{
			"instrument_key": c.key, "trading_symbol": fmt.Sprintf("NIFTY %d %s %s", c.strike, c.side, c.expiry), "expiry": c.expiry,
			"strike_price": c.strike, "instrument_type": c.side, "lot_size": 25, "tick_size": 5, "freeze_quantity": 1800,
			"underlying_key": expiredIndex, "underlying_symbol": "NIFTY", "weekly": true,
		}
	}
	reply(w, http.StatusOK, map[string]any{"status": "success", "data": rows})
}

func (f *fake) expiredCandles(w http.ResponseWriter, r *http.Request) {
	times := map[string][]string{"1minute": minuteTimes, "day": dayTimes}[r.PathValue("interval")]
	for _, e := range expiryDays {
		for _, c := range contractsOf(e.expiry) {
			if c.key == r.PathValue("key") {
				f.serveBars(w, r, times, c.traded)
				return
			}
		}
	}
	badRequest(w)
}

func (c contract) traded(day time.Time) bool {
	d := day.Format(time.DateOnly) // these compare in date order
	return d >= c.firstDay && d <= c.expiry && d != missingDay && (c.strike != untradedStrike || c.side != "PE")
}
