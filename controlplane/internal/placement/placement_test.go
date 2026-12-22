package placement

import (
	"fmt"
	"math"
	"testing"
)

func TestJumpHashRangeAndMinimalMovement(t *testing.T) {
	for k := uint64(0); k < 20000; k++ {
		key := Mix64(k)
		prev := JumpHash(key, 1)
		if prev != 0 {
			t.Fatalf("1 bucket must map to 0, got %d", prev)
		}
		for n := int32(2); n <= 64; n++ {
			b := JumpHash(key, n)
			if b < 0 || b >= n {
				t.Fatalf("out of range: key %d n %d -> %d", k, n, b)
			}
			if b != prev && b != n-1 {
				t.Fatalf("key %d moved from %d to %d when growing to %d buckets", k, prev, b, n)
			}
			prev = b
		}
	}
}

func TestJumpHashBalance(t *testing.T) {
	const n, keys = 16, 1 << 20
	var count [n]int
	for k := uint64(0); k < keys; k++ {
		count[JumpHash(Mix64(k), n)]++
	}
	mean := float64(keys) / n
	for b, c := range count {
		if d := math.Abs(float64(c)-mean) / mean; d > 0.01 {
			t.Errorf("bucket %d holds %d keys (%.2f%% off the mean)", b, c, 100*d)
		}
	}
}

func TestSegmentToPGStable(t *testing.T) {
	vol := []byte("0b5c3a5e-6a3e-4d43-9a43-0c1f6f1c7a11")
	for s := uint64(0); s < 4096; s++ {
		a, b := SegmentToPG(vol, s, 16), SegmentToPG(vol, s, 16)
		if a != b || a >= 16 {
			t.Fatalf("segment %d -> %d / %d", s, a, b)
		}
	}
}

func TestPGCount(t *testing.T) {
	cases := map[uint64]uint32{0: 1, 1: 1, 64 << 30: 1, 64<<30 + 1: 2, 1 << 40: 16, 100 << 40: 256}
	for size, want := range cases {
		if got := PGCount(size); got != want {
			t.Errorf("PGCount(%d) = %d, want %d", size, got, want)
		}
	}
}

func cluster(racks, perRack int, weights []float64) []Node {
	var ns []Node
	for r := 0; r < racks; r++ {
		for i := 0; i < perRack; i++ {
			ns = append(ns, Node{ID: fmt.Sprintf("r%d-n%d", r, i), Rack: fmt.Sprintf("rack%d", r),
				Weight: weights[i%len(weights)]})
		}
	}
	return ns
}

func placeAll(t *testing.T, m *Map, vol []byte, pgs, r int) [][]string {
	t.Helper()
	out := make([][]string, pgs)
	for pg := 0; pg < pgs; pg++ {
		res, err := m.Place(PGKey(vol, uint32(pg)), r)
		if err != nil {
			t.Fatal(err)
		}
		out[pg] = res.Members
	}
	return out
}

func TestPlaceOnePerRack(t *testing.T) {
	ns := cluster(3, 2, []float64{1})
	rack := map[string]string{}
	for _, n := range ns {
		rack[n.ID] = n.Rack
	}
	m, _ := NewMap(ns)
	for pg := uint32(0); pg < 5000; pg++ {
		res, err := m.Place(PGKey([]byte("v"), pg), 3)
		if err != nil || res.Degraded || len(res.Members) != 3 {
			t.Fatalf("pg %d: %+v %v", pg, res, err)
		}
		seen := map[string]bool{}
		for _, id := range res.Members {
			if seen[rack[id]] {
				t.Fatalf("pg %d: two members in %s: %v", pg, rack[id], res.Members)
			}
			seen[rack[id]] = true
		}
	}
}

func TestPlaceDegradedWithTwoRacks(t *testing.T) {
	m, _ := NewMap(cluster(2, 3, []float64{1}))
	res, err := m.Place(PGKey([]byte("v"), 0), 3)
	if err != nil || !res.Degraded || len(res.Members) != 3 {
		t.Fatalf("want 3 members, degraded: %+v %v", res, err)
	}
}

func TestPlaceErrors(t *testing.T) {
	m, _ := NewMap([]Node{{ID: "a", Rack: "1", Weight: 1}, {ID: "b", Rack: "2", Weight: 0}})
	if _, err := m.Place(1, 2); err != ErrNotEnoughNodes {
		t.Fatalf("want ErrNotEnoughNodes, got %v", err)
	}
	if _, err := NewMap([]Node{{ID: "a"}, {ID: "a"}}); err == nil {
		t.Fatal("duplicate ids accepted")
	}
}

// Spec 12.1 placement-simulation gates.
const (
	simPGs = 100000
	simR   = 3
)

func TestGateLoadWithinFivePercentOfWeight(t *testing.T) {
	ns := cluster(6, 5, []float64{1, 1, 2, 2, 4}) // racks of equal total weight
	m, _ := NewMap(ns)
	count := map[string]int{}
	for _, mem := range placeAll(t, m, []byte("vol-load"), simPGs, simR) {
		for _, id := range mem {
			count[id]++
		}
	}
	var sumW float64
	for _, n := range ns {
		sumW += n.Weight
	}
	worst := 0.0
	for _, n := range ns {
		want := float64(simPGs*simR) * n.Weight / sumW
		d := math.Abs(float64(count[n.ID])-want) / want
		worst = math.Max(worst, d)
		if d > 0.05 {
			t.Errorf("%s (w=%.0f): %d replicas, want %.0f (%.1f%% off)", n.ID, n.Weight, count[n.ID], want, 100*d)
		}
	}
	t.Logf("worst node deviation from weight share: %.2f%%", 100*worst)
}

func moved(before, after [][]string) int {
	n := 0
	for i := range before {
		old := map[string]bool{}
		for _, id := range before[i] {
			old[id] = true
		}
		for _, id := range after[i] {
			if !old[id] {
				n++
			}
		}
	}
	return n
}

func TestGateMovementOnAddAndRemove(t *testing.T) {
	vol := []byte("vol-move")
	base := cluster(6, 5, []float64{1, 1, 2, 2, 4})
	m0, _ := NewMap(base)
	before := placeAll(t, m0, vol, simPGs, simR)

	// Add one node of weight 2 to every rack (keeps racks balanced): 6 new nodes.
	grown := append([]Node{}, base...)
	var addW, sumW float64
	for r := 0; r < 6; r++ {
		grown = append(grown, Node{ID: fmt.Sprintf("r%d-new", r), Rack: fmt.Sprintf("rack%d", r), Weight: 2})
		addW += 2
	}
	for _, n := range grown {
		sumW += n.Weight
	}
	m1, _ := NewMap(grown)
	after := placeAll(t, m1, vol, simPGs, simR)
	minimum := float64(simPGs*simR) * addW / sumW
	got := float64(moved(before, after))
	t.Logf("add: moved %.0f replicas, theoretical minimum %.0f (%.2fx)", got, minimum, got/minimum)
	if got > 1.2*minimum {
		t.Errorf("add moved %.2fx the minimum (gate 1.2x)", got/minimum)
	}

	// Remove one node: only its replicas should move (plus rack-rule knock-ons).
	var shrunk []Node
	victim := "r2-n4"
	for _, n := range base {
		if n.ID != victim {
			shrunk = append(shrunk, n)
		}
	}
	m2, _ := NewMap(shrunk)
	after2 := placeAll(t, m2, vol, simPGs, simR)
	lost := 0
	for _, mem := range before {
		for _, id := range mem {
			if id == victim {
				lost++
			}
		}
	}
	got2 := float64(moved(before, after2))
	t.Logf("remove: moved %.0f replicas, node held %d (%.2fx)", got2, lost, got2/float64(lost))
	if got2 > 1.2*float64(lost) {
		t.Errorf("remove moved %.2fx the minimum (gate 1.2x)", got2/float64(lost))
	}
}

// The data plane's Nexus hashes the 16-byte binary volume UUID. These vectors are
// also in tests/unit/test_nexus.c; they fail if either implementation drifts.
func TestSegmentToPGParityWithC(t *testing.T) {
	vol := []byte{0x0b, 0x5c, 0x3a, 0x5e, 0x6a, 0x3e, 0x4d, 0x43,
		0x9a, 0x43, 0x0c, 0x1f, 0x6f, 0x1c, 0x7a, 0x11}
	segments := []uint64{0, 1, 2, 3, 7, 15, 16, 255, 256, 4096}
	keys := []uint64{0x36a4ef80e265da4d, 0xd2d246315fd93ddc, 0x82603a7172a1a9af,
		0x369fe085029c641a, 0x94e17aa8ca34a1a3, 0x715a0e3d160bccfe,
		0x618a2013a2343c9c, 0x9c611f77e7722bbc, 0x0649c034d21e95c9,
		0x6232d74438a64a5e}
	want16 := []uint32{1, 0, 5, 9, 6, 7, 12, 4, 4, 3}
	want256 := []uint32{215, 194, 205, 33, 24, 7, 86, 224, 37, 201}
	for i, s := range segments {
		if got := SegmentKey(vol, s); got != keys[i] {
			t.Fatalf("segment %d key %#x, want %#x", s, got, keys[i])
		}
		if got := SegmentToPG(vol, s, 16); got != want16[i] {
			t.Fatalf("segment %d -> PG %d, want %d (16 PGs)", s, got, want16[i])
		}
		if got := SegmentToPG(vol, s, 256); got != want256[i] {
			t.Fatalf("segment %d -> PG %d, want %d (256 PGs)", s, got, want256[i])
		}
	}
}

func stripeNodes(n, racks int) []Node {
	var nodes []Node
	for i := 0; i < n; i++ {
		nodes = append(nodes, Node{ID: fmt.Sprintf("node-%02d", i), Rack: fmt.Sprintf("rack-%d", i%racks), Weight: 1})
	}
	return nodes
}

// Phase 3.1: PGs of one volume spread over many nodes, each PG keeps r distinct nodes in
// distinct racks, and the result is deterministic.
func TestPlaceVolumeStripes(t *testing.T) {
	nodes := stripeNodes(8, 4)
	rack := map[string]string{}
	for _, n := range nodes {
		rack[n.ID] = n.Rack
	}
	m, err := NewMap(nodes)
	if err != nil {
		t.Fatal(err)
	}
	uuid := []byte("3f9a5c1e-6b2d-4e8f-9a7c-0d1e2f3a4b5c")
	l, err := m.PlaceVolume(uuid, 16, 3, 16)
	if err != nil {
		t.Fatal(err)
	}
	if l.Degraded {
		t.Fatal("4 racks for 3 replicas must not be degraded")
	}
	perNode := map[string]int{}
	for pg, set := range l.PGs {
		if len(set) != 3 {
			t.Fatalf("PG %d has %d members", pg, len(set))
		}
		racks := map[string]bool{}
		for _, n := range set {
			if racks[rack[n]] {
				t.Fatalf("PG %d puts two members in %s: %v", pg, rack[n], set)
			}
			racks[rack[n]] = true
			perNode[n]++
		}
		// Each PG is exactly what Place gives for it within the stripe set.
		want, _ := m.Place(PGKey(uuid, uint32(pg)), 3)
		if fmt.Sprint(want.Members) != fmt.Sprint(set) {
			t.Fatalf("PG %d: %v, Place gives %v", pg, set, want.Members)
		}
	}
	if len(perNode) < 6 || len(l.Nodes) != len(perNode) {
		t.Fatalf("volume uses %d nodes (%v), want at least 6 of 8", len(perNode), perNode)
	}
	// Nodes lists first appearances in PG order.
	seen := map[string]bool{}
	var order []string
	for _, set := range l.PGs {
		for _, n := range set {
			if !seen[n] {
				seen[n] = true
				order = append(order, n)
			}
		}
	}
	if fmt.Sprint(order) != fmt.Sprint(l.Nodes) {
		t.Fatalf("Nodes %v, want %v", l.Nodes, order)
	}
	again, _ := m.PlaceVolume(uuid, 16, 3, 16)
	if fmt.Sprint(again) != fmt.Sprint(l) {
		t.Fatal("PlaceVolume is not deterministic")
	}
}

// A volume uses at most maxNodes nodes, spread over racks, however large the cluster.
func TestPlaceVolumeNodeCap(t *testing.T) {
	m, _ := NewMap(stripeNodes(40, 4))
	for v := 0; v < 50; v++ {
		uuid := []byte(fmt.Sprintf("vol-%d", v))
		set := m.StripeSet(VolumeKey(uuid), 16)
		if len(set) != 16 {
			t.Fatalf("stripe set has %d nodes", len(set))
		}
		racks := map[string]int{}
		for _, n := range set {
			racks[n.Rack]++
		}
		for r, c := range racks {
			if c != 4 {
				t.Fatalf("volume %d: rack %s has %d of 16 nodes, want 4", v, r, c)
			}
		}
		l, err := m.PlaceVolume(uuid, 256, 3, 16)
		if err != nil {
			t.Fatal(err)
		}
		if len(l.Nodes) > 16 {
			t.Fatalf("volume %d uses %d nodes", v, len(l.Nodes))
		}
	}
	// Fewer nodes than the cap: every node is used; fewer than r: error.
	small, _ := NewMap(stripeNodes(3, 3))
	l, err := small.PlaceVolume([]byte("v"), 4, 3, 16)
	if err != nil || len(l.Nodes) != 3 {
		t.Fatalf("3-node layout %v, %v", l, err)
	}
	if _, err := small.PlaceVolume([]byte("v"), 4, 4, 16); err == nil {
		t.Fatal("4 replicas on 3 nodes must fail")
	}
	if _, err := small.PlaceVolume([]byte("v"), 0, 3, 16); err == nil {
		t.Fatal("0 PGs must fail")
	}
}
