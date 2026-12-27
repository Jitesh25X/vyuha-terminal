package api

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"regexp"
	"slices"
	"strings"

	"github.com/google/uuid"
	openapi_types "github.com/oapi-codegen/runtime/types"

	"github.com/Jitesh25X/vyuha-terminal/gateway/internal/downloads"
)

const (
	defaultJobs, maxJobs         = 50, 200
	defaultDatasets, maxDatasets = 200, 1000
	maxDaysBeforeExpiry          = 90
)

// strikePattern is numeric(18,4), as in openapi.yaml.
var strikePattern = regexp.MustCompile(`^[0-9]{1,14}(\.[0-9]{1,4})?$`)

var errNoDownloads = errors.New("download routes not configured")

// dataProblem is an error answer of any /data route.
type dataProblem Problem

func (p dataProblem) write(w http.ResponseWriter) error {
	writeProblem(w, p.Status, deref(p.Code), p.Title, deref(p.Detail))
	return nil
}

func (p dataProblem) VisitCreateDataJobResponse(w http.ResponseWriter) error { return p.write(w) }
func (p dataProblem) VisitListDataJobsResponse(w http.ResponseWriter) error  { return p.write(w) }
func (p dataProblem) VisitGetDataJobResponse(w http.ResponseWriter) error    { return p.write(w) }
func (p dataProblem) VisitCancelDataJobResponse(w http.ResponseWriter) error { return p.write(w) }
func (p dataProblem) VisitListDatasetsResponse(w http.ResponseWriter) error  { return p.write(w) }

func (p dataProblem) VisitCreateExpiredOptionsJobResponse(w http.ResponseWriter) error {
	return p.write(w)
}

func (p dataProblem) VisitListExpiredOptionsDatasetsResponse(w http.ResponseWriter) error {
	return p.write(w)
}

// refusals gives each refusal code its status and title.
var refusals = map[string]struct {
	status int
	title  string
}{
	downloads.CodeAlreadyRunning:      {http.StatusConflict, "Another download is running"},
	downloads.CodeJobFinished:         {http.StatusConflict, "The job has finished"},
	downloads.CodeSpecInvalid:         {http.StatusUnprocessableEntity, "This download can't run"},
	downloads.CodeAccountNotUsable:    {http.StatusUnprocessableEntity, "This account can't be used for downloads"},
	downloads.CodeExpiredNotSupported: {http.StatusUnprocessableEntity, "Expired contracts are not supported"},
	downloads.CodeStaticIP:            {http.StatusUnprocessableEntity, "The account's static IP is not on this host"},
	downloads.CodeLoginRequired:       {http.StatusLocked, "Broker login required"},
	downloads.CodeQuantUnavailable:    {http.StatusServiceUnavailable, "The download service is unavailable"},
}

// dataError turns a downloads error into its answer; any other error is a 500.
func dataError(err error) (dataProblem, error) {
	var r *downloads.Refusal
	switch {
	case errors.Is(err, downloads.ErrNotFound):
		return dataProblem(problem(http.StatusNotFound, "NOT_FOUND", "Not found", "")), nil
	case errors.Is(err, downloads.ErrForbidden):
		return dataProblem(problem(http.StatusForbidden, "FORBIDDEN", "Not allowed", "")), nil
	case errors.As(err, &r):
		if known, ok := refusals[r.Code]; ok {
			return dataProblem(problem(known.status, r.Code, known.title, r.Detail)), nil
		}
	}
	return dataProblem{}, err
}

func badData(detail string) dataProblem {
	return dataProblem(problem(http.StatusBadRequest, "BAD_REQUEST", "Invalid request", detail))
}

// limitParam applies the default and reports whether the value is in range.
func limitParam(p *int, def, most int) (int32, bool) {
	if p == nil {
		return int32(def), true //nolint:gosec // G115: one of the constants above
	}
	return int32(*p), *p >= 1 && *p <= most //nolint:gosec // G115: used only when in range
}

// CreateDataJob starts a historical download.
func (s *Server) CreateDataJob(ctx context.Context, req CreateDataJobRequestObject) (CreateDataJobResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	b := req.Body
	if b == nil {
		return badData("a body is required"), nil
	}
	if detail := checkDataJob(b); detail != "" {
		return badData(detail), nil
	}
	r := downloads.Request{
		AccountID: b.AccountId.String(), InstrumentIDs: b.InstrumentIds, Interval: string(b.Interval), From: b.From.Time,
		IncludeExpired: b.IncludeExpired != nil && *b.IncludeExpired,
	}
	if b.To != nil {
		r.To = &b.To.Time
	}
	st, err := s.downloads.Start(ctx, ClaimsFrom(ctx).Subject, clientMeta(ctx).IP, r)
	if err != nil {
		return dataError(err)
	}
	out, err := startedJSON(st)
	if err != nil {
		return nil, err
	}
	return CreateDataJob202JSONResponse(out), nil
}

// CreateExpiredOptionsJob starts a download of one index's expired options.
func (s *Server) CreateExpiredOptionsJob(ctx context.Context, req CreateExpiredOptionsJobRequestObject) (CreateExpiredOptionsJobResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	b := req.Body
	if b == nil {
		return badData("a body is required"), nil
	}
	if detail := checkExpiredJob(b); detail != "" {
		return badData(detail), nil
	}
	r := downloads.Request{
		AccountID: b.AccountId.String(), Interval: string(b.Interval), From: b.ExpiryFrom.Time,
		Expired: &downloads.ExpiredOptions{
			UnderlyingID: b.UnderlyingId, DaysBeforeExpiry: b.DaysBeforeExpiry, StrikeMin: b.StrikeMin, StrikeMax: b.StrikeMax,
		},
	}
	if b.ExpiryTo != nil {
		r.To = &b.ExpiryTo.Time
	}
	st, err := s.downloads.Start(ctx, ClaimsFrom(ctx).Subject, clientMeta(ctx).IP, r)
	if err != nil {
		return dataError(err)
	}
	out, err := startedJSON(st)
	if err != nil {
		return nil, err
	}
	return CreateExpiredOptionsJob202JSONResponse(out), nil
}

func startedJSON(st *downloads.Started) (DataJobStarted, error) {
	id, err := uuid.Parse(st.JobID)
	if err != nil {
		return DataJobStarted{}, err
	}
	return DataJobStarted{
		JobId: id, Status: DataJobStatus(st.Status), Total: st.Total, Done: st.Done, EstimatedMinutes: st.EstimatedMinutes,
		From: openapi_types.Date{Time: st.From}, To: openapi_types.Date{Time: st.To},
	}, nil
}

// checkDataJob checks what openapi.yaml says of the body: the generated server doesn't.
func checkDataJob(b *DataJobRequest) string {
	switch {
	case b.AccountId == uuid.Nil:
		return "account_id is required"
	case len(b.InstrumentIds) == 0 || len(b.InstrumentIds) > downloads.MaxInstruments:
		return fmt.Sprintf("instrument_ids must have 1 to %d entries", downloads.MaxInstruments)
	case slices.Min(b.InstrumentIds) < 1:
		return "instrument_ids must be positive"
	case !b.Interval.Valid():
		return "interval must be 1minute or day"
	case b.From.IsZero():
		return "from is required (YYYY-MM-DD)"
	}
	seen := make(map[int64]bool, len(b.InstrumentIds))
	for _, id := range b.InstrumentIds {
		if seen[id] {
			return fmt.Sprintf("instrument_ids has %d twice", id)
		}
		seen[id] = true
	}
	return ""
}

// checkExpiredJob is checkDataJob for expired options.
func checkExpiredJob(b *ExpiredOptionsJobRequest) string {
	switch {
	case b.AccountId == uuid.Nil:
		return "account_id is required"
	case b.UnderlyingId < 1:
		return "underlying_id is required and must be positive"
	case !b.Interval.Valid():
		return "interval must be 1minute or day"
	case b.ExpiryFrom.IsZero():
		return "expiry_from is required (YYYY-MM-DD)"
	case b.DaysBeforeExpiry != nil && (*b.DaysBeforeExpiry < 0 || *b.DaysBeforeExpiry > maxDaysBeforeExpiry):
		return fmt.Sprintf("days_before_expiry must be 0 to %d", maxDaysBeforeExpiry)
	case !validStrike(b.StrikeMin):
		return "strike_min must be a decimal string above 0 with at most 14 digits and 4 decimals"
	case !validStrike(b.StrikeMax):
		return "strike_max must be a decimal string above 0 with at most 14 digits and 4 decimals"
	}
	return ""
}

func validStrike(s *string) bool {
	return s == nil || (strikePattern.MatchString(*s) && strings.ContainsAny(*s, "123456789"))
}

// ListDataJobs lists the jobs the user may see.
func (s *Server) ListDataJobs(ctx context.Context, req ListDataJobsRequestObject) (ListDataJobsResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	limit, ok := limitParam(req.Params.Limit, defaultJobs, maxJobs)
	if !ok {
		return badData(fmt.Sprintf("limit must be 1 to %d", maxJobs)), nil
	}
	jobs, err := s.downloads.List(ctx, ClaimsFrom(ctx).Subject, limit)
	if err != nil {
		return dataError(err)
	}
	out := make(ListDataJobs200JSONResponse, len(jobs))
	for i, j := range jobs {
		if out[i], err = dataJobJSON(j); err != nil {
			return nil, err
		}
	}
	return out, nil
}

// GetDataJob returns one job.
func (s *Server) GetDataJob(ctx context.Context, req GetDataJobRequestObject) (GetDataJobResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	j, err := s.downloads.Get(ctx, ClaimsFrom(ctx).Subject, req.Id.String())
	if err != nil {
		return dataError(err)
	}
	out, err := dataJobJSON(j)
	if err != nil {
		return nil, err
	}
	return GetDataJob200JSONResponse(out), nil
}

// CancelDataJob cancels a queued or running job.
func (s *Server) CancelDataJob(ctx context.Context, req CancelDataJobRequestObject) (CancelDataJobResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	j, err := s.downloads.Cancel(ctx, ClaimsFrom(ctx).Subject, req.Id.String(), clientMeta(ctx).IP)
	if err != nil {
		return dataError(err)
	}
	out, err := dataJobJSON(j)
	if err != nil {
		return nil, err
	}
	return CancelDataJob200JSONResponse(out), nil
}

// ListDatasets lists the bars in the lake (metadata only).
func (s *Server) ListDatasets(ctx context.Context, req ListDatasetsRequestObject) (ListDatasetsResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	p := req.Params
	limit, ok := limitParam(p.Limit, defaultDatasets, maxDatasets)
	switch {
	case !ok:
		return badData(fmt.Sprintf("limit must be 1 to %d", maxDatasets)), nil
	case p.InstrumentId != nil && *p.InstrumentId < 1:
		return badData("instrument_id must be positive"), nil
	case p.Interval != nil && !p.Interval.Valid():
		return badData("interval must be 1minute or day"), nil
	}
	rows, err := s.downloads.Datasets(ctx, ClaimsFrom(ctx).Subject, p.InstrumentId, (*string)(p.Interval), limit)
	if err != nil {
		return dataError(err)
	}
	out := make(ListDatasets200JSONResponse, len(rows))
	for i, d := range rows {
		out[i] = Dataset{
			InstrumentId: d.InstrumentID, Tradingsymbol: d.TradingSymbol, Exchange: DatasetExchange(d.Exchange), Interval: d.Interval,
			Source: DatasetSource(d.Source), From: d.From, To: d.To, RowCount: d.RowCount, Files: d.Files,
		}
	}
	return out, nil
}

// ListExpiredOptionsDatasets lists the expired options in the lake (metadata only).
func (s *Server) ListExpiredOptionsDatasets(ctx context.Context, req ListExpiredOptionsDatasetsRequestObject) (ListExpiredOptionsDatasetsResponseObject, error) {
	if s.downloads == nil {
		return nil, errNoDownloads
	}
	limit, ok := limitParam(req.Params.Limit, defaultDatasets, maxDatasets)
	if !ok {
		return badData(fmt.Sprintf("limit must be 1 to %d", maxDatasets)), nil
	}
	rows, err := s.downloads.ExpiredDatasets(ctx, ClaimsFrom(ctx).Subject, limit)
	if err != nil {
		return dataError(err)
	}
	out := make(ListExpiredOptionsDatasets200JSONResponse, len(rows))
	for i, d := range rows {
		out[i] = ExpiredOptionsDataset{
			UnderlyingId: d.UnderlyingID, Underlying: d.Underlying, Expiry: openapi_types.Date{Time: d.Expiry}, Interval: d.Interval,
			Source: ExpiredOptionsDatasetSource(d.Source), Contracts: d.Contracts, From: d.From, To: d.To, RowCount: d.RowCount,
		}
	}
	return out, nil
}

func dataJobJSON(j downloads.Job) (DataJob, error) {
	id, err := uuid.Parse(j.ID)
	if err != nil {
		return DataJob{}, err
	}
	account, err := uuid.Parse(j.AccountID)
	if err != nil {
		return DataJob{}, err
	}
	out := DataJob{
		Id: id, AccountId: account, RequestedBy: j.RequestedBy, Kind: DataJobKind(j.Kind), Underlying: j.Underlying, Interval: j.Interval,
		From: openapi_types.Date{Time: j.From}, To: openapi_types.Date{Time: j.To}, InstrumentCount: j.InstrumentCount,
		DaysBeforeExpiry: j.DaysBeforeExpiry, StrikeMin: j.StrikeMin, StrikeMax: j.StrikeMax,
		Status: DataJobStatus(j.Status), Done: j.Done, Total: j.Total, NewBars: j.NewBars, Error: j.Error,
		DaysBeforeFirstBar: j.DaysBeforeFirstBar, DaysWithoutBars: j.DaysWithoutBars, CreatedAt: j.CreatedAt, UpdatedAt: j.UpdatedAt, CanCancel: j.CanCancel,
	}
	if j.EarliestExpiryListed != nil {
		out.EarliestExpiryListed = &openapi_types.Date{Time: *j.EarliestExpiryListed}
	}
	return out, nil
}
