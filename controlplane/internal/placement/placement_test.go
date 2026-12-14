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
