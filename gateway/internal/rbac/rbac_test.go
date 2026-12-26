package rbac

import "testing"

func TestCanBrokerLogin(t *testing.T) {
	trade := &Mapping{CanView: true, CanTrade: true}
	view := &Mapping{CanView: true}
	tests := []struct {
		name string
		role string
		m    *Mapping
		want bool
	}{
		{"admin unmapped", RoleAdmin, nil, true},
		{"trader with can_trade", RoleTrader, trade, true},
		{"trader view only", RoleTrader, view, false},
		{"trader unmapped", RoleTrader, nil, false},
		{"risk manager mapped", RoleRiskManager, trade, false},
		{"analyst mapped", RoleAnalyst, trade, false},
		{"unknown role", "root", trade, false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := CanBrokerLogin(tt.role, tt.m); got != tt.want {
				t.Errorf("CanBrokerLogin(%q, %+v) = %v, want %v", tt.role, tt.m, got, tt.want)
			}
		})
	}
}

func TestCanReceiveMarketData(t *testing.T) {
	tests := []struct {
		name      string
		m         *Mapping
		entitled  bool
		wantAllow bool
	}{
		{"mapped viewer, entitled account", &Mapping{CanView: true}, true, true},
		{"mapped viewer, account without entitlement", &Mapping{CanView: true}, false, false},
		{"mapping without can_view", &Mapping{CanTrade: true}, true, false},
		{"not mapped", nil, true, false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := CanReceiveMarketData(tt.m, tt.entitled); got != tt.wantAllow {
				t.Errorf("got %v, want %v", got, tt.wantAllow)
			}
		})
	}
}

func TestSeesAllAccounts(t *testing.T) {
	for role, want := range map[string]bool{RoleAdmin: true, RoleRiskManager: true, RoleTrader: false, RoleAnalyst: false} {
		if got := SeesAllAccounts(role); got != want {
			t.Errorf("SeesAllAccounts(%q) = %v, want %v", role, got, want)
		}
	}
}

func TestCanStartDownload(t *testing.T) {
	view := &Mapping{CanView: true}
	tests := []struct {
		name     string
		role     string
		m        *Mapping
		entitled bool
		want     bool
	}{
		{"analyst mapped", RoleAnalyst, view, true, true},
		{"trader mapped", RoleTrader, view, true, true},
		{"risk manager mapped", RoleRiskManager, view, true, true},
		{"admin mapped", RoleAdmin, view, true, true},
		{"admin unmapped", RoleAdmin, nil, true, false},
		{"risk manager unmapped", RoleRiskManager, nil, true, false},
		{"analyst unmapped", RoleAnalyst, nil, true, false},
		{"mapping without can_view", RoleTrader, &Mapping{CanTrade: true}, true, false},
		{"account not entitled", RoleTrader, view, false, false},
		{"admin, account not entitled", RoleAdmin, view, false, false},
		{"unknown role", "root", view, true, false},
		{"no role", "", view, true, false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := CanStartDownload(tt.role, tt.m, tt.entitled); got != tt.want {
				t.Errorf("CanStartDownload(%q, %+v, %v) = %v, want %v", tt.role, tt.m, tt.entitled, got, tt.want)
			}
		})
	}
}

func TestCanViewAndCancelDownload(t *testing.T) {
	view, blind := &Mapping{CanView: true}, &Mapping{CanTrade: true}
	tests := []struct {
		name       string
		role       string
		m          *Mapping
		requester  bool
		wantView   bool
		wantCancel bool
	}{
		{"admin unmapped", RoleAdmin, nil, false, true, true},
		{"risk manager unmapped", RoleRiskManager, nil, false, true, true},
		{"trader mapped, own job", RoleTrader, view, true, true, true},
		{"trader mapped, another's job", RoleTrader, view, false, true, false},
		{"analyst mapped, own job", RoleAnalyst, view, true, true, true},
		{"analyst mapped, another's job", RoleAnalyst, view, false, true, false},
		{"requester no longer mapped", RoleTrader, nil, true, false, false},
		{"requester without can_view", RoleTrader, blind, true, false, false},
		{"stranger", RoleAnalyst, nil, false, false, false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := CanViewDownload(tt.role, tt.m); got != tt.wantView {
				t.Errorf("CanViewDownload = %v, want %v", got, tt.wantView)
			}
			if got := CanCancelDownload(tt.role, tt.m, tt.requester); got != tt.wantCancel {
				t.Errorf("CanCancelDownload = %v, want %v", got, tt.wantCancel)
			}
		})
	}
}
