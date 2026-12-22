package cluster

import (
	"context"
	"errors"
	"fmt"
	"slices"
	"sync"
	"testing"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// upCluster starts etcd and n registered, heartbeating nodes in racks r0..r(n-1).
func upCluster(t *testing.T, n int) *Client {
	t.Helper()
	c, err := Dial([]string{startEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("node-%d", i)
		if _, err := c.RegisterNode(ctx, schema.Node{ID: id, Rack: fmt.Sprintf("r%d", i), WeightTB: 1,
			Addr: fmt.Sprintf("10.0.0.%d:4420", i+1)}); err != nil {
			t.Fatal(err)
		}
		go func() { _ = c.Heartbeat(ctx, id, "test", 5*time.Second, nil) }()
	}
	waitFor(t, "nodes up", func() bool {
		ns, _ := c.ListNodes(ctx)
		up := 0
		for _, s := range ns {
			if s.Up {
				up++
			}
		}
		return up == n
	})
	return c
}

func TestVolumeCreate(t *testing.T) {
	c := upCluster(t, 4)
	ctx := context.Background()

	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "vol1", SizeBytes: 100 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	if v.PGCount != 2 || v.State != schema.VolCreating || v.Generation != 0 || len(v.Members) < 3 {
		t.Fatalf("volume %+v: want 2 PGs (100 GiB) over at least 3 members, creating, generation 0", v)
	}
	nodes := map[string]bool{}
	for i, m := range v.Members {
		if m.ID != uint32(i+1) {
			t.Fatalf("member ids %+v: want 1..%d", v.Members, len(v.Members))
		}
		nodes[m.Node] = true
	}
	if len(nodes) != len(v.Members) {
		t.Fatalf("members %+v share a node", v.Members)
	}
	s, err := c.GetVolume(ctx, "vol1")
	if err != nil {
		t.Fatal(err)
	}
	if s.UUID != v.UUID || len(s.PGs) != 2 {
		t.Fatalf("get by name: %+v", s)
	}
	// Each PG has its own 3 members (striping), all in sync; every member hosts a PG and
	// the Nexus runs on a member hosting the most PGs.
	hosted := map[uint32]int{}
	for pg, p := range s.PGs {
		if len(p.Members) != 3 || !slices.Equal(p.InSync, p.Members) {
			t.Fatalf("PG %d members %v in-sync %v: want 3, all in sync", pg, p.Members, p.InSync)
		}
		seen := map[string]bool{}
		for _, id := range p.Members {
			n := v.MemberNode(id)
			if n == "" || seen[n] {
				t.Fatalf("PG %d members %v: unknown or repeated node", pg, p.Members)
			}
			seen[n] = true
			hosted[id]++
		}
	}
	most := 0
	for _, m := range v.Members {
		if hosted[m.ID] == 0 {
			t.Fatalf("member %d hosts no PG", m.ID)
		}
		most = max(most, hosted[m.ID])
	}
	if hosted[v.MemberID(v.NexusNode)] != most {
		t.Fatalf("nexus on %s hosts %d PGs, the most is %d", v.NexusNode, hosted[v.MemberID(v.NexusNode)], most)
	}
	if _, err := c.GetVolume(ctx, v.UUID); err != nil {
		t.Fatalf("get by uuid: %v", err)
	}

	// Names are unique; too few eligible nodes is refused; drained nodes are not placed on.
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "vol1", SizeBytes: 1 << 30, Replicas: 3}); !errors.Is(err, ErrExists) {
		t.Fatalf("duplicate name: %v", err)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "big", SizeBytes: 1 << 30, Replicas: 5}); err == nil {
		t.Fatal("5 replicas on 4 nodes accepted")
	}
	if err := c.SetAdmin(ctx, "node-0", schema.AdminOut); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		w, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: fmt.Sprintf("d%d", i), SizeBytes: 1 << 30, Replicas: 3})
		if err != nil {
			t.Fatal(err)
		}
		for _, m := range w.Members {
			if m.Node == "node-0" {
				t.Fatalf("volume %s placed on drained node-0", w.Name)
			}
		}
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "bad/name", SizeBytes: 1 << 30, Replicas: 1}); err == nil {
		t.Fatal("name with '/' accepted")
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "odd", SizeBytes: 1000, Replicas: 1}); err == nil {
		t.Fatal("size not a multiple of 1 MiB accepted")
	}
	vols, err := c.ListVolumes(ctx)
	if err != nil || len(vols) != 11 {
		t.Fatalf("list: %d volumes, %v (want 11)", len(vols), err)
	}
}

func TestCommitInSyncFencing(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "f", SizeBytes: 1 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.ClaimNexus(ctx, v.UUID, "someone-else"); err == nil {
		t.Fatal("claim by a node that is not the nexus node accepted")
	}
	a, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil || a.Generation != 1 {
		t.Fatalf("claim: gen %d, %v", a.Generation, err)
	}
	if err := c.MarkInitialized(ctx, v.UUID, a.Generation); err != nil {
		t.Fatal(err)
	}
	// Generation 1 ejects member 3.
	if err := c.CommitInSync(ctx, v.UUID, 1, 0, []uint32{1, 2}); err != nil {
		t.Fatal(err)
	}
	// Invalid sets are refused.
	for _, bad := range [][]uint32{{}, {1, 9}, {1, 1}} {
		if err := c.CommitInSync(ctx, v.UUID, 1, 0, bad); err == nil {
			t.Fatalf("in-sync set %v accepted", bad)
		}
	}
	if err := c.CommitInSync(ctx, v.UUID, 1, 5, []uint32{1}); err == nil {
		t.Fatal("commit to a PG that does not exist accepted")
	}
	// A restart claims generation 2: generation 1 is fenced, its commits refused.
	b, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil || b.Generation != 2 {
		t.Fatalf("second claim: gen %d, %v", b.Generation, err)
	}
	if err := c.CommitInSync(ctx, v.UUID, 1, 0, []uint32{1}); !errors.Is(err, ErrStale) {
		t.Fatalf("stale commit: %v, want ErrStale", err)
	}
	if err := c.MarkInitialized(ctx, v.UUID, 1); !errors.Is(err, ErrStale) {
		t.Fatalf("stale mark: %v", err)
	}
	s, _ := c.GetVolume(ctx, v.UUID)
	if !slices.Equal(s.PGs[0].InSync, []uint32{1, 2}) || s.PGs[0].Epoch != 1 || !s.Initialized || s.State != schema.VolReady {
		t.Fatalf("after a refused commit: %+v %+v", s.PGs[0], s.Volume)
	}
	// Generation 2 rejoins member 3.
	if err := c.CommitInSync(ctx, v.UUID, 2, 0, []uint32{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
}

// MoveNexus (failover): the old Nexus's generation is refused at once, the new node may
// claim, the old node may not; only started volumes on known nodes move.
func TestMoveNexus(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "m", SizeBytes: 1 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	other := ""
	for _, m := range v.Members {
		if m.Node != v.NexusNode {
			other = m.Node
			break
		}
	}
	if _, err := c.MoveNexus(ctx, v.Name, other); err == nil {
		t.Fatal("a volume that never started moved")
	}
	a, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.MarkInitialized(ctx, v.UUID, a.Generation); err != nil {
		t.Fatal(err)
	}
	if _, err := c.MoveNexus(ctx, v.Name, "no-such-node"); err == nil {
		t.Fatal("move to an unknown node accepted")
	}
	m, err := c.MoveNexus(ctx, v.Name, other)
	if err != nil || m.NexusNode != other || m.Generation != a.Generation+1 {
		t.Fatalf("move: %+v, %v", m, err)
	}
	// The old Nexus is fenced before the new one even starts.
	if err := c.CommitInSync(ctx, v.UUID, a.Generation, 0, []uint32{1, 2}); !errors.Is(err, ErrStale) {
		t.Fatalf("old generation's commit after the move: %v, want ErrStale", err)
	}
	if _, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode); err == nil {
		t.Fatal("the old nexus node claimed after the move")
	}
	b, err := c.ClaimNexus(ctx, v.UUID, other)
	if err != nil || b.Generation != m.Generation+1 {
		t.Fatalf("claim on the new node: %+v, %v", b, err)
	}
	if err := c.CommitInSync(ctx, v.UUID, b.Generation, 0, []uint32{1, 2}); err != nil {
		t.Fatal(err)
	}
	// Moving to where it already runs changes nothing.
	same, err := c.MoveNexus(ctx, v.Name, other)
	if err != nil || same.Generation != b.Generation {
		t.Fatalf("move to the same node: %+v, %v", same, err)
	}
	if _, err := c.DeleteVolume(ctx, v.Name); err != nil {
		t.Fatal(err)
	}
	if _, err := c.MoveNexus(ctx, v.UUID, v.NexusNode); err == nil {
		t.Fatal("a volume being deleted moved")
	}
}

// Many commits race with claims: a commit succeeds only for the generation current when
// it is applied, and every successful commit is the PG's state right after it.
func TestCommitRacesClaim(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "race", SizeBytes: 1 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode); err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	var mu sync.Mutex
	ok, stale := 0, 0
	for w := 0; w < 4; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 25; i++ {
				s, err := c.GetVolume(ctx, v.UUID)
				if err != nil {
					t.Error(err)
					return
				}
				err = c.CommitInSync(ctx, v.UUID, s.Generation, 0, []uint32{1, uint32(2 + i%2)})
				mu.Lock()
				if err == nil {
					ok++
				} else if errors.Is(err, ErrStale) {
					stale++
				} else {
					t.Error(err)
				}
				mu.Unlock()
			}
		}()
	}
	for i := 0; i < 10; i++ {
		if _, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode); err != nil {
			t.Fatal(err)
		}
	}
	wg.Wait()
	s, _ := c.GetVolume(ctx, v.UUID)
	if s.Generation != 11 || int(s.PGs[0].Epoch) != ok || ok+stale != 100 {
		t.Fatalf("gen %d epoch %d: %d ok, %d stale", s.Generation, s.PGs[0].Epoch, ok, stale)
	}
}

func TestVolumeDelete(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "del", SizeBytes: 1 << 30, Replicas: 3})
	if err != nil {
		t.Fatal(err)
	}
	for _, m := range v.Members {
		if err := c.PutShard(ctx, v.UUID, schema.Shard{Node: m.Node, ID: m.ID, Trid: "t", Ready: true}); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := c.DeleteVolume(ctx, "del"); err != nil {
		t.Fatal(err)
	}
	if _, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode); err == nil {
		t.Fatal("claim of a deleting volume accepted")
	}
	if err := c.CommitInSync(ctx, v.UUID, v.Generation, 0, []uint32{1}); !errors.Is(err, ErrStale) {
		t.Fatalf("in-sync commit on a deleting volume: %v, want ErrStale", err)
	}
	for i, m := range v.Members {
		if err := c.RemoveShard(ctx, v.UUID, m.Node); err != nil {
			t.Fatal(err)
		}
		_, err := c.GetVolume(ctx, v.UUID)
		if last := i == len(v.Members)-1; last != errors.Is(err, ErrNotFound) {
			t.Fatalf("after removing %d of 3 shards: %v", i+1, err)
		}
	}
	// The name is free again, and no PG record is left behind.
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "del", SizeBytes: 1 << 30, Replicas: 3}); err != nil {
		t.Fatal(err)
	}
	get, err := c.etcd.Get(ctx, schema.PGsPrefix(v.UUID), clientv3.WithPrefix())
	if err != nil || len(get.Kvs) != 0 {
		t.Fatalf("PG records left: %d, %v", len(get.Kvs), err)
	}
}

// A volume without shards is removed by DeleteVolume itself.
func TestDeleteWithoutShards(t *testing.T) {
	c := upCluster(t, 1)
	ctx := context.Background()
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "e", SizeBytes: 1 << 30, Replicas: 1}); err != nil {
		t.Fatal(err)
	}
	if _, err := c.DeleteVolume(ctx, "e"); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetVolume(ctx, "e"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("after delete: %v", err)
	}
}
