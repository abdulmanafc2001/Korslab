// Package keys wraps data-encryption keys (DEKs) under a key-encryption key (KEK).
//
// A Provider is deliberately small so a file-backed KEK (used by the reference
// deployment and tests) can be replaced by Vault Transit or a KMIP client without
// touching the cluster or data-plane code. Plaintext DEKs only ever exist in memory
// in the control-plane process that unwraps them for a Nexus start.
package keys

import (
	"bytes"
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"runtime"
	"strings"
)

const (
	// KeySize is the AES-256 KEK size accepted by the file provider.
	KeySize = 32
	// DEKSize is the AES-256-XTS data key size (two 256-bit halves).
	DEKSize = 64
	// EnvFile is the environment variable naming the active KEK file.
	EnvFile = "KORSLAB_KEK_FILE"
)

// Provider wraps and unwraps DEKs. kekID identifies the KEK used for a wrapped value,
// so a provider holding several KEKs (during rotation) can unwrap old records.
type Provider interface {
	Wrap(plaintext []byte, aad string) (wrapped []byte, kekID string, err error)
	Unwrap(wrapped []byte, kekID, aad string) ([]byte, error)
}

// FileProvider wraps DEKs with AES-256-GCM under one active 32-byte KEK and can unwrap
// records made with any of the old KEKs supplied at construction.
type FileProvider struct {
	active string
	byID   map[string][]byte
}

// NewFileProvider loads the active 32-byte KEK from path. oldPaths are additional KEKs
// kept only for unwrapping (KEK rotation). A file may hold 32 raw bytes or 64 hex
// characters (with optional surrounding whitespace).
func NewFileProvider(path string, oldPaths ...string) (*FileProvider, error) {
	if path == "" {
		return nil, errors.New("no KEK file configured")
	}
	active, err := loadKEK(path)
	if err != nil {
		return nil, fmt.Errorf("active KEK: %w", err)
	}
	p := &FileProvider{active: keyID(active), byID: map[string][]byte{keyID(active): active}}
	for _, oldPath := range oldPaths {
		if oldPath == "" || oldPath == path {
			continue
		}
		k, err := loadKEK(oldPath)
		if err != nil {
			ZeroBytes(active)
			return nil, fmt.Errorf("old KEK %s: %w", oldPath, err)
		}
		p.byID[keyID(k)] = k
	}
	return p, nil
}

// ActiveID is the SHA-256 fingerprint of the KEK used for Wrap.
func (p *FileProvider) ActiveID() string { return p.active }

// Close wipes every KEK copy held by the provider; the provider must not be used after.
func (p *FileProvider) Close() {
	for _, k := range p.byID {
		ZeroBytes(k)
	}
	p.byID = nil
}

// Wrap encrypts plaintext with AES-256-GCM under the active KEK. The result is
// nonce (12 bytes) || ciphertext || tag; aad is authenticated but not stored.
func (p *FileProvider) Wrap(plaintext []byte, aad string) ([]byte, string, error) {
	key, ok := p.byID[p.active]
	if !ok {
		return nil, "", errors.New("active KEK is not loaded")
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return nil, "", err
	}
	gcm, err := cipher.NewGCM(block)
	if err != nil {
		return nil, "", err
	}
	nonce := make([]byte, gcm.NonceSize())
	if _, err := rand.Read(nonce); err != nil {
		return nil, "", err
	}
	out := make([]byte, 0, len(nonce)+len(plaintext)+gcm.Overhead())
	out = append(out, nonce...)
	out = gcm.Seal(out, nonce, plaintext, []byte(aad))
	return out, p.active, nil
}

// Unwrap decrypts a value produced by Wrap with the KEK named by kekID. Unknown KEKs,
// corrupt bytes and a different AAD are errors and never fall back to plaintext.
func (p *FileProvider) Unwrap(wrapped []byte, kekID, aad string) ([]byte, error) {
	key, ok := p.byID[kekID]
	if !ok {
		return nil, fmt.Errorf("unknown kek_id %q", kekID)
	}
	block, err := aes.NewCipher(key)
	if err != nil {
		return nil, err
	}
	gcm, err := cipher.NewGCM(block)
	if err != nil {
		return nil, err
	}
	if len(wrapped) < gcm.NonceSize()+gcm.Overhead() {
		return nil, errors.New("wrapped key is too short")
	}
	nonce := wrapped[:gcm.NonceSize()]
	plain, err := gcm.Open(nil, nonce, wrapped[gcm.NonceSize():], []byte(aad))
	if err != nil {
		return nil, fmt.Errorf("unwrap key: %w", err)
	}
	return plain, nil
}

// GenerateDEK returns a fresh random 64-byte AES-256-XTS key.
func GenerateDEK() ([]byte, error) {
	b := make([]byte, DEKSize)
	if _, err := rand.Read(b); err != nil {
		return nil, err
	}
	return b, nil
}

// ZeroBytes overwrites a secret buffer and keeps it live until the write finishes.
func ZeroBytes(b []byte) {
	for i := range b {
		b[i] = 0
	}
	runtime.KeepAlive(b)
}

func loadKEK(path string) ([]byte, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(raw) == KeySize {
		return append([]byte(nil), raw...), nil
	}
	text := strings.TrimSpace(string(bytes.TrimSpace(raw)))
	if len(text) == KeySize*2 {
		b, err := hex.DecodeString(text)
		if err != nil {
			ZeroBytes(raw)
			return nil, fmt.Errorf("KEK file %s: %w", path, err)
		}
		return b, nil
	}
	ZeroBytes(raw)
	return nil, fmt.Errorf("KEK file %s must contain %d raw bytes or %d hex characters", path, KeySize, KeySize*2)
}

func keyID(key []byte) string {
	h := sha256.Sum256(key)
	return hex.EncodeToString(h[:])
}
