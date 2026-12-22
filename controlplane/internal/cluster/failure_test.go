package cluster

import (
	"context"
	"errors"
	"fmt"
	"slices"
	"testing"
	"time"

	"korslab/controlplane/internal/schema"
)

type failureNode struct {
	cancel context.CancelFunc
	done   chan struct{}
}

func (n *failureNode) stop() {
	n.cancel()
	<-n.done
}

func startFailureNodes(t *testing.T, count int) (*Client, map[string]*failureNode) {
	t.Helper()
	c, err := Dial([]string{startEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = c.Close() })
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	nodes := map[string]*failureNode{}
	for i := 0; i < count; i++ {
		id := fmt.Sprintf("node-%d", i)
		if _, err := c.RegisterNode(ctx, schema.Node{ID: id, Rack: fmt.Sprintf("r%d", i), WeightTB: 1,
			Addr: fmt.Sprintf("10.0.0.%d:4420", i+1)}); err != nil {
			t.Fatal(err)
		}
		nctx, ncancel := context.WithCancel(ctx)
		done := make(chan struct{})
		nodes[id] = &failureNode{cancel: ncancel, done: done}
		go func(id string) {
			defer close(done)
			_ = c.Heartbeat(nctx, id, "test", 2*time.Second, nil)
		}(id)
	}
	waitFor(t, "failure test nodes up", func() bool {
		ns, err := c.ListNodes(ctx)
		if err != nil {
			return false
		}
		up := 0
		for _, n := range ns {
			if n.Up {
				up++
			}
		}
		return up == count
	})
	return c, nodes
}

func readyTestVolume(t *testing.T, c *Client, name string) VolumeState {
	t.Helper()
	v, err := c.CreateVolume(context.Background(), CreateVolumeOpts{Name: name, SizeBytes: 32 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	v, err = c.updateVolume(context.Background(), v.UUID, func(v *schema.Volume) error {
		v.Initialized, v.State, v.Generation = true, schema.VolReady, 1
		return nil
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(context.Background(), v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func TestNodeFailureGraceReplacementAndFinalize(t *testing.T) {
	c, hbs := startFailureNodes(t, 4)
	ctx := context.Background()
	v := readyTestVolume(t, c, "vol1")
	var victim schema.Member
	for _, m := range v.Members {
		if m.Node != v.NexusNode {
			victim = m
			break
		}
	}
	if victim.ID == 0 {
		t.Fatal("no non-nexus member")
	}
	if err := c.PutShard(ctx, v.UUID, schema.Shard{Node: victim.Node, ID: victim.ID, Trid: "t", Ready: true}); err != nil {
		t.Fatal(err)
	}
	hbs[victim.Node].stop()
	waitFor(t, "victim node down", func() bool {
		ns, _ := status(t, c, victim.Node)
		return !ns.Up
	})
	opts := RebuildOpts{Grace: time.Hour}
	if err := c.ReconcileFailures(ctx, opts); err != nil {
		t.Fatal(err)
	}
	if ns, _ := status(t, c, victim.Node); ns.DownSince.IsZero() {
		t.Fatal("DownSince was not recorded")
	}
	// The data plane ejects the failed member from the PG's in-sync set.
	var inSync []uint32
	for _, id := range v.PGs[0].InSync {
		if id != victim.ID {
			inSync = append(inSync, id)
		}
	}
	if err := c.CommitInSync(ctx, v.UUID, v.Generation, 0, inSync); err != nil {
		t.Fatal(err)
	}
	if err := c.ReconcileFailures(ctx, opts); err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(s.PGs[0].Pending) != 0 {
		t.Fatalf("replacement started during grace: %+v", s.PGs[0].Pending)
	}
	// Past grace: HRW replacement on the spare node, pending until in sync.
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: -1}); err != nil {
		t.Fatal(err)
	}
	s, err = c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(s.PGs[0].Pending) != 1 {
		t.Fatalf("pending = %+v, want one replacement", s.PGs[0].Pending)
	}
	pm := s.PGs[0].Pending[0]
	if pm.Replaces != victim.ID || pm.ID == victim.ID {
		t.Fatalf("pending %+v, failed member %d", pm, victim.ID)
	}
	if s.MemberNode(pm.ID) == victim.Node || s.MemberNode(pm.ID) == "" {
		t.Fatalf("replacement node %q, victim %q", s.MemberNode(pm.ID), victim.Node)
	}
	// The rebuilt member reaches in sync; the next pass retires the failed member.
	if err := c.CommitInSync(ctx, v.UUID, s.Generation, 0, append(slices.Clone(inSync), pm.ID)); err != nil {
		t.Fatal(err)
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		t.Fatal(err)
	}
	s, err = c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(s.PGs[0].Pending) != 0 || !slices.Contains(s.PGs[0].Members, pm.ID) ||
		slices.Contains(s.PGs[0].Members, victim.ID) || slices.Contains(s.PGs[0].InSync, victim.ID) {
		t.Fatalf("after finalize: members=%v in_sync=%v pending=%+v", s.PGs[0].Members, s.PGs[0].InSync, s.PGs[0].Pending)
	}
	if s.MemberNode(victim.ID) != "" || s.MemberNode(pm.ID) == "" {
		t.Fatalf("volume members after cleanup: %+v", s.Members)
	}
	// The retired member's shard record goes with it: its node is down and would never
	// remove the record itself, so a later delete would wait forever.
	for _, sh := range s.Shards {
		if sh.Node == victim.Node {
			t.Fatalf("retired member's shard record left behind: %+v", sh)
		}
	}
	// A record left by an earlier version is dropped when the volume is deleted.
	if err := c.PutShard(ctx, v.UUID, schema.Shard{Node: victim.Node, ID: victim.ID, Trid: "t", Ready: true}); err != nil {
		t.Fatal(err)
	}
	if err := c.PutShard(ctx, v.UUID, schema.Shard{Node: s.MemberNode(pm.ID), ID: pm.ID, Trid: "t", Ready: true}); err != nil {
		t.Fatal(err)
	}
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	for _, m := range s.Members {
		if err := c.RemoveShard(ctx, v.UUID, m.Node); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := c.GetVolume(ctx, v.UUID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("volume after every member removed its shard: %v, want ErrNotFound", err)
	}
}

func TestNodeFailureAutoFailoverAndPendingCancel(t *testing.T) {
	c, hbs := startFailureNodes(t, 4)
	ctx := context.Background()
	v := readyTestVolume(t, c, "vol2")
	nx := v.NexusNode
	hbs[nx].stop()
	waitFor(t, "nexus node down", func() bool {
		ns, _ := status(t, c, nx)
		return !ns.Up
	})
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour, AutoFailover: true}); err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if s.NexusNode == nx || s.Generation != v.Generation+1 {
		t.Fatalf("auto failover: nexus %q -> %q, generation %d -> %d", nx, s.NexusNode, v.Generation, s.Generation)
	}
	if ns, _ := status(t, c, s.NexusNode); !ns.Up {
		t.Fatalf("auto failover target %q is down", s.NexusNode)
	}
	// A failed non-nexus member gets a pending replacement; when it returns in time the
	// pending copy is cancelled and the original member stays.
	var victim schema.Member
	for _, m := range s.Members {
		if m.Node != s.NexusNode {
			victim = m
			break
		}
	}
	hbs[victim.Node].stop()
	waitFor(t, "member node down", func() bool {
		ns, _ := status(t, c, victim.Node)
		return !ns.Up
	})
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		t.Fatal(err)
	}
	var inSync []uint32
	for _, id := range s.PGs[0].InSync {
		if id != victim.ID {
			inSync = append(inSync, id)
		}
	}
	if err := c.CommitInSync(ctx, v.UUID, s.Generation, 0, inSync); err != nil {
		t.Fatal(err)
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: -1}); err != nil {
		t.Fatal(err)
	}
	s, _ = c.GetVolume(ctx, v.UUID)
	if len(s.PGs[0].Pending) != 1 {
		t.Fatalf("pending after grace = %+v", s.PGs[0].Pending)
	}
	// Restart the old node's heartbeat before the pending copy finishes.
	nctx, ncancel := context.WithCancel(ctx)
	done := make(chan struct{})
	hbs[victim.Node] = &failureNode{cancel: ncancel, done: done}
	go func() {
		defer close(done)
		_ = c.Heartbeat(nctx, victim.Node, "test", 2*time.Second, nil)
	}()
	waitFor(t, "old node back up", func() bool {
		ns, _ := status(t, c, victim.Node)
		return ns.Up
	})
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: time.Hour}); err != nil {
		t.Fatal(err)
	}
	s, _ = c.GetVolume(ctx, v.UUID)
	if len(s.PGs[0].Pending) != 0 {
		t.Fatalf("pending not cancelled after old node returned: %+v", s.PGs[0].Pending)
	}
	if !slices.Contains(s.PGs[0].Members, victim.ID) || s.MemberNode(victim.ID) != victim.Node {
		t.Fatalf("old member was not kept: members=%v", s.Members)
	}
}
