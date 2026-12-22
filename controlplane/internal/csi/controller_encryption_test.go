package csi

import (
	"bytes"
	"context"
	"os"
	"path/filepath"
	"testing"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/keys"
)

func csiKEK(t *testing.T) *keys.FileProvider {
	t.Helper()
	p := filepath.Join(t.TempDir(), "kek")
	if err := os.WriteFile(p, bytes.Repeat([]byte{0x6b}, keys.KeySize), 0o600); err != nil {
		t.Fatal(err)
	}
	kp, err := keys.NewFileProvider(p)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(kp.Close)
	return kp
}

func TestControllerEncryption(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 4)
	simulateAgents(t, ctx, c)
	kp := csiKEK(t)
	c.SetKeyProvider(kp)
	const size = uint64(64 << 20)
	cap := &csi.CapacityRange{RequiredBytes: int64(size)}

	enc, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc", CapacityRange: cap,
		Parameters: map[string]string{"replicas": "2", "encrypted": "true"}})
	if err != nil {
		t.Fatal(err)
	}
	st, err := c.GetVolume(ctx, enc.Volume.VolumeId)
	if err != nil {
		t.Fatal(err)
	}
	if !st.Encrypted || st.LineageID != st.UUID {
		t.Fatalf("encrypted CSI volume: %+v", st.Volume)
	}
	if _, err := c.GetKeyRecord(ctx, st.LineageID); err != nil {
		t.Fatalf("CSI encrypted volume has no key record: %v", err)
	}
	if again, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc", CapacityRange: cap,
		Parameters: map[string]string{"replicas": "2", "encrypted": "true"}}); err != nil ||
		again.Volume.VolumeId != enc.Volume.VolumeId {
		t.Fatalf("idempotent encrypted create: %+v, %v", again, err)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc", CapacityRange: cap,
		Parameters: map[string]string{"replicas": "2"}}); status.Code(err) != codes.AlreadyExists {
		t.Fatalf("idempotent create without encrypted=true: %v (want AlreadyExists)", err)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-bad-enc", CapacityRange: cap,
		Parameters: map[string]string{"encrypted": "maybe"}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("invalid encrypted parameter: %v (want InvalidArgument)", err)
	}

	// Snapshot and restore inherit the encryption lineage; conflicts are refused.
	snap, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-enc",
		SourceVolumeId: enc.Volume.VolumeId})
	if err != nil {
		t.Fatal(err)
	}
	src := &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
		Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: snap.Snapshot.SnapshotId}}}
	restored, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc-restored",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size << 1)}, VolumeContentSource: src})
	if err != nil {
		t.Fatal(err)
	}
	rst, err := c.GetVolume(ctx, restored.Volume.VolumeId)
	if err != nil {
		t.Fatal(err)
	}
	if !rst.Encrypted || rst.LineageID != st.LineageID {
		t.Fatalf("restored CSI volume encryption: %+v", rst.Volume)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc-explicit",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, VolumeContentSource: src,
		Parameters: map[string]string{"encrypted": "true"}}); err != nil {
		t.Fatalf("explicit encrypted=true restore: %v", err)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-enc-conflict",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, VolumeContentSource: src,
		Parameters: map[string]string{"encrypted": "false"}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("encrypted=false restore of encrypted snapshot: %v (want InvalidArgument)", err)
	}

	plain, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-plain",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, Parameters: map[string]string{"replicas": "2"}})
	if err != nil {
		t.Fatal(err)
	}
	pst, err := c.GetVolume(ctx, plain.Volume.VolumeId)
	if err != nil || pst.Encrypted || pst.LineageID != "" {
		t.Fatalf("unencrypted CSI volume: %+v, %v", pst.Volume, err)
	}
	psnap, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-plain",
		SourceVolumeId: plain.Volume.VolumeId})
	if err != nil {
		t.Fatal(err)
	}
	psrc := &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
		Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: psnap.Snapshot.SnapshotId}}}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-plain-enc",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, VolumeContentSource: psrc,
		Parameters: map[string]string{"encrypted": "true"}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("encrypted=true restore of plain snapshot: %v (want InvalidArgument)", err)
	}

	// Without a KEK provider an encrypted create fails instead of silently creating plaintext.
	c.SetKeyProvider(nil)
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-no-kek",
		CapacityRange: cap, Parameters: map[string]string{"encrypted": "true"}}); status.Code(err) != codes.Internal {
		t.Fatalf("encrypted create without KEK provider: %v (want Internal)", err)
	}
	if _, err := c.GetVolume(ctx, "pvc-no-kek"); err == nil {
		t.Fatal("volume created despite missing KEK provider")
	}
}
