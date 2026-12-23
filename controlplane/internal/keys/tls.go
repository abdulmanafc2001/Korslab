package keys

import (
	"crypto/hkdf"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"hash/crc32"
	"strings"
)

// TLS 1.3 pre-shared keys for NVMe/TCP (Phase 3 step 3.7).
//
// Storage nodes share one 32-byte cluster secret. Each NVMe host (a storage node acting
// as initiator, or an application host) has its own key, derived from the secret and the
// host NQN. An application host gets only its own key, so a stolen host key opens nothing
// but the volumes attached to that host.

// The keys are SHA-256 ones because they work with every TLS helper (tlshd) an application
// host may have: ktls-utils 0.9 (Ubuntu 24.04) cannot use SHA-384 keys, and the NVMe/TCP
// specification makes this cipher the mandatory one.

const (
	// EnvTLSFile names the cluster TLS secret file.
	EnvTLSFile = "KORSLAB_TLS_SECRET_FILE"

	pskSize   = 32 // SHA-256 size: selects TLS_AES_128_GCM_SHA256
	pskPrefix = "NVMeTLSkey-1:01:"
)

// TLSSecret is the cluster TLS secret.
type TLSSecret struct{ key []byte }

// LoadTLSSecret reads the secret: 32 raw bytes or 64 hex characters, like a KEK.
func LoadTLSSecret(path string) (*TLSSecret, error) {
	k, err := loadKEK(path)
	if err != nil {
		return nil, fmt.Errorf("TLS secret: %w", err)
	}
	return &TLSSecret{key: k}, nil
}

// ID identifies the secret without revealing it.
func (s *TLSSecret) ID() string { return keyID(append([]byte("korslab-tls-id:"), s.key...))[:12] }

// HostPSK is the key of one host in the NVMe TLS PSK interchange format, the form SPDK
// and nvme-cli read.
func (s *TLSSecret) HostPSK(hostNQN string) (string, error) {
	k, err := hkdf.Key(sha256.New, s.key, nil, "korslab-nvme-tls-psk-v1:"+hostNQN, pskSize)
	if err != nil {
		return "", err
	}
	defer ZeroBytes(k)
	return formatPSK(k), nil
}

func formatPSK(k []byte) string {
	b := binary.LittleEndian.AppendUint32(append([]byte(nil), k...), crc32.ChecksumIEEE(k))
	defer ZeroBytes(b)
	return pskPrefix + base64.StdEncoding.EncodeToString(b) + ":"
}

// PSKName names a key after its content, so that a key never changes under its name.
func PSKName(psk string) string {
	h := sha256.Sum256([]byte("korslab-psk-name:" + psk))
	return "korslab-" + hex.EncodeToString(h[:8])
}

// ParsePSK checks an interchange-format key made by HostPSK and returns its 32 bytes.
func ParsePSK(psk string) ([]byte, error) {
	psk = strings.TrimSpace(psk)
	body, ok := strings.CutPrefix(psk, pskPrefix)
	if body, ok = cutColon(body, ok); !ok {
		return nil, errors.New("not a Korslab host TLS key (NVMeTLSkey-1:01:...)")
	}
	b, err := base64.StdEncoding.DecodeString(body)
	if err != nil || len(b) != pskSize+4 {
		return nil, errors.New("host TLS key: bad encoding or length")
	}
	k := b[:pskSize]
	if binary.LittleEndian.Uint32(b[pskSize:]) != crc32.ChecksumIEEE(k) {
		return nil, errors.New("host TLS key: checksum does not match")
	}
	return k, nil
}

func cutColon(s string, ok bool) (string, bool) {
	if !ok {
		return "", false
	}
	return strings.CutSuffix(s, ":")
}

// KernelPSK turns a host key into what the Linux kernel's .nvme keyring holds for one
// subsystem: the TLS identity (the key's description) and the TLS PSK (NVMe TCP transport
// specification 1.0c, sections 3.6.1.3 and 3.6.1.4).
func KernelPSK(psk, hostNQN, subNQN string) (identity string, key []byte, err error) {
	configured, err := ParsePSK(psk)
	if err != nil {
		return "", nil, err
	}
	defer ZeroBytes(configured)
	retained, err := expandLabel(configured, "HostNQN", hostNQN)
	if err != nil {
		return "", nil, err
	}
	defer ZeroBytes(retained)
	identity = "NVMe0R01 " + hostNQN + " " + subNQN
	key, err = expandLabel(retained, "nvme-tls-psk", identity)
	return identity, key, err
}

// expandLabel is HKDF-Extract (no salt) then HKDF-Expand-Label of RFC 8446 with SHA-256.
func expandLabel(ikm []byte, label, context string) ([]byte, error) {
	label = "tls13 " + label
	if len(label) > 255 || len(context) > 255 {
		return nil, errors.New("NQN too long for a TLS key")
	}
	m := hmac.New(sha256.New, make([]byte, sha256.Size))
	m.Write(ikm)
	prk := m.Sum(nil)
	defer ZeroBytes(prk)
	info := binary.BigEndian.AppendUint16(nil, pskSize)
	info = append(append(info, byte(len(label))), label...)
	info = append(append(info, byte(len(context))), context...)
	return hkdf.Expand(sha256.New, prk, string(info), pskSize)
}
