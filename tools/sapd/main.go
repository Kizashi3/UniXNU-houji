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
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"time"
	"unsafe"

	"github.com/majd/ipatool/v2/internal/sap"
)

const (
	defaultListenAddr = "127.0.0.1:8099"
	defaultIOSHome    = "/private/var/ngpu/sapd-home"
	maxSignBodyBytes  = 1 << 20
	setupTimeout      = 3 * time.Minute
	signWaitWarmup    = 2 * time.Second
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
