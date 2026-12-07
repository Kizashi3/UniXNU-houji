// sapd: on-device FairPlay SAP (Mescal) signer for Xiaomi 14 (houji, iOS 16.7.16),
// modeled on HakiOS tools/sapd using ipatool v2.7.0's internal/sap Unicorn engine.
package main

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
	"sync"
	"time"

	"github.com/majd/ipatool/v2/internal/sap"
)

const (
	defaultListenAddr = "127.0.0.1:8099"
	defaultIOSHome    = "/private/var/ngpu/sapd-home"
	maxSignBodyBytes  = 1 << 20
	setupTimeout      = 3 * time.Minute
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 0x48, 0x4f, 0x55, 0x4a, 0x49}, // 0x02 + "HOUJI"
}

var (
	mu        sync.Mutex
	signer    sap.ActionSigner
	signCount uint64
	lastErr   string
	sapdHome  string
)

func get() (sap.ActionSigner, error) {
	mu.Lock()
	defer mu.Unlock()
	if signer != nil {
		return signer, nil
	}
	ctx, cancel := context.WithTimeout(context.Background(), setupTimeout)
	defer cancel()
	s, err := sap.NewSigner(ctx, config)
	if err != nil {
		lastErr = err.Error()
		return nil, err
	}
	signer = s
	lastErr = ""
	return signer, nil
}

func drop() {
	mu.Lock()
	if signer != nil {
		_ = signer.Close()
		signer = nil
	}
	mu.Unlock()
}

func sign(body []byte) ([]byte, error) {
	s, err := get()
	if err != nil {
		return nil, err
	}
	sig, err := s.Sign(body)
	if err != nil {
		drop()
		s, err2 := get()
		if err2 != nil {
			return nil, err2
		}
		sig, err = s.Sign(body)
		if err != nil {
			mu.Lock()
			lastErr = err.Error()
			mu.Unlock()
			return nil, err
		}
	}
	mu.Lock()
	signCount++
	n := signCount
	lastErr = ""
	mu.Unlock()
	if n <= 32 || (n%20) == 0 {
		log.Printf("sign #%d (%d bytes) -> signature %d bytes", n, len(body), len(sig))
	}
	return sig, nil
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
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
	sig, err := sign(body)
	if err != nil {
		log.Printf("sign(%d bytes) failed: %v", len(body), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func handleHealth(w http.ResponseWriter, r *http.Request) {
	mu.Lock()
	ready := signer != nil
	count := signCount
	errStr := lastErr
	mu.Unlock()
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{
		"ready":      ready,
		"signs":      count,
		"home":       sapdHome,
		"last_error": errStr,
	})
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
	writers = append(writers, os.Stderr)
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

	// Listen immediately, then warm up the SAP signer in the background. On boot Wi-Fi joins
	// after launchd starts daemons, so retry quietly until Wi-Fi is up and the OS X 10.9 assets
	// + fpinit handshake succeed.
	go func() {
		for attempt := 1; attempt <= 120; attempt++ {
			if _, err := get(); err == nil {
				log.Printf("signer ready (attempt %d, home=%s)", attempt, sapdHome)
				return
			} else if attempt <= 3 || (attempt%6) == 0 {
				log.Printf("warmup attempt %d failed (will retry): %v", attempt, err)
			}
			time.Sleep(5 * time.Second)
		}
		log.Printf("warmup stopped after retries (on-demand /sign will still retry)")
	}()

	http.HandleFunc("/sign", handleSign)
	http.HandleFunc("/health", handleHealth)
	log.Printf("listening on %s (goos=%s goarch=%s home=%s)", addr, runtime.GOOS, runtime.GOARCH, sapdHome)
	if err := http.ListenAndServe(addr, nil); err != nil {
		fmt.Fprintf(os.Stderr, "HOUJI-SAPD: fatal: %v\n", err)
		os.Exit(1)
	}
}
