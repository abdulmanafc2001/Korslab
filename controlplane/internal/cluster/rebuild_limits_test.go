package cluster

import (
	"context"
	"fmt"
	"slices"
	"testing"
)

// Phase 3.2: with many PGs of striped volumes losing one node at once, every reconcile pass
// keeps each node within the per-node limits (spec 5.8) counted across all volumes, the
// rebuilds spread over several target nodes, and every PG gets back to R in-sync members.
func TestRebuildLimitsManyStripedPGs(t *testing.T) {
	const (
		maxIn  = 1
		maxOut = 2
	)
	c, hbs := startFailureNodes(t, 8)
	ctx := context.Background()
	var vols []VolumeState
	nexus := map[string]bool{}
	for i := 0; i < 3; i++ {
		v := readyVolume(t, c, CreateVolumeOpts{Name: fmt.Sprintf("s%d", i), SizeBytes: 1 << 30,
			Replicas: 2, PGCount: 16})
		vols = append(vols, v)
		nexus[v.NexusNode] = true
	}
	// The victim: the non-Nexus node in the most PGs.
	load := map[string]int{}
	for _, v := range vols {
		for pg := range v.PGs {
			for _, id := range v.PGMembers(&v.PGs[pg]) {
				load[v.MemberNode(id)]++
			}
		}
	}
	victim := ""
	for n, l := range load {
		if !nexus[n] && (victim == "" || l > load[victim] || l == load[victim] && n < victim) {
			victim = n
		}
	}
	affected := load[victim]
	// 3 volumes x 16 PGs x 2 copies over 8 nodes, at most 3 of them Nexus nodes: the victim
	// is in at least 10 PGs, more than the 7 other nodes can take at one inbound slot each.
	if affected <= 7*maxIn {
		t.Fatalf("victim %s is in only %d PGs", victim, affected)
	}
	hbs[victim].stop()
	waitFor(t, "victim node down", func() bool {
		ns, _ := status(t, c, victim)
		return !ns.Up
	})
	// The data plane ejects the failed member from every PG it was in.
	for _, v := range vols {
		for pg := range v.PGs {
			p := &v.PGs[pg]
			var keep []uint32
			for _, id := range p.InSync {
				if v.MemberNode(id) != victim {
					keep = append(keep, id)
				}
			}
			if len(keep) != len(p.InSync) {
				if err := c.CommitInSync(ctx, v.UUID, v.Generation, uint32(pg), keep); err != nil {
					t.Fatal(err)
				}
			}
		}
	}

	opts := RebuildOpts{Grace: -1, MaxInbound: maxIn, MaxOutbound: maxOut}
	targets := map[string]bool{}
	maxRunning, started, deferred := 0, 0, false
	for pass := 0; ; pass++ {
		if pass > 4*affected {
			t.Fatalf("not done after %d passes", pass)
		}
		if err := c.ReconcileFailures(ctx, opts); err != nil {
			t.Fatal(err)
		}
		in, out := map[string]int{}, map[string]int{}
		running, left := 0, 0
		var done []func() error
		for i, v := range vols {
			s, err := c.GetVolume(ctx, v.UUID)
			if err != nil {
				t.Fatal(err)
			}
			vols[i] = s
			for pg := range s.PGs {
				p := &s.PGs[pg]
				pending := map[uint32]bool{}
				for _, pm := range p.Pending {
					pending[pm.ID] = true
				}
				for _, pm := range p.Pending {
					tn := s.MemberNode(pm.ID)
					if tn == victim || tn == "" {
						t.Fatalf("%s PG %d: replacement on %q", s.Name, pg, tn)
					}
					in[tn]++
					targets[tn] = true
					running++
					for _, id := range p.InSync {
						if !pending[id] {
							out[s.MemberNode(id)]++
						}
					}
					inSync := append(slices.Clone(p.InSync), pm.ID)
					uuid, gen, pgn := s.UUID, s.Generation, uint32(pg)
					done = append(done, func() error { return c.CommitInSync(ctx, uuid, gen, pgn, inSync) })
				}
				for _, id := range s.PGMembers(p) {
					if s.MemberNode(id) == victim && len(p.Pending) == 0 {
						left++ // still waiting for a rebuild slot
					}
				}
			}
		}
		for n, k := range in {
			if k > maxIn {
				t.Fatalf("pass %d: %d rebuilds into %s, limit %d", pass, k, n, maxIn)
			}
		}
		for n, k := range out {
			if k > maxOut {
				t.Fatalf("pass %d: %d rebuilds out of %s, limit %d", pass, k, n, maxOut)
			}
		}
		if running > maxRunning {
			maxRunning = running
		}
		if running > 0 && left > 0 {
			deferred = true
		}
		started += running
		if running == 0 {
			if left > 0 {
				t.Fatalf("pass %d: %d PGs wait for a slot but no rebuild runs", pass, left)
			}
			break
		}
		// Every running rebuild finishes; the next pass retires the failed members and
		// starts the next ones.
		for _, f := range done {
			if err := f(); err != nil {
				t.Fatal(err)
			}
		}
	}
	if started != affected {
		t.Fatalf("%d rebuilds started for %d affected PGs", started, affected)
	}
	if !deferred {
		t.Fatal("the limits never held a rebuild back")
	}
	if maxRunning < 2 || len(targets) < 3 {
		t.Fatalf("at most %d rebuilds at once onto %d nodes, want >= 2 and >= 3", maxRunning, len(targets))
	}
	for _, v := range vols {
		for pg := range v.PGs {
			p := &v.PGs[pg]
			members := v.PGMembers(p)
			if len(p.InSync) != 2 || len(p.Pending) != 0 || len(members) != 2 {
				t.Fatalf("%s PG %d: members %v in sync %v pending %+v", v.Name, pg, members, p.InSync, p.Pending)
			}
			for _, id := range members {
				if v.MemberNode(id) == victim {
					t.Fatalf("%s PG %d still has the failed node", v.Name, pg)
				}
			}
		}
	}
	t.Logf("victim in %d PGs: up to %d rebuilds at once onto %d nodes (limits %d in, %d out)",
		affected, maxRunning, len(targets), maxIn, maxOut)
}

// A replacement onto a node that is not a member of the volume yet takes a new member
// id; its inbound slot must still count, or the next PG in the same pass picks that node
// again beyond the limit (found as a flaky TestRebuildLimitsManyStripedPGs).
func TestRebuildLimitNewMemberNode(t *testing.T) {
	c, hbs := startFailureNodes(t, 3)
	ctx := context.Background()
	v := readyVolume(t, c, CreateVolumeOpts{Name: "nm", SizeBytes: 1 << 30, Replicas: 2, PGCount: 16})
	victim := ""
	for _, m := range v.Members {
		if m.Node != v.NexusNode && (victim == "" || m.Node < victim) {
			victim = m.Node
		}
	}
	// Three spare nodes on their own racks: none of them holds any PG of the volume.
	for i := 0; i < 3; i++ {
		addHeartbeatNode(t, c, fmt.Sprintf("spare-%d", i), fmt.Sprintf("rs%d", i), 1)
	}
	hbs[victim].stop()
	waitFor(t, "victim node down", func() bool {
		ns, _ := status(t, c, victim)
		return !ns.Up
	})
	for pg := range v.PGs {
		p := &v.PGs[pg]
		var keep []uint32
		for _, id := range p.InSync {
			if v.MemberNode(id) != victim {
				keep = append(keep, id)
			}
		}
		if len(keep) != len(p.InSync) {
			if err := c.CommitInSync(ctx, v.UUID, v.Generation, uint32(pg), keep); err != nil {
				t.Fatal(err)
			}
		}
	}
	if err := c.ReconcileFailures(ctx, RebuildOpts{Grace: -1, MaxInbound: 1, MaxOutbound: 16}); err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	in := map[string]int{}
	started := 0
	for pg := range s.PGs {
		for _, pm := range s.PGs[pg].Pending {
			in[s.MemberNode(pm.ID)]++
			started++
		}
	}
	for n, k := range in {
		if k > 1 {
			t.Fatalf("%d rebuilds into %s, limit 1 (all: %v)", k, n, in)
		}
	}
	if started < 2 {
		t.Fatalf("only %d rebuilds started: %v", started, in)
	}
}
