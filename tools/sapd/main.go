// sapd: on-device FairPlay SAP (Mescal) signer for Xiaomi 14 (houji, iOS 18.6.2 / 22G100),
// modeled on HakiOS tools/sapd using ipatool v2.7.0's internal/sap Unicorn engine.
package main

/*
#include <os/log.h>
#include <stdlib.h>
#include <unistd.h>

__attribute__((constructor))
static void houji_sapd_early_ctor(void) {
	os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT,
	    "HOUJI-SAPD: early ctor pid=%d uid=%d euid=%d",
	    (int)getpid(), (int)getuid(), (int)geteuid());
}

static void houji_sapd_oslog(const char *msg) {
	os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", msg);
}
*/
import "C"

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unsafe"

	"github.com/majd/ipatool/v2/internal/sap"
)

const (
	defaultListenAddr    = "127.0.0.1:8099"
	defaultNacListenAddr = "127.0.0.1:19836"
	defaultNacWorkerAddr = "127.0.0.1:19837"
	defaultNacConfPath   = "/private/var/hakios_sapd/nac_signer.conf"
	defaultIOSHome       = "/private/var/ngpu/sapd-home"
	maxSignBodyBytes     = 1 << 20
	maxNacFrameBytes     = 2 << 20
	setupTimeout         = 3 * time.Minute
	signWaitWarmup       = 2 * time.Second
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 0x48, 0x4f, 0x55, 0x4a, 0x49}, // 0x02 + "HOUJI"
}

var (
	// stateMu protects only in-memory state fields; NEVER held across network/Unicorn I/O.
	stateMu   sync.Mutex
	signer    sap.ActionSigner
	warming   bool
	readyCh   chan struct{}
	signCount uint64
	lastErr   string
	sapdHome  string

	// initMu serializes sap.NewSigner; signMu serializes Unicorn Sign() calls.
	initMu sync.Mutex
	signMu sync.Mutex
)

func cacheStats(home string) (files int, totalBytes int64) {
	if home == "" {
		return 0, 0
	}
	dir := filepath.Join(home, "Library", "Caches", "ipatool", "sap")
	entries, err := os.ReadDir(dir)
	if err != nil {
		return 0, 0
	}
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		if info, err := e.Info(); err == nil {
			files++
			totalBytes += info.Size()
		}
	}
	return files, totalBytes
}

func initSignerOnce() (sap.ActionSigner, error) {
	initMu.Lock()
	defer initMu.Unlock()

	stateMu.Lock()
	if signer != nil {
		s := signer
		stateMu.Unlock()
		return s, nil
	}
	stateMu.Unlock()

	ctx, cancel := context.WithTimeout(context.Background(), setupTimeout)
	defer cancel()
	s, err := sap.NewSigner(ctx, config)
	if err != nil {
		stateMu.Lock()
		lastErr = err.Error()
		stateMu.Unlock()
		return nil, err
	}

	stateMu.Lock()
	if signer != nil {
		_ = s.Close()
		s = signer
	} else {
		signer = s
	}
	lastErr = ""
	warming = false
	if readyCh != nil {
		close(readyCh)
		readyCh = nil
	}
	stateMu.Unlock()
	return s, nil
}

func startWarmupLoop(maxAttempts int) chan struct{} {
	stateMu.Lock()
	if signer != nil {
		stateMu.Unlock()
		return nil
	}
	if readyCh == nil {
		readyCh = make(chan struct{})
	}
	ch := readyCh
	if warming {
		stateMu.Unlock()
		return ch
	}
	warming = true
	stateMu.Unlock()

	go func() {
		defer func() {
			stateMu.Lock()
			warming = false
			if signer == nil && readyCh != nil {
				close(readyCh)
				readyCh = nil
			}
			stateMu.Unlock()
		}()

		for attempt := 1; attempt <= maxAttempts; attempt++ {
			t0 := time.Now()
			if _, err := initSignerOnce(); err == nil {
				cf, cb := cacheStats(sapdHome)
				log.Printf("signer ready (attempt %d, init=%s, home=%s, cache=%d files/%d B)",
					attempt, time.Since(t0).Round(time.Millisecond), sapdHome, cf, cb)
				return
			} else if attempt <= 3 || (attempt%6) == 0 {
				log.Printf("warmup attempt %d failed (will retry): %v", attempt, err)
			}
			if attempt <= 30 {
				time.Sleep(2 * time.Second)
			} else {
				time.Sleep(5 * time.Second)
			}
		}
		log.Printf("warmup stopped after %d attempts (next /sign will trigger retry)", maxAttempts)
	}()

	return ch
}

func invalidateSigner(bad sap.ActionSigner, cause error) {
	stateMu.Lock()
	if signer == bad && signer != nil {
		_ = signer.Close()
		signer = nil
	}
	if cause != nil {
		lastErr = cause.Error()
	}
	stateMu.Unlock()
	_ = startWarmupLoop(30)
}

func currentSigner(ctx context.Context) (sap.ActionSigner, error) {
	stateMu.Lock()
	s := signer
	stateMu.Unlock()
	if s != nil {
		return s, nil
	}

	ch := startWarmupLoop(60)
	if ch != nil {
		timer := time.NewTimer(signWaitWarmup)
		defer timer.Stop()
		select {
		case <-ch:
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-timer.C:
		}
	}

	stateMu.Lock()
	s = signer
	errStr := lastErr
	stateMu.Unlock()
	if s != nil {
		return s, nil
	}
	if errStr == "" {
		errStr = "initializing FairPlay SAP session"
	}
	return nil, fmt.Errorf("warming up: %s", errStr)
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	if err := r.Context().Err(); err != nil {
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, maxSignBodyBytes+1))
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	if len(body) > maxSignBodyBytes {
		http.Error(w, "body too large", http.StatusRequestEntityTooLarge)
		return
	}

	s, err := currentSigner(r.Context())
	if err != nil {
		if r.Context().Err() != nil {
			return
		}
		http.Error(w, err.Error(), http.StatusServiceUnavailable)
		return
	}

	signMu.Lock()
	if r.Context().Err() != nil {
		signMu.Unlock()
		return
	}
	t0 := time.Now()
	sig, err := s.Sign(body)
	elapsed := time.Since(t0).Round(time.Millisecond)
	signMu.Unlock()

	if err != nil {
		log.Printf("sign(%d bytes) failed (%s): %v", len(body), elapsed, err)
		invalidateSigner(s, err)
		http.Error(w, err.Error(), http.StatusServiceUnavailable)
		return
	}

	stateMu.Lock()
	signCount++
	n := signCount
	lastErr = ""
	stateMu.Unlock()

	if n <= 40 || (n%20) == 0 {
		log.Printf("sign #%d (%d bytes) -> signature %d bytes (%s)", n, len(body), len(sig), elapsed)
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func handleHealth(w http.ResponseWriter, r *http.Request) {
	stateMu.Lock()
	ready := signer != nil
	isWarming := warming
	count := signCount
	errStr := lastErr
	home := sapdHome
	stateMu.Unlock()

	cf, cb := cacheStats(home)
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{
		"ready":       ready,
		"warming":     isWarming,
		"signs":       count,
		"home":        home,
		"cache_files": cf,
		"cache_bytes": cb,
		"last_error":  errStr,
	})
}

type osLogWriter struct{}

func (osLogWriter) Write(p []byte) (int, error) {
	s := strings.TrimRight(string(p), "\r\n")
	if s != "" {
		cs := C.CString(s)
		C.houji_sapd_oslog(cs)
		C.free(unsafe.Pointer(cs))
	}
	return len(p), nil
}

func setupHomeAndLogging() {
	home := os.Getenv("SAPD_HOME")
	if home == "" && runtime.GOOS == "ios" {
		if exe, err := os.Executable(); err == nil {
			sibling := filepath.Join(filepath.Dir(exe), "sapd-home")
			if _, err := os.Stat(filepath.Join(sibling, "Library", "Caches", "ipatool", "sap")); err == nil {
				home = sibling
			}
		}
		if home == "" {
			home = defaultIOSHome
		}
	}
	if home != "" {
		_ = os.MkdirAll(filepath.Join(home, "Library", "Caches", "ipatool", "sap"), 0o755)
		_ = os.Setenv("HOME", home)
		sapdHome = home
	} else {
		sapdHome = os.Getenv("HOME")
	}

	var writers []io.Writer
	writers = append(writers, os.Stderr, osLogWriter{})
	if home != "" {
		logPath := filepath.Join(home, "sapd.log")
		if f, err := os.OpenFile(logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644); err == nil {
			writers = append(writers, f)
		}
	}
	log.SetOutput(io.MultiWriter(writers...))
	log.SetFlags(log.LstdFlags)
	log.SetPrefix("HOUJI-SAPD: ")
}

func main() {
	setupHomeAndLogging()

	addr := os.Getenv("SAPD_ADDR")
	if addr == "" {
		addr = defaultListenAddr
	}

	_ = startWarmupLoop(180)
	if runtime.GOOS == "ios" || os.Getenv("SAPD_NAC_BRIDGE") == "1" {
		startNacReverseBridge()
	}

	http.HandleFunc("/sign", handleSign)
	http.HandleFunc("/health", handleHealth)
	cf, cb := cacheStats(sapdHome)
	log.Printf("listening on %s (goos=%s goarch=%s home=%s cache=%d files/%d B)",
		addr, runtime.GOOS, runtime.GOARCH, sapdHome, cf, cb)
	if err := http.ListenAndServe(addr, nil); err != nil {
		fmt.Fprintf(os.Stderr, "HOUJI-SAPD: fatal: %v\n", err)
		os.Exit(1)
	}
}

type nacFrontendReq struct {
	Op      string `json:"op"`
	Nonce   string `json:"nonce"`
	Request uint64 `json:"request"`
	Body    string `json:"body"`
}

type nacWorkerMsg struct {
	Op        string `json:"op"`
	Version   int    `json:"version,omitempty"`
	Request   uint64 `json:"request,omitempty"`
	Body      string `json:"body,omitempty"`
	Signature string `json:"signature,omitempty"`
	Error     string `json:"error,omitempty"`
	Port      int    `json:"port,omitempty"`
	NonceSha8 string `json:"nonce_sha8,omitempty"`
}

type nacWorkerConn struct {
	conn     net.Conn
	iosNonce string
	writeMu  sync.Mutex
	pendMu   sync.Mutex
	pending  map[uint64]chan nacWorkerMsg
	closed   chan struct{}
	closeOne sync.Once
}

func newNacWorkerConn(conn net.Conn, iosNonce string) *nacWorkerConn {
	return &nacWorkerConn{
		conn:     conn,
		iosNonce: iosNonce,
		pending:  make(map[uint64]chan nacWorkerMsg),
		closed:   make(chan struct{}),
	}
}

func (w *nacWorkerConn) closeAll() {
	w.closeOne.Do(func() {
		close(w.closed)
		_ = w.conn.Close()
		w.pendMu.Lock()
		for id, ch := range w.pending {
			select {
			case ch <- nacWorkerMsg{Op: "error", Request: id, Error: "bridge:worker_closed"}:
			default:
			}
			delete(w.pending, id)
		}
		w.pendMu.Unlock()
	})
}

type nacBridgeState struct {
	confPath  string
	frontPort int
	mu        sync.RWMutex
	active    *nacWorkerConn
	nextReqID atomic.Uint64
	signCount atomic.Uint64
}

func readNacFrame(r io.Reader) ([]byte, error) {
	var lenBuf [4]byte
	if _, err := io.ReadFull(r, lenBuf[:]); err != nil {
		return nil, err
	}
	n := binary.BigEndian.Uint32(lenBuf[:])
	if n == 0 || n > maxNacFrameBytes {
		return nil, fmt.Errorf("invalid nac frame len=%d", n)
	}
	payload := make([]byte, n)
	if _, err := io.ReadFull(r, payload); err != nil {
		return nil, err
	}
	return payload, nil
}

func writeNacFrame(w io.Writer, payload []byte) error {
	if len(payload) == 0 || len(payload) > maxNacFrameBytes {
		return fmt.Errorf("invalid nac payload len=%d", len(payload))
	}
	var lenBuf [4]byte
	binary.BigEndian.PutUint32(lenBuf[:], uint32(len(payload)))
	if _, err := w.Write(lenBuf[:]); err != nil {
		return err
	}
	_, err := w.Write(payload)
	return err
}

func (w *nacWorkerConn) sendJSON(v any, timeout time.Duration) error {
	raw, err := json.Marshal(v)
	if err != nil {
		return err
	}
	w.writeMu.Lock()
	defer w.writeMu.Unlock()
	_ = w.conn.SetWriteDeadline(time.Now().Add(timeout))
	return writeNacFrame(w.conn, raw)
}

func writeFrontendJSON(c net.Conn, v any) {
	raw, err := json.Marshal(v)
	if err != nil {
		return
	}
	_ = c.SetWriteDeadline(time.Now().Add(4 * time.Second))
	_ = writeNacFrame(c, raw)
}

func generateNacNonce() (string, error) {
	var buf [16]byte
	if _, err := rand.Read(buf[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(buf[:]), nil
}

func (s *nacBridgeState) writeManagedConf(iosNonce string) error {
	dir := filepath.Dir(s.confPath)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	body := fmt.Sprintf("# managed-by-sapd-nac-bridge\nendpoint=127.0.0.1:%d\nnonce=%s\ndiag=1\nenabled=1\n", s.frontPort, iosNonce)
	tmp := s.confPath + ".tmp"
	if err := os.WriteFile(tmp, []byte(body), 0o644); err != nil {
		return err
	}
	_ = os.Chmod(tmp, 0o644)
	if os.Geteuid() == 0 {
		_ = os.Chown(tmp, 0, 0)
	}
	return os.Rename(tmp, s.confPath)
}

func (s *nacBridgeState) clearManagedConfIfOwned() {
	raw, err := os.ReadFile(s.confPath)
	if err != nil {
		return
	}
	if strings.Contains(string(raw), "# managed-by-sapd-nac-bridge") {
		_ = os.Remove(s.confPath)
	}
}

func (s *nacBridgeState) handleWorkerConn(c net.Conn) {
	_ = c.SetReadDeadline(time.Now().Add(10 * time.Second))
	rawHello, err := readNacFrame(c)
	if err != nil {
		_ = c.Close()
		return
	}
	var hello nacWorkerMsg
	if err := json.Unmarshal(rawHello, &hello); err != nil || hello.Op != "worker-hello" {
		_ = c.Close()
		return
	}
	iosNonce, err := generateNacNonce()
	if err != nil {
		_ = c.Close()
		return
	}
	w := newNacWorkerConn(c, iosNonce)
	defer w.closeAll()

	sum := sha256.Sum256([]byte(iosNonce))
	sha8 := hex.EncodeToString(sum[:])[:8]

	s.mu.Lock()
	old := s.active
	s.active = w
	if err := s.writeManagedConf(iosNonce); err != nil {
		s.active = nil
		s.mu.Unlock()
		log.Printf("nac-bridge: write %s failed: %v", s.confPath, err)
		return
	}
	s.mu.Unlock()

	if old != nil {
		old.closeAll()
	}

	if err := w.sendJSON(nacWorkerMsg{
		Op:        "worker-ready",
		Port:      s.frontPort,
		NonceSha8: sha8,
	}, 4*time.Second); err != nil {
		s.removeIfActive(w)
		return
	}
	log.Printf("nac-bridge: worker connected (port=%d conf=%s sha8=%s)", s.frontPort, s.confPath, sha8)

	defer s.removeIfActive(w)
	for {
		_ = c.SetReadDeadline(time.Now().Add(45 * time.Second))
		frame, err := readNacFrame(c)
		if err != nil {
			if !errors.Is(err, io.EOF) {
				log.Printf("nac-bridge: worker read ended: %v", err)
			} else {
				log.Printf("nac-bridge: worker disconnected cleanly")
			}
			return
		}
		var msg nacWorkerMsg
		if err := json.Unmarshal(frame, &msg); err != nil {
			continue
		}
		switch msg.Op {
		case "ping":
			if err := w.sendJSON(nacWorkerMsg{Op: "pong"}, 4*time.Second); err != nil {
				return
			}
		case "nac-sign-reply", "error":
			w.pendMu.Lock()
			ch := w.pending[msg.Request]
			if ch != nil {
				delete(w.pending, msg.Request)
			}
			w.pendMu.Unlock()
			if ch != nil {
				select {
				case ch <- msg:
				default:
				}
			}
		}
	}
}

func (s *nacBridgeState) removeIfActive(w *nacWorkerConn) {
	s.mu.Lock()
	if s.active == w {
		s.active = nil
		s.clearManagedConfIfOwned()
	}
	s.mu.Unlock()
}

func (s *nacBridgeState) handleFrontendConn(c net.Conn) {
	defer func() { _ = c.Close() }()
	_ = c.SetReadDeadline(time.Now().Add(5 * time.Second))
	frame, err := readNacFrame(c)
	if err != nil {
		return
	}
	var req nacFrontendReq
	if err := json.Unmarshal(frame, &req); err != nil {
		return
	}

	s.mu.RLock()
	w := s.active
	s.mu.RUnlock()
	if w == nil {
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"request": req.Request,
			"error":   "bridge:no_worker",
		})
		return
	}

	if len(req.Nonce) == 0 || subtle.ConstantTimeCompare([]byte(req.Nonce), []byte(w.iosNonce)) != 1 {
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"request": req.Request,
			"error":   "auth:bad_nonce",
		})
		return
	}

	if req.Op == "hello" {
		writeFrontendJSON(c, map[string]any{
			"op":     "ready",
			"nonce":  w.iosNonce,
			"ok":     true,
			"signer": "HoujiUsbNacBridge",
		})
		return
	}
	if req.Op != "nac-sign" || len(req.Body) == 0 {
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   "proto:bad_request",
		})
		return
	}

	bridgeID := s.nextReqID.Add(1)
	ch := make(chan nacWorkerMsg, 1)
	w.pendMu.Lock()
	select {
	case <-w.closed:
		w.pendMu.Unlock()
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   "bridge:worker_closed",
		})
		return
	default:
		w.pending[bridgeID] = ch
	}
	w.pendMu.Unlock()

	t0 := time.Now()
	if err := w.sendJSON(nacWorkerMsg{
		Op:      "nac-sign",
		Request: bridgeID,
		Body:    req.Body,
	}, 4*time.Second); err != nil {
		w.pendMu.Lock()
		delete(w.pending, bridgeID)
		w.pendMu.Unlock()
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   "bridge:send_failed",
		})
		return
	}

	timer := time.NewTimer(13 * time.Second)
	defer timer.Stop()
	select {
	case rep := <-ch:
		elapsed := time.Since(t0).Round(time.Millisecond)
		if rep.Op == "nac-sign-reply" && rep.Signature != "" {
			n := s.signCount.Add(1)
			log.Printf("nac-bridge: req #%d OK (%s, sig_b64=%d)", n, elapsed, len(rep.Signature))
			writeFrontendJSON(c, map[string]any{
				"op":        "nac-sign-reply",
				"nonce":     w.iosNonce,
				"request":   req.Request,
				"signature": rep.Signature,
			})
			return
		}
		errMsg := rep.Error
		if errMsg == "" {
			errMsg = "bridge:empty_reply"
		}
		log.Printf("nac-bridge: req failed (%s): %s", elapsed, errMsg)
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   errMsg,
		})
	case <-w.closed:
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   "bridge:worker_closed",
		})
	case <-timer.C:
		w.pendMu.Lock()
		delete(w.pending, bridgeID)
		w.pendMu.Unlock()
		log.Printf("nac-bridge: req timeout after 13s")
		writeFrontendJSON(c, map[string]any{
			"op":      "error",
			"nonce":   w.iosNonce,
			"request": req.Request,
			"error":   "bridge:timeout",
		})
	}
}

func startNacReverseBridge() {
	frontAddr := os.Getenv("SAPD_NAC_LISTEN")
	if frontAddr == "" {
		frontAddr = defaultNacListenAddr
	}
	workerAddr := os.Getenv("SAPD_NAC_WORKER")
	if workerAddr == "" {
		workerAddr = defaultNacWorkerAddr
	}
	confPath := os.Getenv("SAPD_NAC_CONF")
	if confPath == "" {
		confPath = defaultNacConfPath
	}

	frontLn, err := net.Listen("tcp", frontAddr)
	if err != nil {
		log.Printf("nac-bridge: listen frontend %s failed: %v", frontAddr, err)
		return
	}
	workerLn, err := net.Listen("tcp", workerAddr)
	if err != nil {
		_ = frontLn.Close()
		log.Printf("nac-bridge: listen worker %s failed: %v", workerAddr, err)
		return
	}

	tcpPort := 19836
	if ta, ok := frontLn.Addr().(*net.TCPAddr); ok && ta.Port > 0 {
		tcpPort = ta.Port
	}

	st := &nacBridgeState{
		confPath:  confPath,
		frontPort: tcpPort,
	}
	st.clearManagedConfIfOwned()
	log.Printf("nac-bridge: frontend=%s worker=%s conf=%s", frontLn.Addr().String(), workerLn.Addr().String(), confPath)

	go func() {
		for {
			c, err := frontLn.Accept()
			if err != nil {
				return
			}
			go st.handleFrontendConn(c)
		}
	}()
	go func() {
		for {
			c, err := workerLn.Accept()
			if err != nil {
				return
			}
			go st.handleWorkerConn(c)
		}
	}()
}
