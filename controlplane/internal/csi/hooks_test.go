package csi

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/cluster"
)

func TestSnapshotFSFreezeHooks(t *testing.T) {
	ctx := context.Background()
	c, _, _ := upCSICluster(t, 1)
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-hook", SizeBytes: 16 << 20, Replicas: 1})
	if err != nil {
		t.Fatal(err)
	}
	cv, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.MarkInitialized(ctx, v.UUID, cv.Generation); err != nil {
		t.Fatal(err)
	}
	if _, err := c.AttachVolume(ctx, v.UUID, "node-0", HostNQN("node-0")); err != nil {
		t.Fatal(err)
	}

	root := t.TempDir()
	staging := filepath.Join(root, "stage")
	fm := newFakeMounter()
	fm.mounted[staging] = "/dev/fake"
	fe := &fakeExec{}
	n := &Node{NodeID: "node-0", StateDir: filepath.Join(root, "state"), Exec: fe, Mounter: fm}
	if err := n.writeState(&nodeState{VolumeID: v.UUID, Device: "/dev/fake",
		StagingPath: staging, Mode: "filesystem", FSType: "ext4"}); err != nil {
		t.Fatal(err)
	}

	snap, err := c.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{
		Name: "snap-hook", SourceRef: v.UUID, ApplicationConsistent: true})
	if err != nil {
		t.Fatal(err)
	}
	if snap.Phase != "freezing" || snap.HostNode != "node-0" {
		t.Fatalf("app-consistent snapshot record: %+v", snap)
	}
	hooks := &SnapshotHooks{Node: n, C: c}
	if err := hooks.reconcileOnce(ctx); err != nil {
		t.Fatal(err)
	}
	if !fe.has("fsfreeze -f " + staging) {
		t.Fatalf("fsfreeze -f not called: %v", fe.calls)
	}
	sst, err := c.GetSnapshot(ctx, snap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if sst.State != "creating" || sst.Phase != "freezing" || !sst.Freezes["node-0"].Frozen {
		t.Fatalf("snapshot after freeze hook: %+v freezes=%+v", sst.Snapshot, sst.Freezes)
	}
	if _, err := os.Stat(n.freezeMarkerPath(snap.UUID)); err != nil {
		t.Fatalf("freeze marker missing: %v", err)
	}
	// A repeated reconcile must not freeze twice.
	if err := hooks.reconcileOnce(ctx); err != nil {
		t.Fatal(err)
	}
	if fe.count("fsfreeze -f") != 1 {
		t.Fatalf("fsfreeze -f called %d times, want 1", fe.count("fsfreeze -f"))
	}
	// A frozen volume cannot be unpublished or unstaged.
	if _, err := n.NodeUnpublishVolume(ctx, &csi.NodeUnpublishVolumeRequest{
		VolumeId: v.UUID, TargetPath: filepath.Join(root, "target")}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("unpublish while frozen: %v", err)
	}
	if _, err := n.NodeUnstageVolume(ctx, &csi.NodeUnstageVolumeRequest{
		VolumeId: v.UUID, StagingTargetPath: staging}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("unstage while frozen: %v", err)
	}

	if _, err := c.BeginSnapshotPhase(ctx, snap.UUID, snap.OwnerNode, snap.Generation, nil, nil); err != nil {
		t.Fatal(err)
	}
	if err := c.FinishSnapshot(ctx, snap.UUID, snap.OwnerNode, true, ""); err != nil {
		t.Fatal(err)
	}
	if err := hooks.reconcileOnce(ctx); err != nil {
		t.Fatal(err)
	}
	if !fe.has("fsfreeze -u " + staging) {
		t.Fatalf("fsfreeze -u not called: %v", fe.calls)
	}
	if _, err := os.Stat(n.freezeMarkerPath(snap.UUID)); !os.IsNotExist(err) {
		t.Fatalf("freeze marker left after thaw: %v", err)
	}
	sst, err = c.GetSnapshot(ctx, snap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if sst.Freezes["node-0"].Frozen {
		t.Fatalf("freeze record still frozen after thaw: %+v", sst.Freezes)
	}

	// A raw block volume cannot be frozen; the hook reports an error for the owner.
	if err := n.writeState(&nodeState{VolumeID: v.UUID, Device: "/dev/fake",
		StagingPath: staging, Mode: "block"}); err != nil {
		t.Fatal(err)
	}
	snap2, err := c.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{
		Name: "snap-hook-block", SourceRef: v.UUID, ApplicationConsistent: true})
	if err != nil {
		t.Fatal(err)
	}
	if err := hooks.reconcileOnce(ctx); err != nil {
		t.Fatal(err)
	}
	sst2, err := c.GetSnapshot(ctx, snap2.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(fmt.Sprint(sst2.Freezes["node-0"].Error), "raw block") || sst2.Freezes["node-0"].Frozen {
		t.Fatalf("raw block fsfreeze hook: %+v", sst2.Freezes)
	}
}
