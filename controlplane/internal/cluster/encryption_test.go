package cluster

import (
	"bytes"
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

func testProvider(t *testing.T) *keys.FileProvider {
	t.Helper()
	p := filepath.Join(t.TempDir(), "kek")
	if err := os.WriteFile(p, bytes.Repeat([]byte{0x5a}, keys.KeySize), 0o600); err != nil {
		t.Fatal(err)
	}
	kp, err := keys.NewFileProvider(p)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(kp.Close)
	return kp
}

func readyEncryptedVolume(t *testing.T, c *Client, name string, size uint64) schema.Volume {
	t.Helper()
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: name, SizeBytes: size, Replicas: 2, Encrypted: true})
	if err != nil {
		t.Fatal(err)
	}
	cv, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	for _, m := range v.Members {
		if err := c.PutShard(ctx, v.UUID, schema.Shard{Node: m.Node, ID: m.ID,
			Trid: "trtype:TCP adrfam:IPv4 traddr:10.0.0.1 trsvcid:4420 subnqn:x", Ready: true,
			SizeBytes: size}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.MarkInitialized(ctx, v.UUID, cv.Generation); err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	return s.Volume
}

func TestEncryptedVolumeLifecycle(t *testing.T) {
	c := upCluster(t, 4)
	ctx := context.Background()

	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "nokek", SizeBytes: 1 << 30, Replicas: 2,
		Encrypted: true}); !errors.Is(err, ErrKeyProvider) {
		t.Fatalf("encrypted create without provider: %v (want ErrKeyProvider)", err)
	}

	kp := testProvider(t)
	c.SetKeyProvider(kp)

	v := readyEncryptedVolume(t, c, "enc-root", 1<<30)
	if !v.Encrypted || v.LineageID != v.UUID {
		t.Fatalf("encrypted root: %+v", v)
	}
	rec, err := c.GetKeyRecord(ctx, v.LineageID)
	if err != nil {
		t.Fatal(err)
	}
	if rec.LineageID != v.LineageID || rec.KEKID != kp.ActiveID() || len(rec.WrappedDEK) == 0 {
		t.Fatalf("key record: %+v", rec)
	}
	dek, err := kp.Unwrap(rec.WrappedDEK, rec.KEKID, rec.LineageID)
	if err != nil {
		t.Fatal(err)
	}
	if len(dek) != keys.DEKSize {
		t.Fatalf("unwrapped DEK length %d, want %d", len(dek), keys.DEKSize)
	}
	keys.ZeroBytes(dek)

	// An unencrypted volume stays unencrypted and has no key record.
	plain := readySnapVolume(t, c, "plain", 1<<30)
	if plain.Encrypted || plain.LineageID != "" {
		t.Fatalf("unencrypted volume has encryption fields: %+v", plain)
	}

	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "enc-snap", SourceRef: v.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if !snap.Encrypted || snap.LineageID != v.LineageID {
		t.Fatalf("snapshot encryption: %+v", snap)
	}
	if _, err := c.BeginSnapshotPhase(ctx, snap.UUID, v.NexusNode, v.Generation, nil, nil); err != nil {
		t.Fatal(err)
	}
	for _, m := range snap.Members {
		if err := c.PutSnapshotNode(ctx, snap.UUID, m.Node, schema.SnapshotNode{Done: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.FinishSnapshot(ctx, snap.UUID, v.NexusNode, true, ""); err != nil {
		t.Fatal(err)
	}
	st, err := c.GetSnapshot(ctx, snap.Name)
	if err != nil {
		t.Fatal(err)
	}
	if !st.Encrypted || st.LineageID != v.LineageID {
		t.Fatalf("ready snapshot encryption: %+v", st.Snapshot)
	}

	// Restores inherit the lineage key; explicit encryption is accepted only if it agrees.
	restored, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "enc-restored", SizeBytes: 2 << 30,
		Replicas: 2, SourceSnapshot: st.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if !restored.Encrypted || restored.LineageID != v.LineageID {
		t.Fatalf("restored encryption: %+v", restored)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "enc-restored-explicit", SizeBytes: 2 << 30,
		Replicas: 2, SourceSnapshot: st.UUID, Encrypted: true}); err != nil {
		t.Fatalf("explicit inherited encryption: %v", err)
	}
	psnap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "plain-snap", SourceRef: plain.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.BeginSnapshotPhase(ctx, psnap.UUID, plain.NexusNode, plain.Generation, nil, nil); err != nil {
		t.Fatal(err)
	}
	for _, m := range psnap.Members {
		if err := c.PutSnapshotNode(ctx, psnap.UUID, m.Node, schema.SnapshotNode{Done: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.FinishSnapshot(ctx, psnap.UUID, plain.NexusNode, true, ""); err != nil {
		t.Fatal(err)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "bad-enc", SizeBytes: 2 << 30, Replicas: 2,
		SourceSnapshot: psnap.UUID, Encrypted: true}); err == nil {
		t.Fatal("encrypting restore from an unencrypted snapshot accepted")
	}

	// Deleting the root and restored volumes keeps the key while the snapshot exists.
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	for _, m := range v.Members {
		if err := c.RemoveShard(ctx, v.UUID, m.Node); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := c.GetVolume(ctx, v.UUID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("root after delete: %v", err)
	}
	if _, err := c.DeleteVolume(ctx, restored.UUID); err != nil {
		t.Fatal(err)
	}
	if _, err := c.DeleteVolume(ctx, "enc-restored-explicit"); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetKeyRecord(ctx, v.LineageID); err != nil {
		t.Fatalf("key removed while snapshot exists: %v", err)
	}

	// The last snapshot of the lineage removes the key.
	if _, err := c.DeleteSnapshot(ctx, st.UUID); err != nil {
		t.Fatal(err)
	}
	cur, err := c.GetSnapshot(ctx, st.UUID)
	if err != nil {
		t.Fatal(err)
	}
	for _, m := range cur.Members {
		if err := c.PutSnapshotNode(ctx, st.UUID, m.Node, schema.SnapshotNode{Deleted: true}); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := c.DeleteSnapshot(ctx, st.UUID); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetSnapshot(ctx, st.UUID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("snapshot after delete: %v", err)
	}
	if _, err := c.GetKeyRecord(ctx, v.LineageID); !errors.Is(err, ErrKeyNotFound) {
		t.Fatalf("key after last lineage member: %v (want ErrKeyNotFound)", err)
	}
}

func TestEncryptionMissingKeyOnRestore(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	kp := testProvider(t)
	c.SetKeyProvider(kp)
	v := readyEncryptedVolume(t, c, "lost-key", 1<<30)
	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "lost-key-snap", SourceRef: v.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.BeginSnapshotPhase(ctx, snap.UUID, v.NexusNode, v.Generation, nil, nil); err != nil {
		t.Fatal(err)
	}
	for _, m := range snap.Members {
		if err := c.PutSnapshotNode(ctx, snap.UUID, m.Node, schema.SnapshotNode{Done: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.FinishSnapshot(ctx, snap.UUID, v.NexusNode, true, ""); err != nil {
		t.Fatal(err)
	}
	if err := c.DeleteKeyRecord(ctx, v.LineageID); err != nil {
		t.Fatal(err)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "orphan-restore", SizeBytes: 2 << 30,
		Replicas: 2, SourceSnapshot: snap.UUID}); !errors.Is(err, ErrKeyNotFound) {
		t.Fatalf("restore with missing lineage key: %v (want ErrKeyNotFound)", err)
	}
}
