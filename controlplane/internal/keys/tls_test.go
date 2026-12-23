package keys

import (
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func testSecret(t *testing.T, b byte) *TLSSecret {
	t.Helper()
	p := filepath.Join(t.TempDir(), "s")
	if err := os.WriteFile(p, []byte(strings.Repeat(hex.EncodeToString([]byte{b}), 32)+"\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	s, err := LoadTLSSecret(p)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func TestHostPSK(t *testing.T) {
	s, other := testSecret(t, 1), testSecret(t, 2)
	a, err := s.HostPSK("nqn.x:a")
	if err != nil {
		t.Fatal(err)
	}
	if a2, _ := s.HostPSK("nqn.x:a"); a2 != a {
		t.Fatal("a host's key must not change")
	}
	b, _ := s.HostPSK("nqn.x:b")
	c, _ := other.HostPSK("nqn.x:a")
	if a == b || a == c || PSKName(a) == PSKName(b) || s.ID() == other.ID() {
		t.Fatal("hosts and secrets must have different keys and names")
	}
	if k, err := ParsePSK(a + "\n"); err != nil || len(k) != pskSize {
		t.Fatalf("parse: %d bytes, %v", len(k), err)
	}
	bad := []byte(a)
	bad[20] ^= 1
	for _, x := range []string{"", "NVMeTLSkey-1:01:", "NVMeTLSkey-1:02:AAAA:", a[:len(a)-1], a[:40] + ":", string(bad)} {
		if _, err := ParsePSK(x); err == nil {
			t.Errorf("accepted %q", x)
		}
	}
}

// The value SPDK's own nvme_tcp_derive_retained_psk and nvme_tcp_derive_tls_psk give for the
// same input: the target must arrive at the key the kernel holds. (nvme gen-tls-key of
// nvme-cli 2.8 gives another value, so its --insert does not work with an SPDK target.)
func TestKernelPSKMatchesSPDK(t *testing.T) {
	k := make([]byte, pskSize)
	for i := range k {
		k[i] = byte(i)
	}
	const host, sub = "nqn.2026-12.io.korslab:host-h1", "nqn.2026-12.io.korslab:vol-v1"
	id, got, err := KernelPSK(formatPSK(k), host, sub)
	if err != nil {
		t.Fatal(err)
	}
	if want := "NVMe0R01 " + host + " " + sub; id != want {
		t.Errorf("identity %q, want %q", id, want)
	}
	if want := "5e7715a5a93aa821b15dbb796297de6db1449fc283358fdc3749e4cb5679eaef"; hex.EncodeToString(got) != want {
		t.Errorf("key %x, want %s", got, want)
	}
	if _, _, err := KernelPSK(formatPSK(k), host, strings.Repeat("x", 250)); err == nil {
		t.Error("an identity over 255 bytes must be refused")
	}
}
