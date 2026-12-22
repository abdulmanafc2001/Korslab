package keys

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
)

func writeKEK(t *testing.T, b []byte) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "kek")
	if err := os.WriteFile(p, b, 0o600); err != nil {
		t.Fatal(err)
	}
	return p
}

func TestFileProviderWrapUnwrap(t *testing.T) {
	kek := bytes.Repeat([]byte{0x42}, KeySize)
	p, err := NewFileProvider(writeKEK(t, kek))
	if err != nil {
		t.Fatal(err)
	}
	defer p.Close()
	dek, err := GenerateDEK()
	if err != nil {
		t.Fatal(err)
	}
	if len(dek) != DEKSize {
		t.Fatalf("DEK length %d, want %d", len(dek), DEKSize)
	}
	wrapped, kekID, err := p.Wrap(dek, "lineage-1")
	if err != nil {
		t.Fatal(err)
	}
	if kekID != p.ActiveID() || len(kekID) != 64 {
		t.Fatalf("kek id %q, want active %q", kekID, p.ActiveID())
	}
	if bytes.Contains(wrapped, dek) {
		t.Fatal("wrapped key contains the plaintext DEK")
	}
	plain, err := p.Unwrap(wrapped, kekID, "lineage-1")
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(plain, dek) {
		t.Fatal("unwrap returned a different DEK")
	}
	if _, err := p.Unwrap(wrapped, kekID, "lineage-2"); err == nil {
		t.Fatal("unwrap accepted a different AAD")
	}
	if _, err := p.Unwrap(append([]byte(nil), wrapped[:len(wrapped)-1]...), kekID, "lineage-1"); err == nil {
		t.Fatal("unwrap accepted truncated ciphertext")
	}
	if _, err := p.Unwrap(wrapped, "unknown", "lineage-1"); err == nil {
		t.Fatal("unwrap accepted an unknown kek_id")
	}
	w2, _, err := p.Wrap(dek, "lineage-1")
	if err != nil {
		t.Fatal(err)
	}
	if bytes.Equal(w2, wrapped) {
		t.Fatal("two wraps reused the nonce")
	}
}

func TestFileProviderHexAndRotation(t *testing.T) {
	oldRaw := bytes.Repeat([]byte{0x11}, KeySize)
	newRaw := bytes.Repeat([]byte{0x22}, KeySize)
	oldPath := writeKEK(t, []byte("  "+hexString(oldRaw)+"\n"))
	newPath := writeKEK(t, newRaw)

	oldP, err := NewFileProvider(oldPath)
	if err != nil {
		t.Fatal(err)
	}
	defer oldP.Close()
	dek := bytes.Repeat([]byte{0x77}, DEKSize)
	wrapped, oldID, err := oldP.Wrap(dek, "lin")
	if err != nil {
		t.Fatal(err)
	}
	if oldID != keyID(oldRaw) {
		t.Fatal("hex KEK fingerprint differs from raw KEK fingerprint")
	}

	// The new provider can unwrap the old record and wrap it under the new KEK.
	rotated, err := NewFileProvider(newPath, oldPath)
	if err != nil {
		t.Fatal(err)
	}
	defer rotated.Close()
	if rotated.ActiveID() == oldID {
		t.Fatal("rotation active KEK did not change")
	}
	plain, err := rotated.Unwrap(wrapped, oldID, "lin")
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(plain, dek) {
		t.Fatal("old KEK unwrap returned a different DEK")
	}
	rewrapped, newID, err := rotated.Wrap(plain, "lin")
	if err != nil {
		t.Fatal(err)
	}
	if newID != rotated.ActiveID() || newID == oldID {
		t.Fatal("rewrap did not use the active KEK")
	}
	// Without the old KEK, a record under oldID fails closed.
	noOld, err := NewFileProvider(newPath)
	if err != nil {
		t.Fatal(err)
	}
	defer noOld.Close()
	if _, err := noOld.Unwrap(wrapped, oldID, "lin"); err == nil {
		t.Fatal("unwrap without old KEK accepted")
	}
	if got, err := noOld.Unwrap(rewrapped, newID, "lin"); err != nil || !bytes.Equal(got, dek) {
		t.Fatalf("unwrap rewrapped: %v", err)
	}
}

func TestFileProviderBadKEK(t *testing.T) {
	if _, err := NewFileProvider(""); err == nil {
		t.Fatal("empty path accepted")
	}
	if _, err := NewFileProvider(filepath.Join(t.TempDir(), "missing")); err == nil {
		t.Fatal("missing file accepted")
	}
	if _, err := NewFileProvider(writeKEK(t, []byte("too short"))); err == nil {
		t.Fatal("wrong-size KEK accepted")
	}
	if _, err := NewFileProvider(writeKEK(t, []byte("zz"+hexString(bytes.Repeat([]byte{1}, 31))))); err == nil {
		t.Fatal("invalid hex KEK accepted")
	}
	kek := bytes.Repeat([]byte{7}, KeySize)
	oldBad := writeKEK(t, []byte("bad"))
	if _, err := NewFileProvider(writeKEK(t, kek), oldBad); err == nil {
		t.Fatal("bad old KEK accepted")
	}
}

func TestZeroBytes(t *testing.T) {
	b := []byte{1, 2, 3}
	ZeroBytes(b)
	if !bytes.Equal(b, []byte{0, 0, 0}) {
		t.Fatal("ZeroBytes did not clear the buffer")
	}
}

func hexString(b []byte) string {
	const digits = "0123456789abcdef"
	out := make([]byte, 0, len(b)*2)
	for _, c := range b {
		out = append(out, digits[c>>4], digits[c&15])
	}
	return string(out)
}
