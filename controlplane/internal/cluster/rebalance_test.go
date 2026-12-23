package cluster

import (
	"context"
	"fmt"
	"slices"
	"sync"
	"testing"
	"time"

	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

// addHeartbeatNode registers one more node with a live heartbeat.
func addHeartbeatNode(t *testing.T, c *Client, id, rack string, weight float64) *failureNode {
	t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	if _, err := c.RegisterNode(ctx, schema.Node{ID: id, Rack: rack, WeightTB: weight, Addr: "10.0.1.1:4420"}); err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		_ = c.Heartbeat(ctx, id, "test", 2*time.Second, nil)
	}()
	waitFor(t, id+" up", func() bool {
		ns, ok := status(t, c, id)
		return ok && ns.Up
	})
	return &failureNode{cancel: cancel, done: done}
}

// rebalanceSim plays the data plane's part of make-before-break moves.
type rebalanceSim struct {
	t      *testing.T
	c      *Client
	uuids  []string
	opts   RebalanceOpts
	starts int
	peak   int // most PGs moving at once
	limit  int // max moving reported by the planner
}

// checkInvariant fails the test if any PG has fewer than R in-sync copies or an in-sync
// member that is not a member of the volume.
func (sm *rebalanceSim) checkInvariant(when string) {
	sm.t.Helper()
	for _, u := range sm.uuids {
		s, err := sm.c.GetVolume(context.Background(), u)
		if err != nil {
			sm.t.Fatal(err)
		}
		for pg := range s.PGs {
			p := &s.PGs[pg]
			if len(p.InSync) < s.Replicas {
				sm.t.Fatalf("%s: %s PG %d has %d in-sync copies %v, want >= %d", when, s.Name, pg, len(p.InSync), p.InSync, s.Replicas)
			}
			for _, id := range p.InSync {
				if s.MemberNode(id) == "" {
					sm.t.Fatalf("%s: %s PG %d in-sync member %d has no member record", when, s.Name, pg, id)
				}
			}
		}
	}
}

// pass runs one rebalancer pass, completes every running copy (in-sync commit), lets the
// failure reconciler finalize, then retires every member that left a PG (the Nexus
// agent's syncNexus). Returns the number of moves started.
func (sm *rebalanceSim) pass() int {
	sm.t.Helper()
	ctx := context.Background()
	n, err := sm.c.ReconcileRebalance(ctx, sm.opts)
	if err != nil {
		sm.t.Fatal(err)
	}
	sm.starts += n
	st, err := sm.c.PlanRebalance(ctx, sm.opts)
	if err != nil {
		sm.t.Fatal(err)
	}
	sm.limit = st.MaxMoving
	if st.Moving > sm.peak {
		sm.peak = st.Moving
	}
	if st.Moving > st.MaxMoving {
		sm.t.Fatalf("%d PGs moving, limit %d", st.Moving, st.MaxMoving)
	}
	sm.checkInvariant("after start")
	// The Nexus rebuilds every pending member and commits it into in_sync.
	for _, u := range sm.uuids {
		s, err := sm.c.GetVolume(ctx, u)
		if err != nil {
			sm.t.Fatal(err)
		}
		for pg := range s.PGs {
			p := &s.PGs[pg]
			in := slices.Clone(p.InSync)
			for _, x := range p.Pending {
				if !slices.Contains(in, x.ID) {
					in = append(in, x.ID)
				}
			}
			if len(in) != len(p.InSync) {
				if err := sm.c.CommitInSync(ctx, u, s.Generation, uint32(pg), in); err != nil {
					sm.t.Fatal(err)
				}
			}
		}
	}
	sm.checkInvariant("after copy")
	if err := sm.c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		sm.t.Fatal(err)
	}
	sm.checkInvariant("after finalize")
	// syncNexus: retire in-sync members that are no longer PG members, keeping >= R.
	for _, u := range sm.uuids {
		s, err := sm.c.GetVolume(ctx, u)
		if err != nil {
			sm.t.Fatal(err)
		}
		for pg := range s.PGs {
			p := &s.PGs[pg]
			members := s.PGMembers(p)
			in := slices.Clone(p.InSync)
			for _, id := range p.InSync {
				if !slices.Contains(members, id) && len(in)-1 >= s.Replicas {
					in = slices.DeleteFunc(in, func(x uint32) bool { return x == id })
				}
			}
			if len(in) != len(p.InSync) {
				if err := sm.c.CommitInSync(ctx, u, s.Generation, uint32(pg), in); err != nil {
					sm.t.Fatal(err)
				}
			}
		}
	}
	sm.checkInvariant("after retire")
	// Member records no PG refers to go (the failure reconciler's cleanup).
	if err := sm.c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		sm.t.Fatal(err)
	}
	return n
}

// run passes until the plan is empty; fails after max passes.
func (sm *rebalanceSim) run(max int) {
	sm.t.Helper()
	for i := 0; i < max; i++ {
		sm.pass()
		st, err := sm.c.PlanRebalance(context.Background(), sm.opts)
		if err != nil {
			sm.t.Fatal(err)
		}
		if len(st.Moves) == 0 {
			return
		}
	}
	st, _ := sm.c.PlanRebalance(context.Background(), sm.opts)
	sm.t.Fatalf("not balanced after %d passes: %+v", max, st.Moves)
}

// assertOnTarget checks every PG's members equal its HRW target and in-sync set.
func assertOnTarget(t *testing.T, c *Client, uuids []string) {
	t.Helper()
	ctx := context.Background()
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		t.Fatal(err)
	}
	m, err := placement.NewMap(placementNodes(nodes))
	if err != nil {
		t.Fatal(err)
	}
	for _, u := range uuids {
		s, err := c.GetVolume(ctx, u)
		if err != nil {
			t.Fatal(err)
		}
		want, err := targetLayout(&s.Volume, m)
		if err != nil {
			t.Fatal(err)
		}
		for pg := range s.PGs {
			p := &s.PGs[pg]
			var got []string
			for _, id := range s.PGMembers(p) {
				got = append(got, s.MemberNode(id))
			}
			w := slices.Clone(want[pg])
			slices.Sort(got)
			slices.Sort(w)
			if !slices.Equal(got, w) || len(p.InSync) != len(got) || len(p.Pending) != 0 {
				t.Fatalf("%s PG %d: members %v in sync %v pending %v, target %v", s.Name, pg, got, p.InSync, p.Pending, w)
			}
		}
		// No member record is left that no PG uses.
		for _, mm := range s.Members {
			if !nodeInVolumePGs(&s, mm.Node) {
				t.Fatalf("%s: member %d on %s is in no PG", s.Name, mm.ID, mm.Node)
			}
		}
	}
}

func pgCountOn(t *testing.T, c *Client, uuids []string, node string) int {
	t.Helper()
	k := 0
	for _, u := range uuids {
		s, err := c.GetVolume(context.Background(), u)
		if err != nil {
			t.Fatal(err)
		}
		id := s.MemberID(node)
		for pg := range s.PGs {
			if id != 0 && slices.Contains(s.PGMembers(&s.PGs[pg]), id) {
				k++
			}
		}
	}
	return k
}

// Phase 3.3: two nodes join a 4-node cluster. The rebalancer moves PGs onto them one
// member at a time, never below R in-sync copies, never more than the cluster-wide cap
// at once, and ends with every PG on its HRW placement for the 6-node cluster.
func TestRebalanceNodeAdd(t *testing.T) {
	c, _ := startFailureNodes(t, 4)
	var uuids []string
	for i := 0; i < 3; i++ {
		s := readyVolume(t, c, CreateVolumeOpts{Name: fmt.Sprintf("v%d", i), SizeBytes: 1 << 30, Replicas: 2, PGCount: 32})
		uuids = append(uuids, s.UUID)
	}
	sm := &rebalanceSim{t: t, c: c, uuids: uuids}
	if st, err := c.PlanRebalance(context.Background(), sm.opts); err != nil || len(st.Moves) != 0 {
		t.Fatalf("fresh volumes need moves: %+v %v", st.Moves, err)
	}
	addHeartbeatNode(t, c, "node-4", "r4", 1)
	addHeartbeatNode(t, c, "node-5", "r5", 1)
	sm.run(200)
	assertOnTarget(t, c, uuids)
	if sm.limit != 4 { // 96 PGs x 5%
		t.Fatalf("limit %d, want 4", sm.limit)
	}
	if sm.peak < 2 || sm.peak > sm.limit {
		t.Fatalf("peak %d moving, limit %d", sm.peak, sm.limit)
	}
	for _, n := range []string{"node-4", "node-5"} {
		if k := pgCountOn(t, c, uuids, n); k < 10 {
			t.Fatalf("new node %s hosts only %d PGs", n, k)
		}
	}
	t.Logf("%d moves, at most %d at once (limit %d)", sm.starts, sm.peak, sm.limit)
}

// Phase 3.3: draining a node moves every PG off it (make-before-break), its member
// records go, and the Nexus of an unattached volume leaves it; an attached one is
// reported instead of moved.
func TestRebalanceDrain(t *testing.T) {
	c, _ := startFailureNodes(t, 5)
	ctx := context.Background()
	a := readyVolume(t, c, CreateVolumeOpts{Name: "a", SizeBytes: 1 << 30, Replicas: 2, PGCount: 16})
	b := readyVolume(t, c, CreateVolumeOpts{Name: "b", SizeBytes: 1 << 30, Replicas: 3, PGCount: 8})
	uuids := []string{a.UUID, b.UUID}
	if _, err := c.AttachVolume(ctx, b.UUID, "host-1", "nqn.host-1"); err != nil {
		t.Fatal(err)
	}
	drained := a.NexusNode
	if err := c.SetAdmin(ctx, drained, schema.AdminOut); err != nil {
		t.Fatal(err)
	}
	sm := &rebalanceSim{t: t, c: c, uuids: uuids}
	sm.run(200)
	assertOnTarget(t, c, uuids)
	if k := pgCountOn(t, c, uuids, drained); k != 0 {
		t.Fatalf("drained node %s still hosts %d PGs", drained, k)
	}
	sa, _ := c.GetVolume(ctx, a.UUID)
	if sa.MemberID(drained) != 0 {
		t.Fatalf("drained node %s is still a member of %s", drained, sa.Name)
	}
	if sa.NexusNode == drained || sa.Generation == a.Generation {
		t.Fatalf("unattached volume's Nexus stayed on %s (generation %d)", sa.NexusNode, sa.Generation)
	}
	sb, _ := c.GetVolume(ctx, b.UUID)
	st, err := c.PlanRebalance(ctx, sm.opts)
	if err != nil {
		t.Fatal(err)
	}
	if sb.NexusNode == drained {
		if !slices.Contains(st.NexusOnDrained, sb.Name) {
			t.Fatalf("attached volume's Nexus on drained node not reported: %+v", st)
		}
	} else if sb.Generation != b.Generation {
		t.Fatalf("attached volume's Nexus was moved")
	}
	// Undrain: PGs may come back, still make-before-break.
	if err := c.SetAdmin(ctx, drained, schema.AdminIn); err != nil {
		t.Fatal(err)
	}
	sm.run(200)
	assertOnTarget(t, c, uuids)
}

// Phase 3.3: a weight override moves PGs to match; weight 0 empties a node like a drain.
func TestRebalanceWeight(t *testing.T) {
	c, _ := startFailureNodes(t, 6)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "w", SizeBytes: 1 << 30, Replicas: 2, PGCount: 64})
	uuids := []string{s.UUID}
	sm := &rebalanceSim{t: t, c: c, uuids: uuids}
	before := pgCountOn(t, c, uuids, "node-1")
	heavy := 4.0
	if err := c.SetWeight(ctx, "node-1", &heavy); err != nil {
		t.Fatal(err)
	}
	sm.run(300)
	assertOnTarget(t, c, uuids)
	after := pgCountOn(t, c, uuids, "node-1")
	if after <= before {
		t.Fatalf("node-1 weight 4: %d PGs, before %d", after, before)
	}
	zero := 0.0
	if err := c.SetWeight(ctx, "node-2", &zero); err != nil {
		t.Fatal(err)
	}
	sm.run(300)
	assertOnTarget(t, c, uuids)
	if k := pgCountOn(t, c, uuids, "node-2"); k != 0 {
		t.Fatalf("node-2 weight 0 still hosts %d PGs", k)
	}
	// Re-registering the agent keeps the override.
	if _, err := c.RegisterNode(ctx, schema.Node{ID: "node-2", Rack: "r2", WeightTB: 1, Addr: "10.0.0.3:4420"}); err != nil {
		t.Fatal(err)
	}
	ns, _ := status(t, c, "node-2")
	if ns.WeightTB != 0 || ns.ConfiguredWeightTB != 1 {
		t.Fatalf("after re-register: weight %g configured %g", ns.WeightTB, ns.ConfiguredWeightTB)
	}
	if err := c.SetWeight(ctx, "node-2", nil); err != nil {
		t.Fatal(err)
	}
	ns, _ = status(t, c, "node-2")
	if ns.WeightTB != 1 {
		t.Fatalf("after reset: weight %g", ns.WeightTB)
	}
}

// Phase 3.3: a move whose target goes down is cancelled (the PG keeps its members); a
// move whose displaced member goes down carries on and becomes the replacement.
func TestRebalanceMoveFailures(t *testing.T) {
	c, hbs := startFailureNodes(t, 3)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "f", SizeBytes: 1 << 30, Replicas: 2, PGCount: 4})
	nn := addHeartbeatNode(t, c, "node-9", "r9", 50) // takes nearly every PG
	opts := RebalanceOpts{MaxMovingFraction: 1}
	if n, err := c.ReconcileRebalance(ctx, opts); err != nil || n == 0 {
		t.Fatalf("no move started: %d %v", n, err)
	}
	nn.stop()
	waitFor(t, "node-9 down", func() bool { ns, _ := status(t, c, "node-9"); return !ns.Up })
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		t.Fatal(err)
	}
	cur, _ := c.GetVolume(ctx, s.UUID)
	for pg := range cur.PGs {
		p := &cur.PGs[pg]
		if len(p.Pending) != 0 || len(cur.PGMembers(p)) != 2 {
			t.Fatalf("PG %d after target down: members %v pending %v", pg, cur.PGMembers(p), p.Pending)
		}
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil { // member cleanup
		t.Fatal(err)
	}
	if cur, _ = c.GetVolume(ctx, s.UUID); cur.MemberID("node-9") != 0 {
		t.Fatal("cancelled target is still a volume member")
	}

	// Again with a live target; now the displaced member's node fails mid-copy.
	addHeartbeatNode(t, c, "node-8", "r8", 50)
	if n, err := c.ReconcileRebalance(ctx, opts); err != nil || n == 0 {
		t.Fatalf("no move started: %d %v", n, err)
	}
	cur, _ = c.GetVolume(ctx, s.UUID)
	var pg int
	var mv schema.PendingMember
	for pg = range cur.PGs {
		if len(cur.PGs[pg].Pending) == 1 && cur.PGs[pg].Pending[0].Replaces != 0 {
			mv = cur.PGs[pg].Pending[0]
			break
		}
	}
	if mv.ID == 0 {
		t.Fatalf("no move with a displaced member: %+v", cur.PGs)
	}
	victim := cur.MemberNode(mv.Replaces)
	if victim == cur.NexusNode {
		t.Skip("displaced member is on the Nexus node; layout-dependent")
	}
	hbs[victim].stop()
	waitFor(t, victim+" down", func() bool { ns, _ := status(t, c, victim); return !ns.Up })
	// The Nexus ejects it, then the copy completes.
	p := cur.PGs[pg]
	keep := slices.DeleteFunc(slices.Clone(p.InSync), func(id uint32) bool { return id == mv.Replaces })
	if err := c.CommitInSync(ctx, s.UUID, cur.Generation, uint32(pg), keep); err != nil {
		t.Fatal(err)
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: -1}); err != nil {
		t.Fatal(err)
	}
	cur, _ = c.GetVolume(ctx, s.UUID)
	if len(cur.PGs[pg].Pending) != 1 || cur.PGs[pg].Pending[0] != mv {
		t.Fatalf("move was replaced or cancelled after its source failed: %+v", cur.PGs[pg].Pending)
	}
	if err := c.CommitInSync(ctx, s.UUID, cur.Generation, uint32(pg), append(keep, mv.ID)); err != nil {
		t.Fatal(err)
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: -1}); err != nil {
		t.Fatal(err)
	}
	cur, _ = c.GetVolume(ctx, s.UUID)
	got := cur.PGMembers(&cur.PGs[pg])
	if slices.Contains(got, mv.Replaces) || !slices.Contains(got, mv.ID) || len(cur.PGs[pg].Pending) != 0 {
		t.Fatalf("PG %d after move finished: members %v pending %v", pg, got, cur.PGs[pg].Pending)
	}
}

// Phase 3.3: no move starts while a snapshot of the volume is being taken, and none is
// planned for a PG that is not fully in sync.
func TestRebalanceWaits(t *testing.T) {
	c, _ := startFailureNodes(t, 3)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "q", SizeBytes: 1 << 30, Replicas: 2, PGCount: 4})
	if _, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "q1", SourceRef: "q"}); err != nil {
		t.Fatal(err)
	}
	addHeartbeatNode(t, c, "node-7", "r7", 50)
	opts := RebalanceOpts{MaxMovingFraction: 1}
	if n, err := c.ReconcileRebalance(ctx, opts); err != nil || n != 0 {
		t.Fatalf("moves started during a snapshot: %d %v", n, err)
	}
	st, _ := c.PlanRebalance(ctx, opts)
	if len(st.Moves) == 0 || st.Moves[0].Blocked != "snapshot in progress" {
		t.Fatalf("plan during snapshot: %+v", st.Moves)
	}
	if _, err := c.updateSnapshot(ctx, mustSnapUUID(t, c, "q1"), func(sn *schema.Snapshot) error {
		sn.State = schema.SnapshotReady
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	// PG 0 loses a copy: it waits, the others move.
	p := s.PGs[0]
	if err := c.CommitInSync(ctx, s.UUID, s.Generation, 0, p.InSync[:1]); err != nil {
		t.Fatal(err)
	}
	if _, err := c.ReconcileRebalance(ctx, opts); err != nil {
		t.Fatal(err)
	}
	cur, _ := c.GetVolume(ctx, s.UUID)
	if len(cur.PGs[0].Pending) != 0 {
		t.Fatalf("PG 0 out of sync got a move: %+v", cur.PGs[0].Pending)
	}
}

func mustSnapUUID(t *testing.T, c *Client, name string) string {
	t.Helper()
	st, err := c.GetSnapshot(context.Background(), name)
	if err != nil {
		t.Fatal(err)
	}
	return st.UUID
}

func TestPlanPG(t *testing.T) {
	by := map[string]NodeStatus{
		"a": {Node: schema.Node{ID: "a", Admin: schema.AdminIn, WeightTB: 1}},
		"b": {Node: schema.Node{ID: "b", Admin: schema.AdminIn, WeightTB: 1}},
		"c": {Node: schema.Node{ID: "c", Admin: schema.AdminOut, WeightTB: 1}},
		"d": {Node: schema.Node{ID: "d", Admin: schema.AdminIn, WeightTB: 1}},
		"e": {Node: schema.Node{ID: "e", Admin: schema.AdminIn, WeightTB: 0}},
	}
	for _, tc := range []struct {
		cur, want        []string
		from, to, reason string
	}{
		{[]string{"a", "b"}, []string{"b", "a"}, "", "", ""},
		{[]string{"a", "c"}, []string{"a", "d"}, "c", "d", "drain"},
		{[]string{"a", "b"}, []string{"a", "d"}, "b", "d", "weight"},
		{[]string{"a", "b", "c"}, []string{"a", "d", "b"}, "c", "d", "drain"},
		{[]string{"b", "e"}, []string{"b", "d"}, "e", "d", "drain"},
		{[]string{"a"}, []string{"a", "d"}, "", "d", "repair"},
		{[]string{"a", "b", "d"}, []string{"a", "b"}, "d", "", "trim"},
	} {
		from, to, reason := planPG(tc.cur, tc.want, len(tc.want), by)
		if from != tc.from || to != tc.to || reason != tc.reason {
			t.Errorf("planPG(%v, %v) = %q %q %q, want %q %q %q", tc.cur, tc.want, from, to, reason, tc.from, tc.to, tc.reason)
		}
	}
	if maxMoving(96, 0.05) != 4 || maxMoving(10, 0.05) != 1 || maxMoving(0, 0.05) != 1 {
		t.Fatal("maxMoving")
	}
}

// Phase 3.3: every agent runs the rebalancer. Agents that plan at the same moment from
// the same count must not together start more moves than the cluster-wide limit, also
// when they pick different volumes (the move token, found by test-rebalance.sh).
func TestRebalanceConcurrentAgents(t *testing.T) {
	c, _ := startFailureNodes(t, 4)
	ctx := context.Background()
	var uuids []string
	for i := 0; i < 4; i++ {
		s := readyVolume(t, c, CreateVolumeOpts{Name: fmt.Sprintf("v%d", i), SizeBytes: 1 << 30, Replicas: 2, PGCount: 8})
		uuids = append(uuids, s.UUID)
	}
	addHeartbeatNode(t, c, "node-4", "r4", 1)
	addHeartbeatNode(t, c, "node-5", "r5", 1)
	opts := RebalanceOpts{MaxMovingFraction: 0.1} // 32 PGs: 3 at once
	limit := maxMoving(32, opts.MaxMovingFraction)
	for round := 0; round < 3; round++ {
		var wg sync.WaitGroup
		errs := make(chan error, 8)
		for i := 0; i < 8; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				if _, err := c.ReconcileRebalance(ctx, opts); err != nil {
					errs <- err
				}
			}()
		}
		wg.Wait()
		close(errs)
		for err := range errs {
			t.Fatal(err)
		}
		moving := 0
		for _, u := range uuids {
			s, err := c.GetVolume(ctx, u)
			if err != nil {
				t.Fatal(err)
			}
			for _, p := range s.PGs {
				if slices.ContainsFunc(p.Pending, func(x schema.PendingMember) bool { return x.Move }) {
					moving++
				}
			}
		}
		if moving == 0 || moving > limit {
			t.Fatalf("round %d: %d PGs moving, limit %d", round, moving, limit)
		}
	}
}
