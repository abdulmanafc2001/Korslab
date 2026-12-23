package cluster

import (
	"context"
	"slices"
	"testing"
	"time"

	"korslab/controlplane/internal/schema"
)

// pgSetsFromVolume returns each PG's in-sync set of a volume.
func pgSetsFromVolume(s VolumeState) [][]uint32 {
	sets := make([][]uint32, len(s.PGs))
	for pg := range s.PGs {
		sets[pg] = slices.Clone(s.PGs[pg].InSync)
	}
	return sets
}

// Phase 3.4: the snapshot's layout is the Nexus's in-sync sets at the barrier, not the
// ones etcd had when the snapshot was requested; malformed barrier sets are refused.
func TestSnapshotBarrierLayout(t *testing.T) {
	c, _ := startFailureNodes(t, 5)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "bl", SizeBytes: 1 << 30, Replicas: 2, PGCount: 8})
	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "bl1", SourceRef: "bl"})
	if err != nil {
		t.Fatal(err)
	}
	if snap.Replicas != 2 {
		t.Fatalf("snapshot replicas %d", snap.Replicas)
	}
	// Between the request and the barrier, one member left PG 0 (ejected).
	sets := pgSetsFromVolume(s)
	gone := sets[0][1]
	sets[0] = sets[0][:1]
	// Malformed barrier layouts are refused and leave the record alone.
	bad := [][][]uint32{
		sets[:len(sets)-1], // wrong PG count
		append([][]uint32{{}}, sets[1:]...),
		append([][]uint32{{99}}, sets[1:]...),
	}
	for i, b := range bad {
		if _, err := c.BeginSnapshotPhase(ctx, snap.UUID, s.NexusNode, s.Generation, b, s.Members); err == nil {
			t.Fatalf("bad layout %d accepted", i)
		}
	}
	st, err := c.BeginSnapshotPhase(ctx, snap.UUID, s.NexusNode, s.Generation, sets, s.Members)
	if err != nil {
		t.Fatal(err)
	}
	if st.Phase != schema.SnapshotPhaseSnapshotting {
		t.Fatalf("phase %q", st.Phase)
	}
	if slices.Contains(st.PGInSync[0], gone) || len(st.PGInSync[0]) != 1 {
		t.Fatalf("PG 0 in snapshot: %v (member %d left before the barrier)", st.PGInSync[0], gone)
	}
	used := map[uint32]bool{}
	for _, set := range st.PGInSync {
		for _, id := range set {
			used[id] = true
		}
	}
	for _, m := range st.Members {
		if !used[m.ID] {
			t.Fatalf("member %d is in no PG's barrier set", m.ID)
		}
	}
	if len(st.Members) != len(used) {
		t.Fatalf("members %v for used ids %v", st.Members, used)
	}
}

// Phase 3.4: a member whose local snapshot failed is left out: the snapshot is ready
// (degraded) while every PG keeps a copy, the member goes to cleanup, a restore keeps the
// source's copy count and the rebalancer plans the missing copies. A snapshot where some
// PG keeps no copy fails.
func TestSnapshotPartialFailure(t *testing.T) {
	c, _ := startFailureNodes(t, 5)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "pf", SizeBytes: 1 << 30, Replicas: 2, PGCount: 8})
	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "pf1", SourceRef: "pf"})
	if err != nil {
		t.Fatal(err)
	}
	st, err := c.BeginSnapshotPhase(ctx, snap.UUID, s.NexusNode, s.Generation, pgSetsFromVolume(s), s.Members)
	if err != nil {
		t.Fatal(err)
	}
	// One member (not the Nexus node) fails its local snapshot.
	var failed schema.Member
	var done []string
	for _, m := range st.Members {
		if failed.ID == 0 && m.Node != s.NexusNode {
			failed = m
			continue
		}
		done = append(done, m.Node)
	}
	res, err := c.CompleteSnapshot(ctx, snap.UUID, s.NexusNode, done)
	if err != nil {
		t.Fatal(err)
	}
	if res.State != schema.SnapshotReady || !res.Degraded {
		t.Fatalf("state %s degraded %v error %q", res.State, res.Degraded, res.Error)
	}
	if !slices.ContainsFunc(res.Cleanup, func(m schema.Member) bool { return m.Node == failed.Node }) ||
		slices.ContainsFunc(res.Members, func(m schema.Member) bool { return m.Node == failed.Node }) {
		t.Fatalf("failed member %s: members %v cleanup %v", failed.Node, res.Members, res.Cleanup)
	}
	short := 0
	for pg, set := range res.PGInSync {
		if slices.Contains(set, failed.ID) || len(set) == 0 {
			t.Fatalf("PG %d keeps %v", pg, set)
		}
		if len(set) < 2 {
			short++
		}
	}
	if short == 0 {
		t.Fatal("no PG lost a copy")
	}
	// The cleanup member deletes its local snapshot; the entry goes.
	if err := c.PutSnapshotNode(ctx, snap.UUID, failed.Node, schema.SnapshotNode{Deleted: true}); err != nil {
		t.Fatal(err)
	}
	if err := c.FinishSnapshotCleanup(ctx, snap.UUID); err != nil {
		t.Fatal(err)
	}
	cur, err := c.GetSnapshot(ctx, snap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(cur.Cleanup) != 0 || cur.Nodes[failed.Node].Deleted {
		t.Fatalf("cleanup not finished: %v nodes %v", cur.Cleanup, cur.Nodes)
	}
	// Restore: the source's copy count; the short PGs get repair moves.
	r, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "pf-r", SizeBytes: 1 << 30, Replicas: 1, SourceSnapshot: snap.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if r.Replicas != 2 {
		t.Fatalf("restored replicas %d", r.Replicas)
	}
	cv, err := c.ClaimNexus(ctx, r.UUID, r.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.MarkInitialized(ctx, r.UUID, cv.Generation); err != nil {
		t.Fatal(err)
	}
	plan, err := c.PlanRebalance(ctx, RebalanceOpts{})
	if err != nil {
		t.Fatal(err)
	}
	repairs := 0
	for _, mv := range plan.Moves {
		if mv.Volume == "pf-r" && mv.Reason == "repair" {
			repairs++
		}
	}
	if repairs != short {
		t.Fatalf("%d repair moves for %d short PGs: %+v", repairs, short, plan.Moves)
	}

	// A second snapshot where every copy of some PG fails: failed, nothing trusted.
	snap2, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "pf2", SourceRef: "pf"})
	if err != nil {
		t.Fatal(err)
	}
	st2, err := c.BeginSnapshotPhase(ctx, snap2.UUID, s.NexusNode, s.Generation, pgSetsFromVolume(s), s.Members)
	if err != nil {
		t.Fatal(err)
	}
	var keep []string
	for _, m := range st2.Members {
		if !slices.Contains(st2.PGInSync[0], m.ID) {
			keep = append(keep, m.Node)
		}
	}
	res2, err := c.CompleteSnapshot(ctx, snap2.UUID, s.NexusNode, keep)
	if err != nil {
		t.Fatal(err)
	}
	if res2.State != schema.SnapshotFailed || res2.Error == "" {
		t.Fatalf("state %s error %q", res2.State, res2.Error)
	}
}

// Phase 3.4: a snapshot whose owner went away is failed after maxAge by anyone; a
// failed snapshot whose member node was removed from the cluster is still deleted.
func TestSnapshotReaperAndRemovedNode(t *testing.T) {
	c, hbs := startFailureNodes(t, 4)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "rp", SizeBytes: 1 << 30, Replicas: 2, PGCount: 4})
	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "rp1", SourceRef: "rp"})
	if err != nil {
		t.Fatal(err)
	}
	if ok, err := c.FailSnapshot(ctx, snap.UUID, time.Minute, time.Now()); err != nil || ok {
		t.Fatalf("young snapshot reaped: %v %v", ok, err)
	}
	if ok, err := c.FailSnapshot(ctx, snap.UUID, time.Minute, time.Now().Add(2*time.Minute)); err != nil || !ok {
		t.Fatalf("old snapshot not reaped: %v %v", ok, err)
	}
	cur, err := c.GetSnapshot(ctx, snap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if cur.State != schema.SnapshotFailed {
		t.Fatalf("state %s", cur.State)
	}
	// Every member but one deletes its local snapshot; that one's node is removed.
	var lost string
	for _, m := range cur.Members {
		if lost == "" && m.Node != s.NexusNode {
			lost = m.Node
			continue
		}
		if err := c.PutSnapshotNode(ctx, snap.UUID, m.Node, schema.SnapshotNode{Deleted: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.ReapSnapshots(ctx, time.Minute); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetSnapshot(ctx, snap.UUID); err != nil {
		t.Fatalf("deleted while %s may still hold its local snapshot: %v", lost, err)
	}
	hbs[lost].stop()
	waitFor(t, lost+" down", func() bool { ns, _ := status(t, c, lost); return !ns.Up })
	if err := c.RemoveNode(ctx, lost); err != nil {
		t.Fatal(err)
	}
	if err := c.ReapSnapshots(ctx, time.Minute); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetSnapshot(ctx, snap.UUID); err == nil {
		t.Fatal("failed snapshot of a removed node was never deleted")
	}
	if _, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "rp1", SourceRef: "rp"}); err != nil {
		t.Fatalf("name not freed: %v", err)
	}
}
