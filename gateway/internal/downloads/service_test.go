package downloads

import (
	"log/slog"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	vcrypto "github.com/Jitesh25X/vyuha-terminal/gateway/internal/crypto"
)

// NewService takes the pool itself, so it can't be given a transaction: an audit row written in one wouldn't be
// committed when quant gets the token. This stops compiling if that is loosened.
var _ func(*pgxpool.Pool, *vcrypto.Envelope, Quant, *slog.Logger, func() time.Time) *Service = NewService
