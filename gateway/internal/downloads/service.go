// Package downloads runs the gateway's side of historical downloads (F-RS-1, API.md §5): who may start, see and
// cancel a job, and handing the account's access token to quant, which does the work. The token is decrypted only
// once quant has accepted and recorded the job, goes to quant over loopback HTTP, and is kept nowhere.
package downloads

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"math/big"
	"net/netip"
	"strings"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgtype"
	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/audit"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/brokers"
	vcrypto "github.com/Jitesh25X/vyuha-terminal/gateway/internal/crypto"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/quantc"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/rbac"
	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/store"
)

const (
	// readTimeout bounds the reads behind one request.
	readTimeout = time.Second
	// writeTimeout bounds a write. The downloader holds the job's row for the length of its own transaction, and
	// audit rows are written one at a time.
	writeTimeout = 5 * time.Second
	// MaxInstruments bounds one job.
	MaxInstruments = 500

	// defaultDaysBeforeExpiry is what a request without the field gets. Quant is always sent a value, so its own
	// default never applies, and the audit log has what was asked for.
	defaultDaysBeforeExpiry = 7

	entity       = "download_job"
	tokenPurpose = "historical_download"
)

// Codes of a Refusal.
const (
	CodeAlreadyRunning      = quantc.CodeAlreadyRunning
	CodeSpecInvalid         = quantc.CodeSpecInvalid
	CodeAccountNotUsable    = quantc.CodeAccountNotUsable
	CodeStaticIP            = quantc.CodeStaticIP
	CodeJobFinished         = "DOWNLOAD_JOB_FINISHED"
	CodeExpiredNotSupported = "EXPIRED_NOT_SUPPORTED"
	CodeLoginRequired       = "BROKER_LOGIN_REQUIRED"
	CodeQuantUnavailable    = "QUANT_UNAVAILABLE"

	// KindBars and KindExpiredOptions are the kinds of job. A row without one is from before kinds: bars.
	KindBars           = "bars"
	KindExpiredOptions = "options_expired"

	codeInternal  = "INTERNAL"  // only ever in a job's error
	codeForbidden = "FORBIDDEN" // likewise
)

// Errors about who is asking.
var (
	ErrNotFound  = errors.New("downloads: not found")
	ErrForbidden = errors.New("downloads: not allowed")
)

// errQuant marks a start that quant didn't accept, as opposed to a failure on our side before it.
var errQuant = errors.New("downloads: quant start")

// Refusal is a request that can't be done. Detail is for the user and never holds a secret.
type Refusal struct{ Code, Detail string }

func (e *Refusal) Error() string { return "downloads: refused: " + e.Code }

// Quant is the part of quantc.Client downloads use.
type Quant interface {
	CheckDownloadTarget() error
	PrepareDownload(ctx context.Context, req *quantc.DownloadRequest) (*quantc.DownloadPlan, error)
	PrepareExpired(ctx context.Context, req *quantc.ExpiredRequest) (*quantc.DownloadPlan, error)
	StartDownload(ctx context.Context, jobID string, token []byte) error
}

// Service implements the download routes.
type Service struct {
	db     *pgxpool.Pool // never a transaction: audit rows written through it commit at once, as the token rule needs
	q      *store.Queries
	env    *vcrypto.Envelope
	quant  Quant
	logger *slog.Logger
	now    func() time.Time

	starting sync.Mutex // one start at a time, from prepare to its outcome
}

// NewService builds the service.
func NewService(db *pgxpool.Pool, env *vcrypto.Envelope, quant Quant, logger *slog.Logger, now func() time.Time) *Service {
	return &Service{db: db, q: store.New(db), env: env, quant: quant, logger: logger, now: now}
}

// Request is a job to start. The caller has checked its shape.
type Request struct {
	AccountID      string
	InstrumentIDs  []int64
	Interval       string
	From           time.Time  // a date
	To             *time.Time // a date; nil: the last finished day
	IncludeExpired bool
	Expired        *ExpiredOptions // instead of InstrumentIDs; From and To are then the range of expiries
}

// ExpiredOptions asks for one index's expired options. Strikes are rupees as decimal strings; nil means unset.
type ExpiredOptions struct {
	UnderlyingID         int64
	DaysBeforeExpiry     *int // nil: defaultDaysBeforeExpiry
	StrikeMin, StrikeMax *string
}

// days is the window that is sent to quant and audited.
func (x *ExpiredOptions) days() int {
	if x.DaysBeforeExpiry == nil {
		return defaultDaysBeforeExpiry
	}
	return *x.DaysBeforeExpiry
}

// Started is an accepted job.
type Started struct {
	quantc.DownloadPlan
	Status string
}

// Job is a download job as one user sees it.
type Job struct {
	ID, AccountID        string
	RequestedBy          string // username
	Kind                 string
	Underlying           *string // expired options: the index's trading symbol, if the master has it
	Interval             string
	From, To             time.Time // dates; expired options: of expiries
	InstrumentCount      int
	DaysBeforeExpiry     *int // expired options only, like the strikes (decimal strings, as stored)
	StrikeMin, StrikeMax *string
	Status               string
	Done, Total          int
	NewBars              int64
	EarliestExpiryListed *time.Time // expired options: set when the job asked for expiries the broker no longer lists
	DaysBeforeFirstBar   *int       // expired options only, like the next
	DaysWithoutBars      *int
	Error                *string
	CreatedAt, UpdatedAt time.Time
	CanCancel            bool
}

// Dataset is one row of the lake's catalogue.
type Dataset struct {
	InstrumentID                              int64
	TradingSymbol, Exchange, Interval, Source string
	From, To                                  time.Time
	RowCount, Files                           int64
}

// ExpiredDataset is one file of expired options in the catalogue.
type ExpiredDataset struct {
	UnderlyingID                 int64
	Underlying, Interval, Source string
	Expiry                       time.Time // a date
	Contracts                    int64
	From, To                     time.Time
	RowCount                     int64
}

type user struct {
	id       pgtype.UUID
	username string
	role     string
}

// user re-reads the user: roles change, and people leave, after a token was issued.
func (s *Service) user(ctx context.Context, userID string) (user, error) {
	var id pgtype.UUID
	if id.Scan(userID) != nil {
		return user{}, ErrForbidden
	}
	u, err := s.q.GetUserByID(ctx, id)
	if errors.Is(err, pgx.ErrNoRows) || (err == nil && !u.IsActive) {
		return user{}, ErrForbidden
	} else if err != nil {
		return user{}, fmt.Errorf("downloads: load user: %w", err)
	}
	return user{id: id, username: u.Username, role: string(u.Role)}, nil
}

// Start validates a job, has quant record it, and hands quant the account's token.
func (s *Service) Start(ctx context.Context, userID string, ip netip.Addr, req Request) (*Started, error) {
	u, err := s.checkStart(ctx, userID, req)
	if err != nil {
		return nil, err
	}
	if err := s.quant.CheckDownloadTarget(); err != nil {
		s.logger.ErrorContext(ctx, "download refused: quant is not on loopback", "error", err)
		return nil, &Refusal{Code: CodeQuantUnavailable}
	}
	// Quant runs one download at a time and nothing is queued, so a second start has nothing to wait for. Without
	// this, two requests for one spec could share a job row and both decrypt a token for it.
	if !s.starting.TryLock() {
		return nil, &Refusal{Code: CodeAlreadyRunning, Detail: "another download is being started"}
	}
	defer s.starting.Unlock()
	// From here a job row may exist, so the outcome is recorded even if the browser goes away. Every step below
	// has its own deadline.
	return s.start(context.WithoutCancel(ctx), u, ip, req)
}

// checkStart is every check that needs no token. It leaves nothing behind, and runs twice: before quant is asked, and
// again just before the decrypt, because access can go away while quant prepares.
func (s *Service) checkStart(ctx context.Context, userID string, req Request) (user, error) {
	ctx, cancel := context.WithTimeout(ctx, readTimeout)
	defer cancel()
	u, err := s.user(ctx, userID)
	if err != nil {
		return user{}, err
	}
	var aid pgtype.UUID
	if aid.Scan(req.AccountID) != nil {
		return user{}, ErrNotFound
	}
	acct, err := s.q.GetBrokerAccount(ctx, aid)
	if errors.Is(err, pgx.ErrNoRows) {
		return user{}, ErrNotFound
	} else if err != nil {
		return user{}, fmt.Errorf("downloads: load account: %w", err)
	}
	var m *rbac.Mapping
	row, err := s.q.GetAccountMapping(ctx, store.GetAccountMappingParams{AccountID: aid, UserID: u.id})
	switch {
	case err == nil:
		m = &rbac.Mapping{CanView: row.CanView, CanTrade: row.CanTrade}
	case !errors.Is(err, pgx.ErrNoRows):
		return user{}, fmt.Errorf("downloads: load mapping: %w", err)
	}
	if !rbac.CanStartDownload(u.role, m, acct.DataEntitled) {
		if !rbac.CanViewDownload(u.role, m) {
			return user{}, ErrNotFound // the same answer as for an account that doesn't exist
		}
		return user{}, ErrForbidden
	}

	switch {
	case req.IncludeExpired:
		return user{}, &Refusal{Code: CodeExpiredNotSupported, Detail: "expired index options have their own route: POST /data/jobs/expired-options"}
	case req.To != nil && req.To.Before(req.From) && req.Expired != nil:
		return user{}, &Refusal{Code: CodeSpecInvalid, Detail: "expiry_to is before expiry_from"}
	case req.To != nil && req.To.Before(req.From):
		return user{}, &Refusal{Code: CodeSpecInvalid, Detail: "to is before from"}
	case req.Expired != nil && !inOrder(req.Expired.StrikeMin, req.Expired.StrikeMax):
		return user{}, &Refusal{Code: CodeSpecInvalid, Detail: "strike_min is above strike_max"}
	case acct.Status == store.AccountStatusDisabled:
		return user{}, &Refusal{Code: CodeAccountNotUsable, Detail: "the account is disabled"}
	case acct.Broker != store.BrokerKindUpstox:
		return user{}, &Refusal{Code: CodeAccountNotUsable, Detail: "downloads run through Upstox accounts only for now"}
	case acct.AccessTokenEnc == nil || !acct.TokenExpiresAt.Valid || !s.now().Before(acct.TokenExpiresAt.Time):
		return user{}, &Refusal{Code: CodeLoginRequired, Detail: "do the daily broker login first"}
	}
	return u, nil
}

// inOrder compares two decimal strings exactly. Unset is in order; unreadable isn't.
func inOrder(low, high *string) bool {
	if low == nil || high == nil {
		return true
	}
	a, ok1 := new(big.Rat).SetString(*low)
	b, ok2 := new(big.Rat).SetString(*high)
	return ok1 && ok2 && a.Cmp(b) <= 0
}

// prepare has quant check and record the job. It carries no token.
func (s *Service) prepare(ctx context.Context, u user, req Request) (*quantc.DownloadPlan, error) {
	from := req.From.Format(time.DateOnly)
	var to *string
	if req.To != nil {
		text := req.To.Format(time.DateOnly)
		to = &text
	}
	if x := req.Expired; x != nil {
		return s.quant.PrepareExpired(ctx, &quantc.ExpiredRequest{
			AccountID: req.AccountID, Username: u.username, UnderlyingID: x.UnderlyingID, Interval: req.Interval,
			ExpiryFrom: from, ExpiryTo: to, DaysBeforeExpiry: x.days(), StrikeMin: x.StrikeMin, StrikeMax: x.StrikeMax,
		})
	}
	return s.quant.PrepareDownload(ctx, &quantc.DownloadRequest{
		AccountID: req.AccountID, Username: u.username, InstrumentIDs: req.InstrumentIDs, Interval: req.Interval, From: from, To: to,
	})
}

// auditPayload is what the audit log keeps of a request, with the dates quant settled on.
func (req Request) auditPayload(plan *quantc.DownloadPlan) map[string]any {
	from, to := plan.From.Format(time.DateOnly), plan.To.Format(time.DateOnly)
	x := req.Expired
	if x == nil {
		return map[string]any{
			"account_id": req.AccountID, "interval": req.Interval, "from": from, "to": to,
			"instruments": len(req.InstrumentIDs), "chunks": plan.Chunks,
		}
	}
	p := map[string]any{
		"account_id": req.AccountID, "kind": KindExpiredOptions, "underlying_id": x.UnderlyingID, "interval": req.Interval,
		"expiry_from": from, "expiry_to": to, "days_before_expiry": x.days(),
	}
	if x.StrikeMin != nil {
		p["strike_min"] = *x.StrikeMin
	}
	if x.StrikeMax != nil {
		p["strike_max"] = *x.StrikeMax
	}
	return p
}

func (s *Service) start(ctx context.Context, u user, ip netip.Addr, req Request) (*Started, error) {
	plan, err := s.prepare(ctx, u, req)
	var refused *quantc.RefusedError
	switch {
	case errors.As(err, &refused):
		r := &Refusal{Code: refused.Code}
		if r.Code == CodeSpecInvalid || r.Code == CodeAccountNotUsable { // the others say all there is, or name an address
			r.Detail = refused.Detail
		}
		return nil, r
	case err != nil:
		s.logger.ErrorContext(ctx, "download prepare failed", "error", err)
		return nil, &Refusal{Code: CodeQuantUnavailable}
	}

	var id pgtype.UUID
	if err := id.Scan(plan.JobID); err != nil {
		return nil, fmt.Errorf("downloads: job id: %w", err)
	}
	if err := s.handOver(ctx, u, ip, req, plan, id); err != nil {
		return s.startFailed(ctx, u, req, plan, id, err)
	}
	return &Started{DownloadPlan: *plan, Status: string(store.JobStatusQueued)}, nil
}

// handOver audits the request, repeats every check, then opens the token and gives it to quant. This is a permitted
// decrypt site (gateway/CLAUDE.md, number 6).
func (s *Service) handOver(ctx context.Context, u user, ip netip.Addr, req Request, plan *quantc.DownloadPlan, id pgtype.UUID) error {
	dctx, cancel := context.WithTimeout(ctx, writeTimeout)
	defer cancel()
	if _, err := audit.Record(dctx, s.q, audit.Event{
		ActorID: u.id.String(), ActorKind: audit.ActorUser, Action: "data.download.request", Entity: entity, EntityID: plan.JobID, IP: ip,
		Payload: req.auditPayload(plan),
	}); err != nil {
		return fmt.Errorf("downloads: %w", err)
	}
	if _, err := s.checkStart(dctx, u.id.String(), req); err != nil {
		return err
	}
	status, err := s.q.GetDownloadJobStatus(dctx, id)
	if err != nil {
		return fmt.Errorf("downloads: job status: %w", err)
	}
	if status != store.JobStatusQueued {
		return notQueued(status)
	}
	// Its audit row is committed when this returns: s.db is the pool, not a transaction.
	_, token, err := brokers.OpenAccessToken(dctx, s.db, s.env, req.AccountID, u.username, tokenPurpose, s.now())
	if err != nil {
		return err
	}
	defer clear(token)
	if err := s.quant.StartDownload(ctx, plan.JobID, token); err != nil {
		return fmt.Errorf("%w: %w", errQuant, err)
	}
	return nil
}

// notQueued is the refusal for a prepared job that something else has since moved on.
func notQueued(status store.JobStatus) *Refusal {
	switch status {
	case store.JobStatusRunning:
		return &Refusal{Code: CodeAlreadyRunning, Detail: "this job is already running"}
	case store.JobStatusCancelled:
		return &Refusal{Code: CodeJobFinished, Detail: "the job was cancelled before it began"}
	}
	return &Refusal{Code: CodeJobFinished, Detail: "the job is already " + string(status)}
}

// startFailed records a start that didn't happen, unless the job says it did.
func (s *Service) startFailed(ctx context.Context, u user, req Request, plan *quantc.DownloadPlan, id pgtype.UUID, cause error) (*Started, error) {
	s.logger.ErrorContext(ctx, "download start failed", "job", plan.JobID, "error", cause)
	var refused *quantc.RefusedError
	var ours *Refusal
	var out error
	var text string
	answered := errors.As(cause, &refused)
	switch {
	case errors.As(cause, &ours):
		out, text = ours, ours.Code+": "+ours.Detail
	case errors.Is(cause, ErrForbidden), errors.Is(cause, ErrNotFound):
		out, text = cause, codeForbidden+": access to the account was removed before the download began"
	case answered: // busy, or no longer queued: either way something else has it
		out, text = &Refusal{Code: CodeAlreadyRunning}, CodeAlreadyRunning+": another download is running"
	case errors.Is(cause, brokers.ErrNoLiveToken):
		out, text = &Refusal{Code: CodeLoginRequired, Detail: "do the daily broker login first"}, CodeLoginRequired+": do the daily broker login first"
	case errors.Is(cause, errQuant):
		out, text = &Refusal{Code: CodeQuantUnavailable}, CodeQuantUnavailable+": the download could not be started"
	default:
		out, text = cause, codeInternal+": the download could not be started"
	}
	if answered && refused.Code == quantc.CodeAlreadyRunning && refused.JobID == plan.JobID {
		// Quant's child holds this very job and hasn't marked it running yet: not ours to fail.
		return nil, out
	}
	status, err := s.failQueued(ctx, u, req, plan.JobID, id, text)
	if err != nil { // quant sweeps a job left queued
		s.logger.ErrorContext(ctx, "could not record a failed download start", "job", plan.JobID, "error", err)
		return nil, out
	}
	switch status {
	case store.JobStatusCancelled:
		return nil, notQueued(status)
	case store.JobStatusRunning, store.JobStatusDone:
		if errors.Is(cause, errQuant) && !answered { // the answer was lost, not the job
			return &Started{DownloadPlan: *plan, Status: string(status)}, nil
		}
	}
	return nil, out
}

// failQueued moves a job from queued to failed with an audit row, and returns the status the job then has.
func (s *Service) failQueued(ctx context.Context, u user, req Request, jobID string, id pgtype.UUID, text string) (store.JobStatus, error) {
	ctx, cancel := context.WithTimeout(ctx, writeTimeout)
	defer cancel()
	var status store.JobStatus
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		q := store.New(tx)
		n, err := q.FailQueuedDownloadJob(ctx, store.FailQueuedDownloadJobParams{ID: id, Error: text})
		if err != nil {
			return err
		}
		if n == 0 {
			status, err = q.GetDownloadJobStatus(ctx, id)
			return err
		}
		status = store.JobStatusFailed
		_, err = audit.Record(ctx, q, audit.Event{
			ActorKind: audit.ActorSystem, Action: "data.download.failed", Entity: entity, EntityID: jobID,
			Payload: map[string]any{"account_id": req.AccountID, "requested_by": u.username, "error": text},
		})
		return err
	})
	return status, err
}

// List returns the jobs the user may see, newest first.
func (s *Service) List(ctx context.Context, userID string, limit int32) ([]Job, error) {
	ctx, cancel := context.WithTimeout(ctx, readTimeout)
	defer cancel()
	u, err := s.user(ctx, userID)
	if err != nil {
		return nil, err
	}
	rows, err := s.q.ListDownloadJobs(ctx, store.ListDownloadJobsParams{UserID: u.id, SeeAll: rbac.SeesAllAccounts(u.role), Lim: limit})
	if err != nil {
		return nil, fmt.Errorf("downloads: list: %w", err)
	}
	out := make([]Job, 0, len(rows))
	for _, r := range rows {
		j, err := u.job(store.GetDownloadJobRow(r))
		if err != nil { // one bad row must not hide the rest
			s.logger.ErrorContext(ctx, "skipped an unreadable download job", "job", r.ID.String())
			continue
		}
		out = append(out, j)
	}
	return out, nil
}

// Get returns one job, or ErrNotFound if it doesn't exist or the user may not see it.
func (s *Service) Get(ctx context.Context, userID, jobID string) (Job, error) {
	ctx, cancel := context.WithTimeout(ctx, readTimeout)
	defer cancel()
	u, err := s.user(ctx, userID)
	if err != nil {
		return Job{}, err
	}
	row, err := visibleJob(ctx, s.q, u, jobID)
	if err != nil {
		return Job{}, err
	}
	return u.job(row)
}

func visibleJob(ctx context.Context, q *store.Queries, u user, jobID string) (store.GetDownloadJobRow, error) {
	var id pgtype.UUID
	if id.Scan(jobID) != nil {
		return store.GetDownloadJobRow{}, ErrNotFound
	}
	row, err := q.GetDownloadJob(ctx, store.GetDownloadJobParams{ID: id, UserID: u.id})
	if errors.Is(err, pgx.ErrNoRows) || (err == nil && !rbac.CanViewDownload(u.role, &rbac.Mapping{CanView: row.CanView})) {
		return store.GetDownloadJobRow{}, ErrNotFound
	} else if err != nil {
		return store.GetDownloadJobRow{}, fmt.Errorf("downloads: load job: %w", err)
	}
	return row, nil
}

// Cancel marks a job cancelled; the downloader sees that and stops. Cancelling a cancelled job changes nothing.
func (s *Service) Cancel(ctx context.Context, userID, jobID string, ip netip.Addr) (Job, error) {
	ctx, cancel := context.WithTimeout(ctx, writeTimeout)
	defer cancel()
	u, err := s.user(ctx, userID)
	if err != nil {
		return Job{}, err
	}
	var out Job
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		q := store.New(tx)
		before, err := visibleJob(ctx, q, u, jobID)
		if err != nil {
			return err
		}
		if !u.mayCancel(before) {
			return ErrForbidden
		}
		n, err := q.CancelDownloadJob(ctx, before.ID)
		if err != nil {
			return fmt.Errorf("downloads: cancel: %w", err)
		}
		if n == 1 {
			if _, err := audit.Record(ctx, q, audit.Event{
				ActorID: u.id.String(), ActorKind: audit.ActorUser, Action: "data.download.cancel", Entity: entity, EntityID: jobID, IP: ip,
				Payload: map[string]any{"account_id": before.AccountID.String(), "requested_by": before.Username},
			}); err != nil {
				return fmt.Errorf("downloads: %w", err)
			}
		}
		// Read again: it may have finished, or been cancelled, since the first look.
		row, err := visibleJob(ctx, q, u, jobID)
		if err != nil {
			return err
		}
		if row.Status != store.JobStatusCancelled {
			return &Refusal{Code: CodeJobFinished, Detail: "the job is already " + string(row.Status)}
		}
		out, err = u.job(row) // before the commit: an error must mean nothing was cancelled
		return err
	})
	if err != nil {
		return Job{}, err
	}
	return out, nil
}

// Datasets lists the lake's bars. Metadata only, so any active user may see it.
func (s *Service) Datasets(ctx context.Context, userID string, instrumentID *int64, interval *string, limit int32) ([]Dataset, error) {
	ctx, cancel := context.WithTimeout(ctx, readTimeout)
	defer cancel()
	if _, err := s.user(ctx, userID); err != nil {
		return nil, err
	}
	p := store.ListDatasetsParams{Lim: limit}
	if instrumentID != nil {
		p.InstrumentID = pgtype.Int8{Int64: *instrumentID, Valid: true}
	}
	if interval != nil {
		p.BarInterval = pgtype.Text{String: *interval, Valid: true}
	}
	rows, err := s.q.ListDatasets(ctx, p)
	if err != nil {
		return nil, fmt.Errorf("downloads: datasets: %w", err)
	}
	out := make([]Dataset, len(rows))
	for i, r := range rows {
		out[i] = Dataset{
			InstrumentID: r.InstrumentID, TradingSymbol: r.Tradingsymbol, Exchange: string(r.Exchange), Interval: r.Interval,
			Source: string(r.Source), From: r.FromTs.Time.UTC(), To: r.ToTs.Time.UTC(), RowCount: r.RowCount, Files: r.Files,
		}
	}
	return out, nil
}

// ExpiredDatasets lists the lake's expired options, like Datasets.
func (s *Service) ExpiredDatasets(ctx context.Context, userID string, limit int32) ([]ExpiredDataset, error) {
	ctx, cancel := context.WithTimeout(ctx, readTimeout)
	defer cancel()
	if _, err := s.user(ctx, userID); err != nil {
		return nil, err
	}
	rows, err := s.q.ListExpiredDatasets(ctx, limit)
	if err != nil {
		return nil, fmt.Errorf("downloads: expired datasets: %w", err)
	}
	out := make([]ExpiredDataset, 0, len(rows))
	for _, r := range rows {
		expiry, err := time.Parse(time.DateOnly, r.Expiry)
		if err != nil { // one bad row must not hide the rest
			s.logger.ErrorContext(ctx, "skipped a dataset without a readable expiry", "dataset", r.ID.String())
			continue
		}
		out = append(out, ExpiredDataset{
			UnderlyingID: r.UnderlyingID, Underlying: r.Underlying, Expiry: expiry, Interval: r.Interval, Source: string(r.Source),
			Contracts: r.Contracts, From: r.FromTs.Time.UTC(), To: r.ToTs.Time.UTC(), RowCount: r.RowCount,
		})
	}
	return out, nil
}

func (u user) mayCancel(r store.GetDownloadJobRow) bool {
	return rbac.CanCancelDownload(u.role, &rbac.Mapping{CanView: r.CanView}, r.RequestedBy == u.id)
}

// job reads what quant stores (quant/src/vyuha_quant/data/download.py and expired.py). Its error names the job and never quotes the row.
func (u user) job(r store.GetDownloadJobRow) (Job, error) {
	var spec struct {
		Kind        string  `json:"kind"`
		ExpiryFrom  string  `json:"expiry_from"`
		ExpiryTo    string  `json:"expiry_to"`
		Days        *int    `json:"days_before_expiry"`
		StrikeMin   *string `json:"strike_min"`
		StrikeMax   *string `json:"strike_max"`
		Interval    string  `json:"interval"`
		From        string  `json:"from"`
		To          string  `json:"to"`
		Instruments []int64 `json:"instruments"`
	}
	var progress struct {
		Done                 int     `json:"done"`
		Total                int     `json:"total"`
		NewBars              int64   `json:"new_bars"`
		EarliestExpiryListed *string `json:"earliest_expiry_listed"`
		DaysBeforeFirstBar   *int    `json:"days_before_first_bar"`
		DaysWithoutBars      *int    `json:"days_without_bars"`
	}
	unreadable := fmt.Errorf("downloads: job %s has an unreadable row", r.ID.String())
	if json.Unmarshal(r.Spec, &spec) != nil || json.Unmarshal(r.Progress, &progress) != nil {
		return Job{}, unreadable
	}
	kind, first, last, count := KindBars, spec.From, spec.To, len(spec.Instruments)
	switch spec.Kind {
	case "", KindBars:
	case KindExpiredOptions:
		kind, first, last, count = KindExpiredOptions, spec.ExpiryFrom, spec.ExpiryTo, 1
	default:
		return Job{}, unreadable
	}
	from, err1 := time.Parse(time.DateOnly, first)
	to, err2 := time.Parse(time.DateOnly, last)
	if err1 != nil || err2 != nil {
		return Job{}, unreadable
	}
	j := Job{
		ID: r.ID.String(), AccountID: r.AccountID.String(), RequestedBy: r.Username, Kind: kind, Interval: spec.Interval, From: from, To: to,
		InstrumentCount: count, Status: string(r.Status), Done: progress.Done, Total: progress.Total, NewBars: progress.NewBars,
		CreatedAt: r.CreatedAt.Time.UTC(), UpdatedAt: r.UpdatedAt.Time.UTC(),
		CanCancel: u.mayCancel(r) && (r.Status == store.JobStatusQueued || r.Status == store.JobStatusRunning),
	}
	if r.Underlying.Valid {
		j.Underlying = &r.Underlying.String
	}
	if kind == KindExpiredOptions {
		j.DaysBeforeExpiry, j.StrikeMin, j.StrikeMax = spec.Days, spec.StrikeMin, spec.StrikeMax
		j.DaysBeforeFirstBar, j.DaysWithoutBars = progress.DaysBeforeFirstBar, progress.DaysWithoutBars
	}
	if kind == KindExpiredOptions && progress.EarliestExpiryListed != nil {
		day, err := time.Parse(time.DateOnly, *progress.EarliestExpiryListed)
		if err != nil {
			return Job{}, unreadable
		}
		j.EarliestExpiryListed = &day
	}
	if r.Error.Valid {
		text := r.Error.String
		if strings.HasPrefix(text, CodeStaticIP) { // the stored sentence may name the address
			text = CodeStaticIP + ": the account's static IP is not on this host"
		}
		j.Error = &text
	}
	return j, nil
}
