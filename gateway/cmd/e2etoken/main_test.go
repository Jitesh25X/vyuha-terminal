package main

import (
	"strings"
	"testing"

	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/config"
)

func TestOnlyThrowawayDatabases(t *testing.T) {
	for _, tc := range []struct {
		name string
		env  config.Env
		url  string
		ok   bool
	}{
		{"the e2e database", config.EnvDev, "postgres://u:hunter2@db.test/vyuha_e2e_123?sslmode=disable", true},
		{"the dev database", config.EnvDev, "postgres://u:hunter2@db.test/vyuha?sslmode=disable", false},
		{"a longer name", config.EnvDev, "postgres://u:hunter2@db.test/vyuha_e2e_123_live", false},
		{"a name in a query", config.EnvDev, "postgres://u:hunter2@db.test/vyuha?x=/vyuha_e2e_123", false},
		{"a query that overrides the name", config.EnvDev, "postgres://u:hunter2@db.test/vyuha_e2e_123?dbname=vyuha", false},
		{"another override", config.EnvDev, "postgres://u:hunter2@db.test/vyuha_e2e_123?database=vyuha", false},
		{"a fragment that pgx reads as a query", config.EnvDev, "postgres://u:hunter2@db.test/vyuha_e2e_1#?dbname=vyuha", false},
		{"a keyword DSN", config.EnvDev, "host=db.test dbname=vyuha_e2e_123", false},
		{"no database", config.EnvDev, "", false},
		{"staging", config.EnvStaging, "postgres://u:hunter2@db.test/vyuha_e2e_123", false},
		{"production", config.EnvProd, "postgres://u:hunter2@db.test/vyuha_e2e_123", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			err := throwawayOnly(tc.env, tc.url)
			if (err == nil) != tc.ok {
				t.Fatalf("err = %v, want ok = %v", err, tc.ok)
			}
			if err != nil && strings.Contains(err.Error(), "hunter2") {
				t.Error("the error shows the database password")
			}
		})
	}
}

func TestTokensAreRecognisableDummies(t *testing.T) {
	a, err := dummyToken()
	if err != nil {
		t.Fatal(err)
	}
	b, err := dummyToken()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(a, dummyPrefix) || len(a) != len(dummyPrefix)+32 || a == b {
		t.Errorf("tokens %q and %q", a, b)
	}
}
