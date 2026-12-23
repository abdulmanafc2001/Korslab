package cluster

import (
	"context"
	"encoding/json"
	"slices"
	"testing"

	"korslab/controlplane/internal/schema"
)

// Fixed UUIDs keep the striped layouts of these tests deterministic.
const (
	stripeUUID  = "5a1c0e2f-3b4d-4c6e-8f70-9a1b2c3d4e5f"
	stripeUUID2 = "0b7e1d3c-5a6f-4e2d-9c8b-7a6f5e4d3c2b"
)

func readyVolume(t *testing.T, c *Client, o CreateVolumeOpts) VolumeState {
	t.Helper()
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, o)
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
			SizeBytes: o.SizeBytes}); err != nil {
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
	return s
}

func pgSetsOf(s VolumeState) [][]uint32 {
	sets := make([][]uint32, len(s.PGs))
	for pg := range s.PGs {
		sets[pg] = s.PGMembers(&s.PGs[pg])
	}
	return sets
}

// Phase 3.1: each PG gets its own R nodes, the volume spreads over more than R nodes,
// and pg_count is validated.
func TestStripedVolumeLayout(t *testing.T) {
	c := upCluster(t, 6)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "s1", UUID: stripeUUID, SizeBytes: 1 << 30,
		Replicas: 2, PGCount: 8})
	if err != nil {
		t.Fatal(err)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if s.PGCount != 8 || len(s.PGs) != 8 || s.Replicas != 2 {
		t.Fatalf("volume %+v: want 8 PGs of 2 replicas", s.Volume)
	}
	used := map[uint32]bool{}
	for pg, p := range s.PGs {
		if len(p.Members) != 2 || !slices.Equal(p.Members, p.InSync) || p.Members[0] == p.Members[1] {
			t.Fatalf("PG %d members %v in-sync %v", pg, p.Members, p.InSync)
		}
		for _, id := range p.Members {
			if s.MemberNode(id) == "" {
				t.Fatalf("PG %d names unknown member %d", pg, id)
			}
			used[id] = true
		}
	}
	if len(s.Members) <= 2 || len(used) != len(s.Members) {
		t.Fatalf("striped volume uses %d members (%d hosting PGs): want more than 2, all hosting", len(s.Members), len(used))
	}
	if uniformSets(pgSetsOf(s)) {
		t.Fatal("8 PGs on 6 nodes all got the same members")
	}

	for _, o := range []CreateVolumeOpts{
		{Name: "too-many", SizeBytes: 1 << 30, Replicas: 2, PGCount: MaxPGs + 1},
		{Name: "too-few", SizeBytes: 200 << 30, Replicas: 2, PGCount: 2}, // default is 4
	} {
		if _, err := c.CreateVolume(ctx, o); err == nil {
			t.Fatalf("%s: pg count %d accepted", o.Name, o.PGCount)
		}
	}
	d, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "default", SizeBytes: 200 << 30, Replicas: 2})
	if err != nil || d.PGCount != 4 {
		t.Fatalf("default pg count %d, %v: want 4", d.PGCount, err)
	}
}

// A striped volume keeps its PG count when it grows (Jump Hash would move existing
// segments to new PGs on other nodes); uniform volumes still gain PGs; a pending
// replacement blocks adding PGs.
func TestStripedExpand(t *testing.T) {
	c := upCluster(t, 6)
	ctx := context.Background()

	s := readyVolume(t, c, CreateVolumeOpts{Name: "s", UUID: stripeUUID, SizeBytes: 1 << 30, Replicas: 2, PGCount: 4})
	if uniformSets(pgSetsOf(s)) {
		t.Fatal("precondition: striped PG sets are uniform")
	}
	before := pgSetsOf(s)
	v, err := c.ExpandVolume(ctx, "s", 300<<30)
	if err != nil {
		t.Fatal(err)
	}
	s, _ = c.GetVolume(ctx, "s")
	if v.PGCount != 4 || s.PGCount != 4 || len(s.PGs) != 4 || s.SizeBytes != 300<<30 {
		t.Fatalf("striped expand: pg_count %d/%d, %d PG records, size %d", v.PGCount, s.PGCount, len(s.PGs), s.SizeBytes)
	}
	if !slices.EqualFunc(before, pgSetsOf(s), slices.Equal) {
		t.Fatalf("striped expand changed PG members: %v -> %v", before, pgSetsOf(s))
	}

	u := readyVolume(t, c, CreateVolumeOpts{Name: "u", SizeBytes: 1 << 30, Replicas: 2})
	if _, err := c.ExpandVolume(ctx, "u", 200<<30); err != nil {
		t.Fatal(err)
	}
	us, _ := c.GetVolume(ctx, "u")
	if us.PGCount != 4 || len(us.PGs) != 4 || !uniformSets(pgSetsOf(us)) {
		t.Fatalf("uniform expand: pg_count %d, sets %v", us.PGCount, pgSetsOf(us))
	}
	for pg := range us.PGs {
		if !slices.Equal(us.PGs[pg].InSync, u.PGs[0].Members) {
			t.Fatalf("new PG %d in-sync %v, want %v", pg, us.PGs[pg].InSync, u.PGs[0].Members)
		}
	}

	p := readyVolume(t, c, CreateVolumeOpts{Name: "p", SizeBytes: 1 << 30, Replicas: 2})
	pg0 := p.PGs[0]
	pg0.Pending = []schema.PendingMember{{ID: 9, Replaces: pg0.Members[0]}}
	if _, err := c.etcd.Put(ctx, schema.PGKey(p.UUID, 0), mustJSON(pg0)); err != nil {
		t.Fatal(err)
	}
	if v, err := c.ExpandVolume(ctx, "p", 100<<30); err != nil || v.PGCount != 1 {
		t.Fatalf("expand with a pending member: pg_count %d, %v (want 1)", v.PGCount, err)
	}
}

// Snapshots record each PG's in-sync set; a restore uses them, and old snapshots
// without them still restore with every member in every PG.
func TestStripedSnapshotRestore(t *testing.T) {
	c := upCluster(t, 6)
	ctx := context.Background()
	s := readyVolume(t, c, CreateVolumeOpts{Name: "s", UUID: stripeUUID2, SizeBytes: 1 << 30, Replicas: 2, PGCount: 8})
	// PG 1 lost a member (ejected): its shard snapshot must not be trusted for PG 1.
	kept := s.PGs[1].InSync[:1]
	if err := c.CommitInSync(ctx, s.UUID, s.Generation, 1, kept); err != nil {
		t.Fatal(err)
	}
	snap, err := c.CreateSnapshot(ctx, CreateSnapshotOpts{Name: "snap", SourceRef: s.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if snap.PGCount != 8 || len(snap.PGInSync) != 8 || snap.LayoutUUID != s.UUID {
		t.Fatalf("snapshot layout: pg_count %d, %d sets, layout %q", snap.PGCount, len(snap.PGInSync), snap.LayoutUUID)
	}
	for pg := range s.PGs {
		want := slices.Clone(s.PGs[pg].InSync)
		if pg == 1 {
			want = slices.Clone(kept)
		}
		slices.Sort(want)
		if !slices.Equal(snap.PGInSync[pg], want) {
			t.Fatalf("snapshot PG %d in-sync %v, want %v", pg, snap.PGInSync[pg], want)
		}
	}
	if _, err := c.BeginSnapshotPhase(ctx, snap.UUID, s.NexusNode, s.Generation, nil, nil); err != nil {
		t.Fatal(err)
	}
	for _, m := range snap.Members {
		if err := c.PutSnapshotNode(ctx, snap.UUID, m.Node, schema.SnapshotNode{Done: true}); err != nil {
			t.Fatal(err)
		}
	}
	if err := c.FinishSnapshot(ctx, snap.UUID, s.NexusNode, true, ""); err != nil {
		t.Fatal(err)
	}

	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "bad", SizeBytes: 1 << 30, Replicas: 2, SourceSnapshot: snap.UUID,
		PGCount: 8}); err == nil {
		t.Fatal("restore with a pg count accepted")
	}
	// A larger restore keeps the snapshot's 8 per-PG sets (not uniform, so no new PGs).
	rv, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "restored", SizeBytes: 600 << 30, Replicas: 2, SourceSnapshot: snap.UUID})
	if err != nil {
		t.Fatal(err)
	}
	rs, _ := c.GetVolume(ctx, rv.UUID)
	if rs.PGCount != 8 || len(rs.PGs) != 8 || rs.Replicas != 2 {
		t.Fatalf("restored: pg_count %d, %d PGs, replicas %d", rs.PGCount, len(rs.PGs), rs.Replicas)
	}
	// Segments map to PGs as in the source: the per-PG sets are the source's, so a new
	// hash key would send a segment's I/O to nodes that never held it.
	if rs.LayoutUUID != s.UUID || rs.SegmentLayout() != s.UUID {
		t.Fatalf("restored layout %q, want the source's %s", rs.LayoutUUID, s.UUID)
	}
	for pg := range rs.PGs {
		if !slices.Equal(rs.PGs[pg].Members, snap.PGInSync[pg]) || !slices.Equal(rs.PGs[pg].InSync, snap.PGInSync[pg]) {
			t.Fatalf("restored PG %d: members %v in-sync %v, want %v", pg, rs.PGs[pg].Members, rs.PGs[pg].InSync,
				snap.PGInSync[pg])
		}
	}

	// A snapshot from before Phase 3.1 (no per-PG record): every member in every PG.
	get, err := c.etcd.Get(ctx, schema.SnapshotKey(snap.UUID))
	if err != nil || len(get.Kvs) != 1 {
		t.Fatalf("read snapshot record: %v", err)
	}
	var old schema.Snapshot
	if err := json.Unmarshal(get.Kvs[0].Value, &old); err != nil {
		t.Fatal(err)
	}
	// A snapshot of a restored volume carries the original layout key on.
	chained := old
	chained.LayoutUUID = stripeUUID
	if _, err := c.etcd.Put(ctx, schema.SnapshotKey(snap.UUID), mustJSON(chained)); err != nil {
		t.Fatal(err)
	}
	cv, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "chained", SizeBytes: 1 << 30, Replicas: 2, SourceSnapshot: snap.UUID})
	if err != nil {
		t.Fatal(err)
	}
	if cv.SegmentLayout() != stripeUUID {
		t.Fatalf("restore of a restored volume's snapshot: layout %q, want %s", cv.SegmentLayout(), stripeUUID)
	}
	old.PGCount, old.PGInSync, old.LayoutUUID = 0, nil, ""
	if _, err := c.etcd.Put(ctx, schema.SnapshotKey(snap.UUID), mustJSON(old)); err != nil {
		t.Fatal(err)
	}
	lv, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "legacy", SizeBytes: 100 << 30, Replicas: 2, SourceSnapshot: snap.UUID})
	if err != nil {
		t.Fatal(err)
	}
	ls, _ := c.GetVolume(ctx, lv.UUID)
	if ls.PGCount != 2 || ls.SegmentLayout() != s.UUID {
		t.Fatalf("legacy restore pg_count %d layout %q, want 2 and %s", ls.PGCount, ls.SegmentLayout(), s.UUID)
	}
	all := make([]uint32, len(old.Members))
	for i, m := range old.Members {
		all[i] = m.ID
	}
	for pg := range ls.PGs {
		if !slices.Equal(ls.PGs[pg].InSync, all) {
			t.Fatalf("legacy restore PG %d in-sync %v, want %v", pg, ls.PGs[pg].InSync, all)
		}
	}
}

// Member ids are reused from the lowest free one, so a volume that once reached id 16
// can still take replacements; 0 means all 16 are taken.
func TestFreeMemberID(t *testing.T) {
	v := schema.Volume{Members: []schema.Member{{ID: 1, Node: "a"}, {ID: 2, Node: "b"}, {ID: 16, Node: "c"}}}
	if id := freeMemberID(&v); id != 3 {
		t.Fatalf("free id %d, want 3", id)
	}
	v.Members = nil
	for id := uint32(1); id <= MaxMembers; id++ {
		v.Members = append(v.Members, schema.Member{ID: id, Node: string(rune('a' + id))})
	}
	if id := freeMemberID(&v); id != 0 {
		t.Fatalf("free id %d with every id taken, want 0", id)
	}
	if v.MemberID("b") != 1 || v.MemberID("zz") != 0 {
		t.Fatal("MemberID lookup")
	}
}
