package quantc

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"strings"
	"sync"
	"time"

	"github.com/google/uuid"
)

const (
	// PrepareTimeout bounds planning a job: up to 500 instruments looked up and their coverage read.
	PrepareTimeout = 10 * time.Second
	// StartTimeout bounds handing over the token. Quant allows itself 8 s before it starts the child, and a losing
	// double start up to 5 s more, until the winner's child has claimed the row; it waits for no broker request. That
	// leaves about 2 s of room; quant's tests check that its limits fit inside this and PrepareTimeout. So a timeout
	// means quant is stuck. If the job began all the same, its row is no longer `queued`, and the caller's guarded
	// update leaves it alone.
	StartTimeout = 15 * time.Second

	// maxToken bounds an access token (Upstox's are JWTs of a few hundred bytes).
	maxToken = 4096
	// maxDetail bounds the text taken from a refusal.
	maxDetail = 500
)

// Refusal codes quant may answer. Any other is treated as no usable answer.
const (
	CodeAlreadyRunning   = "DOWNLOAD_ALREADY_RUNNING"
	CodeJobNotQueued     = "DOWNLOAD_JOB_NOT_QUEUED"
	CodeSpecInvalid      = "DOWNLOAD_SPEC_INVALID"
	CodeAccountNotUsable = "DOWNLOAD_ACCOUNT_NOT_USABLE"
	CodeStaticIP         = "STATIC_IP_NOT_ON_HOST"
)

var (
	prepareRefusals = map[string]int{
		CodeAlreadyRunning: http.StatusConflict, CodeSpecInvalid: http.StatusUnprocessableEntity,
		CodeAccountNotUsable: http.StatusUnprocessableEntity, CodeStaticIP: http.StatusUnprocessableEntity,
	}
	startRefusals = map[string]int{CodeAlreadyRunning: http.StatusConflict, CodeJobNotQueued: http.StatusConflict}
)

// RefusedError is quant refusing a download with a code this client knows.
type RefusedError struct {
	Code   string
	Detail string // quant's explanation, from the prepare calls only: they never carry the token
	JobID  string // with CodeAlreadyRunning: the job quant's own child holds, or "" if quant named none
}

func (e *RefusedError) Error() string { return "quantc: download refused: " + e.Code }

// ErrNotLoopback means QUANT_URL is not on this machine, so no download call may go there.
var ErrNotLoopback = errors.New("quantc: downloads need a loopback QUANT_URL (http://127.0.0.1:<port>)")

// DownloadRequest is the body of POST /internal/download/jobs.
type DownloadRequest struct {
	AccountID     string  `json:"account_id"`
	Username      string  `json:"username"`
	InstrumentIDs []int64 `json:"instrument_ids"`
	Interval      string  `json:"interval"` // 1minute | day
	From          string  `json:"from"`     // YYYY-MM-DD
	To            *string `json:"to"`
}

// ExpiredRequest is the body of POST /internal/download/expired-jobs. DaysBeforeExpiry is
// always sent, 0 included; of the rest, what isn't set isn't sent.
type ExpiredRequest struct {
	AccountID        string  `json:"account_id"`
	Username         string  `json:"username"`
	UnderlyingID     int64   `json:"underlying_id"`
	Interval         string  `json:"interval"`            // 1minute | day
	ExpiryFrom       string  `json:"expiry_from"`         // YYYY-MM-DD
	ExpiryTo         *string `json:"expiry_to,omitempty"` // likewise
	DaysBeforeExpiry int     `json:"days_before_expiry"`
	StrikeMin        *string `json:"strike_min,omitempty"` // decimal strings: a strike is never a float
	StrikeMax        *string `json:"strike_max,omitempty"`
}

// DownloadPlan is a prepared job: its row is `queued` and waits for StartDownload.
type DownloadPlan struct {
	JobID            string
	Chunks           int // left to fetch
	Total            int
	Done             int
	EstimatedMinutes *float64  // nil: not known yet
	From, To         time.Time // dates; To is clamped to the last finished day
}

// CheckDownloadTarget reports whether downloads may be sent to quant at all. The caller checks it before
// decrypting a token.
func (c *Client) CheckDownloadTarget() error {
	u, err := url.Parse(c.base)
	if err != nil || u.Scheme != "http" || u.User != nil || (u.Path != "" && u.Path != "/") || u.RawQuery != "" || u.Fragment != "" ||
		loopbackIPs(u.Hostname()) == nil {
		return ErrNotLoopback // never the URL: it may hold a password
	}
	return nil
}

// loopbackIPs returns the addresses a loopback host name stands for, or nil. localhost is never looked up: a
// resolver or hosts file could point it elsewhere.
func loopbackIPs(host string) []netip.Addr {
	v4, v6 := netip.AddrFrom4([4]byte{127, 0, 0, 1}), netip.IPv6Loopback()
	if strings.EqualFold(host, "localhost") {
		return []netip.Addr{v4, v6}
	}
	if a, err := netip.ParseAddr(host); err == nil && (a == v6 || (a.Is4() && a.IsLoopback())) {
		return []netip.Addr{a}
	}
	return nil
}

// dialLoopback refuses any other destination, whatever put it in the request.
func dialLoopback(ctx context.Context, network, addr string) (net.Conn, error) {
	host, port, err := net.SplitHostPort(addr)
	if err != nil {
		return nil, ErrNotLoopback
	}
	ips := loopbackIPs(host)
	if ips == nil {
		return nil, ErrNotLoopback
	}
	var d net.Dialer
	var conn net.Conn
	for _, ip := range ips {
		if conn, err = d.DialContext(ctx, network, net.JoinHostPort(ip.String(), port)); err == nil {
			return conn, nil
		}
	}
	return nil, err
}

// newDownloadClient is separate from the option-chain client: no proxy, no redirects (a 307 would send the token
// on), no connection reuse and no instrumentation.
func newDownloadClient() *http.Client {
	return &http.Client{
		Transport:     &http.Transport{Proxy: nil, DialContext: dialLoopback, DisableKeepAlives: true, DisableCompression: true},
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
	}
}

// PrepareDownload has quant validate a job and record it as queued. It carries no token.
func (c *Client) PrepareDownload(ctx context.Context, req *DownloadRequest) (*DownloadPlan, error) {
	return c.prepare(ctx, "/internal/download/jobs", req)
}

// PrepareExpired is PrepareDownload for expired index options. Their number is unknown until the job runs, so the
// plan's Chunks and Total are 0 and EstimatedMinutes is nil.
func (c *Client) PrepareExpired(ctx context.Context, req *ExpiredRequest) (*DownloadPlan, error) {
	return c.prepare(ctx, "/internal/download/expired-jobs", req)
}

func (c *Client) prepare(ctx context.Context, path string, req any) (*DownloadPlan, error) {
	body, err := json.Marshal(req)
	if err != nil {
		return nil, fmt.Errorf("quantc: encode: %w", err)
	}
	ctx, cancel := context.WithTimeout(ctx, PrepareTimeout)
	defer cancel()
	raw, err := c.postDownload(ctx, path, bytes.NewReader(body), len(body), http.StatusOK, prepareRefusals)
	if err != nil {
		return nil, err
	}
	var out struct {
		JobID            string   `json:"job_id"`
		Chunks           *int     `json:"chunks"`
		Total            *int     `json:"total"`
		Done             *int     `json:"done"`
		EstimatedMinutes *float64 `json:"estimated_minutes"`
		From             string   `json:"from"`
		To               string   `json:"to"`
	}
	if json.Unmarshal(raw, &out) != nil || out.Chunks == nil || out.Total == nil || out.Done == nil {
		return nil, errors.New("quantc: download prepare: unexpected response")
	}
	id, err1 := uuid.Parse(out.JobID)
	from, err2 := time.Parse(time.DateOnly, out.From)
	to, err3 := time.Parse(time.DateOnly, out.To)
	if err1 != nil || err2 != nil || err3 != nil {
		return nil, errors.New("quantc: download prepare: unexpected response")
	}
	return &DownloadPlan{
		JobID: id.String(), Chunks: *out.Chunks, Total: *out.Total, Done: *out.Done,
		EstimatedMinutes: out.EstimatedMinutes, From: from, To: to,
	}, nil
}

// StartDownload hands the access token to a prepared job. The caller zeroes token; the request body made from it
// is zeroed here. No error contains either.
func (c *Client) StartDownload(ctx context.Context, jobID string, token []byte) error {
	if err := c.CheckDownloadTarget(); err != nil {
		return err
	}
	id, err := uuid.Parse(jobID)
	if err != nil {
		return errors.New("quantc: download start: bad job id")
	}
	body, err := newTokenBody(token)
	if err != nil {
		return err
	}
	defer body.wipe()
	ctx, cancel := context.WithTimeout(ctx, StartTimeout)
	defer cancel()
	_, err = c.postDownload(ctx, "/internal/download/jobs/"+id.String()+"/start", body, len(body.buf), http.StatusAccepted, startRefusals)
	var refused *RefusedError
	if errors.As(err, &refused) {
		refused.Detail = "" // the request held the token: take no text from the answer, only the known code and a job id
	}
	return err
}

func (c *Client) postDownload(ctx context.Context, path string, body io.Reader, size, want int, refusals map[string]int) ([]byte, error) {
	if err := c.CheckDownloadTarget(); err != nil {
		return nil, err
	}
	hr, err := http.NewRequestWithContext(ctx, http.MethodPost, strings.TrimSuffix(c.base, "/")+path, body)
	if err != nil {
		return nil, errors.New("quantc: download: bad request")
	}
	hr.ContentLength = int64(size)
	hr.GetBody = nil // never sent twice
	hr.Header.Set("Content-Type", "application/json")
	hr.Header.Set("X-Vyuha-Internal", "1")
	resp, err := c.download.Do(hr)
	if err != nil {
		return nil, transportError(err)
	}
	defer func() { _ = resp.Body.Close() }()
	if resp.StatusCode == want && want == http.StatusAccepted {
		return nil, nil // started: nothing in the body could change that, so it isn't read
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, maxResponse))
	if resp.StatusCode == want {
		if err != nil {
			return nil, transportError(err)
		}
		return raw, nil
	}
	var refusal struct {
		Code   string `json:"code"`
		Detail string `json:"detail"`
		JobID  string `json:"job_id"`
	}
	if err == nil && json.Unmarshal(raw, &refusal) == nil {
		if status, known := refusals[refusal.Code]; known && status == resp.StatusCode {
			out := &RefusedError{Code: refusal.Code, Detail: cleanDetail(refusal.Detail)}
			if id, err := uuid.Parse(refusal.JobID); err == nil {
				out.JobID = id.String()
			}
			return nil, out
		}
	}
	return nil, fmt.Errorf("quantc: download: status %d", resp.StatusCode)
}

// transportError keeps what went wrong but not the text: net/http quotes what a broken server sent, and that could
// be our own request.
func transportError(err error) error {
	var op *net.OpError
	switch {
	case errors.Is(err, ErrNotLoopback):
		return ErrNotLoopback
	case errors.Is(err, context.DeadlineExceeded):
		return fmt.Errorf("quantc: download: %w", context.DeadlineExceeded)
	case errors.Is(err, context.Canceled):
		return fmt.Errorf("quantc: download: %w", context.Canceled)
	case errors.As(err, &op): // an address and a system error
		return fmt.Errorf("quantc: download: %w", op)
	}
	return errors.New("quantc: download: the HTTP exchange failed")
}

// cleanDetail makes quant's text one bounded line.
func cleanDetail(s string) string {
	s = strings.Join(strings.Fields(strings.ToValidUTF8(s, "")), " ")
	if r := []rune(s); len(r) > maxDetail {
		return string(r[:maxDetail])
	}
	return s
}

// tokenBody is {"token":"..."} in one buffer that can be zeroed. The transport may still be reading a request body
// after Do returns, so reads and the wipe share a lock.
type tokenBody struct {
	mu    sync.Mutex
	buf   []byte
	off   int
	wiped bool
}

func newTokenBody(token []byte) (*tokenBody, error) {
	if len(token) == 0 || len(token) > maxToken {
		return nil, errors.New("quantc: access token has an unexpected length")
	}
	for _, b := range token {
		if b <= ' ' || b > '~' || b == '"' || b == '\\' { // so it needs no JSON escaping
			return nil, errors.New("quantc: access token has an unexpected character")
		}
	}
	const head, tail = `{"token":"`, `"}`
	buf := make([]byte, 0, len(head)+len(token)+len(tail)) // exact: append must not leave a copy behind
	buf = append(buf, head...)
	buf = append(buf, token...)
	buf = append(buf, tail...)
	return &tokenBody{buf: buf}, nil
}

func (b *tokenBody) Read(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	switch {
	case b.wiped && b.off < len(b.buf):
		return 0, errors.New("quantc: request abandoned")
	case b.off >= len(b.buf):
		return 0, io.EOF
	}
	n := copy(p, b.buf[b.off:])
	b.off += n
	return n, nil
}

func (b *tokenBody) wipe() {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.wiped = true
	clear(b.buf)
}
