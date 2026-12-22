package main

import (
	"bytes"
	"context"
	"os"
	"path/filepath"
	"testing"

	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

type fakeKeyStore struct {
	recs []schema.KeyRecord
}

func (f *fakeKeyStore) ListKeyRecords(context.Context) ([]schema.KeyRecord, error) {
	return append([]schema.KeyRecord(nil), f.recs...), nil
}

func (f *fakeKeyStore) PutKeyRecord(_ context.Context, rec schema.KeyRecord) error {
	for i := range f.recs {
		if f.recs[i].LineageID == rec.LineageID {
			f.recs[i] = rec
			return nil
		}
	}
	f.recs = append(f.recs, rec)
	return nil
}

func writeTestKEK(t *testing.T, b byte) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "kek")
	if err := os.WriteFile(p, bytes.Repeat([]byte{b}, keys.KeySize), 0o600); err != nil {
		t.Fatal(err)
	}
	return p
}

func TestRewrapKeyRecords(t *testing.T) {
	ctx := context.Background()
	oldPath := writeTestKEK(t, 0x11)
	newPath := writeTestKEK(t, 0x22)
	oldKP, err := keys.NewFileProvider(oldPath)
	if err != nil {
		t.Fatal(err)
	}
	defer oldKP.Close()
	dek := bytes.Repeat([]byte{0x77}, keys.DEKSize)
	wrapped, oldID, err := oldKP.Wrap(dek, "lin-1")
	if err != nil {
		t.Fatal(err)
	}
	store := &fakeKeyStore{recs: []schema.KeyRecord{{LineageID: "lin-1", KEKID: oldID, WrappedDEK: wrapped}}}

	rotated, err := keys.NewFileProvider(newPath, oldPath)
	if err != nil {
		t.Fatal(err)
	}
	defer rotated.Close()
	rewrapped, unchanged, err := rewrapKeyRecords(ctx, store, rotated, rotated.ActiveID())
	if err != nil {
		t.Fatal(err)
	}
	if rewrapped != 1 || unchanged != 0 {
		t.Fatalf("first rewrap = %d re-wrapped, %d unchanged", rewrapped, unchanged)
	}
	rec := store.recs[0]
	if rec.KEKID != rotated.ActiveID() {
		t.Fatal("key record was not moved to the active KEK")
	}
	got, err := rotated.Unwrap(rec.WrappedDEK, rec.KEKID, rec.LineageID)
	if err != nil || !bytes.Equal(got, dek) {
		t.Fatalf("rewrapped DEK changed: %v", err)
	}
	keys.ZeroBytes(got)

	rewrapped, unchanged, err = rewrapKeyRecords(ctx, store, rotated, rotated.ActiveID())
	if err != nil {
		t.Fatal(err)
	}
	if rewrapped != 0 || unchanged != 1 {
		t.Fatalf("second rewrap = %d re-wrapped, %d unchanged", rewrapped, unchanged)
	}

	withoutOld, err := keys.NewFileProvider(newPath)
	if err != nil {
		t.Fatal(err)
	}
	defer withoutOld.Close()
	if _, _, err := rewrapKeyRecords(ctx, &fakeKeyStore{recs: []schema.KeyRecord{{LineageID: "lin-1", KEKID: oldID, WrappedDEK: wrapped}}}, withoutOld, withoutOld.ActiveID()); err == nil {
		t.Fatal("rewrap without the old KEK succeeded")
	}
}
