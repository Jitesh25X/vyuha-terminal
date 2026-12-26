// Command e2etoken gives an Upstox account in a throwaway e2e database a live, sealed access token, as the daily
// broker login would (scripts/e2e.sh). It can't plant a real token: it takes none, makes up its own dummy, and refuses
// any database not named like scripts/e2e.sh names one. It only seals; it never opens a secret. Never deployed.
package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"net/url"
	"os"
	"regexp"
	"strings"
	"time"

	"github.com/jackc/pgx/v5/pgtype"
	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/config"
	vcrypto "github.com/Jitesh25X/vyuha-terminal/gateway/internal/crypto"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/store"
)

const (
	dummyPrefix = "e2e-dummy-"
	lifetime    = 6 * time.Hour
)

var e2eDatabase = regexp.MustCompile(`^vyuha_e2e_[0-9]+$`)

func main() {
	client := flag.String("client-code", "", "client code of the Upstox account")
	flag.Parse()
	token, err := run(*client)
	if err != nil {
		fmt.Fprintln(os.Stderr, "e2etoken:", err)
		os.Exit(1)
	}
	fmt.Println(token) // for the fake broker to expect and the test to look for
}

func run(client string) (string, error) {
	cfg, err := config.Load(os.Getenv)
	if err != nil {
		return "", err
	}
	if err := throwawayOnly(cfg.Env, cfg.PostgresURL); err != nil {
		return "", err
	}
	env, err := vcrypto.NewEnvelope(cfg.MasterKey)
	if err != nil {
		return "", err
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	pool, err := store.NewPool(ctx, cfg.PostgresURL)
	if err != nil {
		return "", err
	}
	defer pool.Close()
	q := store.New(pool)
	id, err := q.FindBrokerAccount(ctx, store.FindBrokerAccountParams{Broker: store.BrokerKindUpstox, ClientCode: client})
	if err != nil {
		return "", fmt.Errorf("upstox account %q: %w", client, err)
	}
	token, err := dummyToken()
	if err != nil {
		return "", err
	}
	// The same associated data as brokers.Service.complete: the gateway can't open it otherwise, and the e2e fails.
	sealed, err := env.Seal([]byte(token), []byte("broker_account.access_token_enc:"+id.String()))
	if err != nil {
		return "", err
	}
	return token, q.StoreBrokerAccessToken(ctx, store.StoreBrokerAccessTokenParams{
		ID: id, AccessTokenEnc: sealed, Status: store.AccountStatusConnected,
		TokenExpiresAt: pgtype.Timestamptz{Time: time.Now().Add(lifetime), Valid: true},
	})
}

// throwawayOnly refuses every database but the one scripts/e2e.sh creates and drops. The error never holds the URL.
func throwawayOnly(env config.Env, postgresURL string) error {
	refused := errors.New("only for the throwaway database of scripts/e2e.sh")
	u, err := url.Parse(postgresURL)
	if env != config.EnvDev || err != nil || !e2eDatabase.MatchString(strings.TrimPrefix(u.Path, "/")) || u.Query().Has("dbname") || u.Query().Has("database") {
		return refused
	}
	// What counts is the database pgx will use, and it reads some URLs differently from net/url. This is the parser
	// store.NewPool uses; it connects to nothing.
	cfg, err := pgxpool.ParseConfig(postgresURL)
	if err != nil || !e2eDatabase.MatchString(cfg.ConnConfig.Database) {
		return refused
	}
	return nil
}

func dummyToken() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	return dummyPrefix + hex.EncodeToString(b[:]), nil
}
