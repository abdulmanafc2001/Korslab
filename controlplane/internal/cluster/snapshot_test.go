package cluster

import (
	"context"
	"errors"
	"slices"
	"testing"

	"korslab/controlplane/internal/schema"
)

func readySnapVolume(t *testing.T, c *Client, name string, size uint64) schema.Volume {
	t.Helper()
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: name, SizeBytes: size, Replicas: 2})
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

func TestAttachDetachAndDeleteRefusal(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v := readySnapVolume(t, c, "pvc-1", 1<<30)

	got, err := c.AttachVolume(ctx, v.UUID, "node-0", "nqn.host:node-0")
	if err != nil {
		t.Fatal(err)
	}
	if got.AttachedNode != "node-0" || got.AttachedHostNQN != "nqn.host:node-0" {
		t.Fatalf("attach: %+v", got)
	}
	if _, err := c.AttachVolume(ctx, v.UUID, "node-1", "nqn.host:node-1"); !errors.Is(err, ErrAttached) {
		t.Fatalf("attach to second node: %v (want ErrAttached)", err)
	}
	if _, err := c.AttachVolume(ctx, v.UUID, "node-0", "nqn.host:new"); err != nil {
		t.Fatalf("idempotent attach refresh: %v", err)
	}
	if _, err := c.DeleteVolume(ctx, v.UUID); !errors.Is(err, ErrAttached) {
		t.Fatalf("delete while attached: %v (want ErrAttached)", err)
	}
	// Detach from the wrong node is a no-op; from the right node clears it.
	if got, err = c.DetachVolume(ctx, v.UUID, "node-1"); err != nil || got.AttachedNode != "node-0" {
		t.Fatalf("wrong-node detach: %+v, %v", got, err)
	}
	if got, err = c.DetachVolume(ctx, v.UUID, "node-0"); err != nil || got.AttachedNode != "" || got.AttachedHostNQN != "" {
		t.Fatalf("detach: %+v, %v", got, err)
	}
	if got, err = c.DetachVolume(ctx, v.UUID, ""); err != nil || got.AttachedNode != "" {
		t.Fatalf("idempotent detach: %+v, %v", got, err)
	}
}

func TestExpandVolume(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v := readySnapVolume(t, c, "pvc-expand", 1<<30)
	if _, err := c.ExpandVolume(ctx, v.UUID, 1<<20); err == nil {
		t.Fatal("shrink accepted")
	}
	got, err := c.ExpandVolume(ctx, v.UUID, 2<<30)
	if err != nil {
		t.Fatal(err)
	}
	if got.SizeBytes != 2<<30 || got.AppliedSizeBytes != 1<<30 {
		t.Fatalf("after expand: size=%d applied=%d (want desired 2 GiB, applied 1 GiB)", got.SizeBytes, got.AppliedSizeBytes)
	}
	if err := c.MarkExpanded(ctx, v.UUID, 2<<30); err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if s.AppliedSizeBytes != 2<<30 {
		t.Fatalf("applied = %d", s.AppliedSizeBytes)
	}

	// Crossing a 64 GiB boundary adds a PG record for the new range.
	big, err := c.ExpandVolume(ctx, v.UUID, 65<<30)
	if err != nil {
		t.Fatal(err)
	}
	if big.PGCount != 2 || big.AppliedSizeBytes != 2<<30 {
		t.Fatalf("65 GiB expand: pg_count=%d applied=%d", big.PGCount, big.AppliedSizeBytes)
	}
	s, err = c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(s.PGs) != 2 || !slices.Equal(s.PGs[1].InSync, []uint32{1, 2}) {
		t.Fatalf("expanded PGs: %+v", s.PGs)
	}
}

func TestSnapshotLifecycleAndRestore(t *testing.T) {
	c := upCluster(t, 4)
	ctx := context.Background()
	v := readySnapVolume(t, c, "pvc-snap", 1<<30)

	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "snap-1", SourceRef: v.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if snap.State != schema.SnapshotCreating || len(snap.Members) != 2 || snap.OwnerNode != v.NexusNode {
		t.Fatalf("snapshot: %+v", snap)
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
	st, err := c.GetSnapshot(ctx, "snap-1")
	if err != nil {
		t.Fatal(err)
	}
	if st.State != schema.SnapshotReady || len(st.Nodes) != 2 {
		t.Fatalf("ready snapshot: %+v nodes=%v", st.Snapshot, st.Nodes)
	}

	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "too-small", SizeBytes: 512 << 20, Replicas: 2,
		SourceSnapshot: st.UUID}); err == nil {
		t.Fatal("restore smaller than snapshot accepted")
	}
	rv, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "restored", SizeBytes: 2 << 30, Replicas: 2,
		SourceSnapshot: st.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if rv.SourceSnapshot != st.UUID || !slices.Equal(rv.Members, st.Members) {
		t.Fatalf("restored volume: %+v (want snapshot %s and members %v)", rv, st.UUID, st.Members)
	}

	// Failure transition can be taken before the snapshotting phase too.
	bad, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "snap-bad", SourceRef: v.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if err := c.FinishSnapshot(ctx, bad.UUID, v.NexusNode, false, "barrier failed"); err != nil {
		t.Fatal(err)
	}
	for _, m := range bad.Members {
		if err := c.PutSnapshotNode(ctx, bad.UUID, m.Node, schema.SnapshotNode{Deleted: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.FinishSnapshotDelete(ctx, bad.UUID); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetSnapshot(ctx, bad.UUID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("failed snapshot after cleanup: %v", err)
	}
}
