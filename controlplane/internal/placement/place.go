package placement

import (
	"errors"
	"fmt"
	"sort"
)

// Node is a placement candidate.
type Node struct {
	ID     string
	Rack   string  // failure domain
	Weight float64 // usually usable capacity in TB; 0 = not eligible
	key    uint64
}

// ErrNotEnoughNodes is returned when fewer eligible nodes than replicas exist.
var ErrNotEnoughNodes = errors.New("placement: not enough eligible nodes")

// Result is the replica set chosen for one PG.
type Result struct {
	Members  []string // ordered by score; Members[0] is the preferred read target
	Degraded bool     // true if two members had to share a rack (fewer racks than replicas)
}

// PGKey is the HRW input for PG n of a volume.
func PGKey(volumeUUID []byte, pg uint32) uint64 {
	return Mix64(FNV1a64(volumeUUID) ^ (uint64(pg)+1)*0xd6e8feb86659fd93)
}

// Map holds the eligible nodes of a cluster, ready for placement queries.
type Map struct {
	nodes []Node
}

// NewMap builds a placement map. Nodes with weight <= 0 are ignored.
func NewMap(nodes []Node) (*Map, error) {
	m := &Map{}
	seen := map[string]bool{}
	for _, n := range nodes {
		if n.ID == "" {
			return nil, fmt.Errorf("placement: node with empty id")
		}
		if seen[n.ID] {
			return nil, fmt.Errorf("placement: duplicate node id %q", n.ID)
		}
		seen[n.ID] = true
		if n.Weight > 0 {
			n.key = FNV1a64([]byte(n.ID))
			m.nodes = append(m.nodes, n)
		}
	}
	return m, nil
}

type scored struct {
	n *Node
	s float64
}

// Place picks r members for the PG: highest HRW scores first, at most one member per
// rack. If the cluster has fewer racks than r, the rule is relaxed and the result is
// marked Degraded (spec: alert PLACEMENT_DEGRADED).
func (m *Map) Place(pgKey uint64, r int) (Result, error) {
	if r <= 0 || len(m.nodes) < r {
		return Result{}, ErrNotEnoughNodes
	}
	all := make([]scored, len(m.nodes))
	for i := range m.nodes {
		all[i] = scored{&m.nodes[i], Score(pgKey, m.nodes[i].key, m.nodes[i].Weight)}
	}
	sort.Slice(all, func(i, j int) bool {
		if all[i].s != all[j].s {
			return all[i].s > all[j].s
		}
		return all[i].n.ID < all[j].n.ID // deterministic tie-break
	})

	res := Result{Members: make([]string, 0, r)}
	used := map[string]bool{}
	racks := map[string]bool{}
	for _, c := range all {
		if len(res.Members) == r {
			break
		}
		if racks[c.n.Rack] {
			continue
		}
		racks[c.n.Rack] = true
		used[c.n.ID] = true
		res.Members = append(res.Members, c.n.ID)
	}
	for _, c := range all { // not enough racks: fill by score, flag it
		if len(res.Members) == r {
			break
		}
		if !used[c.n.ID] {
			used[c.n.ID] = true
			res.Members = append(res.Members, c.n.ID)
			res.Degraded = true
		}
	}
	return res, nil
}

// Next picks the highest-scoring eligible node not in exclude, preferring one whose
// rack is not already used by the surviving members. It is the HRW replacement choice
// for one PG; an empty rack set disables the rack preference.
func (m *Map) Next(pgKey uint64, exclude, usedRacks map[string]bool) (string, error) {
	var all []scored
	for i := range m.nodes {
		n := &m.nodes[i]
		if exclude[n.ID] {
			continue
		}
		all = append(all, scored{n, Score(pgKey, n.key, n.Weight)})
	}
	if len(all) == 0 {
		return "", ErrNotEnoughNodes
	}
	sort.Slice(all, func(i, j int) bool {
		if all[i].s != all[j].s {
			return all[i].s > all[j].s
		}
		return all[i].n.ID < all[j].n.ID
	})
	for _, c := range all {
		if !usedRacks[c.n.Rack] {
			return c.n.ID, nil
		}
	}
	return all[0].n.ID, nil
}

// VolumeKey is the HRW input for choosing the node set a volume is striped over.
func VolumeKey(volumeUUID []byte) uint64 {
	return Mix64(FNV1a64(volumeUUID) ^ 0x8cb92ba72f3d8dd7)
}

// Layout is the placement of every PG of a volume (Phase 3.1 striping).
type Layout struct {
	Nodes    []string   // every node used, in order of first appearance over PG 0, 1, ...
	PGs      [][]string // PGs[pg]: that PG's r nodes, best score first
	Degraded bool       // some PG had to put two members in one rack
}

// StripeSet returns the at most maxNodes nodes a volume is striped over: the highest
// weighted HRW scores on the volume key, spread over racks (no rack gets more than its
// share while other racks still have nodes).
func (m *Map) StripeSet(volumeKey uint64, maxNodes int) []Node {
	all := make([]scored, len(m.nodes))
	racks := map[string]bool{}
	for i := range m.nodes {
		all[i] = scored{&m.nodes[i], Score(volumeKey, m.nodes[i].key, m.nodes[i].Weight)}
		racks[m.nodes[i].Rack] = true
	}
	sort.Slice(all, func(i, j int) bool {
		if all[i].s != all[j].s {
			return all[i].s > all[j].s
		}
		return all[i].n.ID < all[j].n.ID
	})
	if maxNodes <= 0 || maxNodes >= len(all) {
		out := make([]Node, len(all))
		for i, c := range all {
			out[i] = *c.n
		}
		return out
	}
	share := (maxNodes + len(racks) - 1) / len(racks)
	perRack := map[string]int{}
	used := map[string]bool{}
	var out []Node
	for _, c := range all {
		if len(out) == maxNodes {
			break
		}
		if perRack[c.n.Rack] < share {
			perRack[c.n.Rack]++
			used[c.n.ID] = true
			out = append(out, *c.n)
		}
	}
	for _, c := range all {
		if len(out) == maxNodes {
			break
		}
		if !used[c.n.ID] {
			used[c.n.ID] = true
			out = append(out, *c.n)
		}
	}
	return out
}

// PlaceVolume places every PG of a volume: the volume's node set is StripeSet(maxNodes),
// and each PG gets r of those nodes by Place (weighted HRW with the rack rule), so the
// PGs spread over the whole set.
func (m *Map) PlaceVolume(volumeUUID []byte, pgCount uint32, r, maxNodes int) (Layout, error) {
	if pgCount == 0 {
		return Layout{}, fmt.Errorf("placement: pg count must be positive")
	}
	set, err := NewMap(m.StripeSet(VolumeKey(volumeUUID), maxNodes))
	if err != nil {
		return Layout{}, err
	}
	l := Layout{PGs: make([][]string, pgCount)}
	seen := map[string]bool{}
	for pg := uint32(0); pg < pgCount; pg++ {
		res, err := set.Place(PGKey(volumeUUID, pg), r)
		if err != nil {
			return Layout{}, err
		}
		l.PGs[pg] = res.Members
		l.Degraded = l.Degraded || res.Degraded
		for _, n := range res.Members {
			if !seen[n] {
				seen[n] = true
				l.Nodes = append(l.Nodes, n)
			}
		}
	}
	return l, nil
}

// SegmentToPG returns the PG that owns a segment of a volume.
func SegmentToPG(volumeUUID []byte, segment uint64, pgCount uint32) uint32 {
	return uint32(JumpHash(SegmentKey(volumeUUID, segment), int32(pgCount)))
}

// PGCount returns the number of PGs for a volume size (spec 3.1: 1 per 64 GiB, 1..256).
func PGCount(sizeBytes uint64) uint32 {
	const perPG = 64 << 30
	n := (sizeBytes + perPG - 1) / perPG
	if n < 1 {
		n = 1
	}
	if n > 256 {
		n = 256
	}
	return uint32(n)
}
