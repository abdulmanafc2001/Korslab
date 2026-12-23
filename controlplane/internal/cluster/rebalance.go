package cluster

import (
	"context"
	"errors"
	"fmt"
	"slices"
	"sort"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

// Phase 3.3: the make-before-break rebalancer (spec 5.9).
//
// When a node is added, drained (admin out) or reweighted, the weighted HRW placement of
// some PGs changes. The rebalancer moves those PGs one member at a time:
//
//  1. add the new node's member to the PG as pending (PendingMember.Move, Replaces = the
//     displaced member); the Nexus rebuilds it while the displaced member stays in sync;
//  2. the Nexus commits the new member into in_sync (the PG now has R+1 copies);
//  3. the failure reconciler's finalize step drops the displaced member from the PG's
//     member set; the Nexus agent then retires it (eject + remove in one step), which
//     commits the in-sync set without it;
//  4. once no PG refers to the displaced member, its volume member record goes and its
//     node's agent deletes the shard.
//
// So a PG never has fewer than R in-sync copies while data moves. At most MaxMovingFraction
// (default 5%) of all PGs in the cluster move at once, and every move takes the same per-node
// rebuild slots as a failure rebuild (spec 5.8 limits).

// DefaultMaxMovingFraction is the spec 5.9 cap on PGs moving at once, cluster-wide.
const DefaultMaxMovingFraction = 0.05

// MaxPGMembers is the data plane's member limit per PG (NVX_NEXUS_MAX_MEMBERS): a move
// needs room for one more member than the PG has.
const MaxPGMembers = 5

// RebalanceOpts controls the rebalancer.
type RebalanceOpts struct {
	MaxMovingFraction float64 // 0: DefaultMaxMovingFraction; at least one PG may always move
	MaxInbound        int     // per-node rebuild limits shared with failure rebuilds (0 = 4)
	MaxOutbound       int
}

// Move is one PG membership change the rebalancer wants (or runs).
type Move struct {
	Volume string `json:"volume"`
	UUID   string `json:"uuid"`
	PG     uint32 `json:"pg"`
	From   string `json:"from,omitempty"` // displaced node; "" when the PG lacks a member
	To     string `json:"to,omitempty"`   // new node; "" when an extra member is only dropped
	Reason string `json:"reason"`         // drain | weight | repair | trim
	// Running: the move is in progress (pending member being rebuilt). Otherwise it is
	// waiting; Blocked says why when it cannot start now.
	Running bool   `json:"running"`
	Blocked string `json:"blocked,omitempty"`
}

// RebalanceStatus is the rebalancer's view of the cluster.
type RebalanceStatus struct {
	TotalPGs  int    `json:"total_pgs"`
	MaxMoving int    `json:"max_moving"`
	Moving    int    `json:"moving"`
	Moves     []Move `json:"moves"`
	// NexusOnDrained lists volumes whose PGs have all left a drained node that still runs
	// their Nexus while a host is attached: `korsctl rvol move` relocates it (the
	// rebalancer only moves the Nexus of unattached volumes by itself).
	NexusOnDrained []string `json:"nexus_on_drained,omitempty"`
}

func (o RebalanceOpts) defaults() RebalanceOpts {
	if o.MaxMovingFraction <= 0 {
		o.MaxMovingFraction = DefaultMaxMovingFraction
	}
	if o.MaxInbound == 0 {
		o.MaxInbound = DefaultMaxRebuildIn
	}
	if o.MaxOutbound == 0 {
		o.MaxOutbound = DefaultMaxRebuildOut
	}
	return o
}

// maxMoving is how many PGs may move at once out of total.
func maxMoving(total int, fraction float64) int {
	return max(1, int(float64(total)*fraction))
}

// MaxMoving is maxMoving with the default fraction for fraction <= 0 (metrics).
func MaxMoving(total int, fraction float64) int {
	if fraction <= 0 {
		fraction = DefaultMaxMovingFraction
	}
	return maxMoving(total, fraction)
}

// placementNodes are the nodes PGs should live on: up, admin "in", positive weight. The
// failure reconciler replaces members by the same rule, so a PG rebuilt after a failure
// is already on its target. A node that goes down changes only the targets of PGs it is
// a member of (those wait: a PG with a member down never moves), and a node coming back
// gets its HRW share again through ordinary moves.
func placementNodes(nodes []NodeStatus) []placement.Node {
	var out []placement.Node
	for _, n := range nodes {
		if n.Up && n.Admin == schema.AdminIn && n.WeightTB > 0 {
			out = append(out, placement.Node{ID: n.ID, Rack: n.Rack, Weight: n.WeightTB})
		}
	}
	return out
}

// targetLayout returns each PG's HRW node set for the volume as the cluster is now, the
// same rule CreateVolume uses (stripe set of at most MaxMembers nodes, then Place per PG).
// It is keyed by the segment layout key, so a volume restored from a snapshot targets
// its source's placement: the nodes that hold its cloned shard data.
func targetLayout(v *schema.Volume, m *placement.Map) ([][]string, error) {
	l, err := m.PlaceVolume([]byte(v.SegmentLayout()), v.PGCount, v.Replicas, MaxMembers)
	if err != nil {
		return nil, err
	}
	return l.PGs, nil
}

// planPG decides the next move of one PG from its member nodes and its target nodes.
func planPG(cur, want []string, r int, byID map[string]NodeStatus) (from, to, reason string) {
	var add, drop []string
	for _, n := range want {
		if !slices.Contains(cur, n) {
			add = append(add, n)
		}
	}
	for _, n := range cur {
		if !slices.Contains(want, n) {
			drop = append(drop, n)
		}
	}
	// Drained or zero-weight nodes leave first.
	sort.SliceStable(drop, func(i, j int) bool { return drainRank(byID[drop[i]]) < drainRank(byID[drop[j]]) })
	switch {
	case len(cur) < r && len(add) > 0:
		return "", add[0], "repair"
	case len(add) > 0 && len(drop) > 0:
		reason = "weight"
		if drainRank(byID[drop[0]]) == 0 {
			reason = "drain"
		}
		return drop[0], add[0], reason
	case len(add) == 0 && len(drop) > 0 && len(cur) > r:
		return drop[0], "", "trim"
	}
	return "", "", ""
}

func drainRank(n NodeStatus) int {
	if n.ID == "" || n.Admin != schema.AdminIn || n.WeightTB <= 0 {
		return 0
	}
	return 1
}

// rebalanceVolume is one volume's input to a rebalance pass.
type rebalanceVolume struct {
	s       VolumeState
	want    [][]string // target nodes per PG; nil when the volume cannot be placed now
	blocked string     // why the whole volume waits (snapshot, expansion, Nexus down)
}

// PlanRebalance reports every move the rebalancer wants, without changing anything.
func (c *Client) PlanRebalance(ctx context.Context, opts RebalanceOpts) (RebalanceStatus, error) {
	st, _, err := c.rebalance(ctx, opts.defaults(), false)
	return st, err
}

// ReconcileRebalance starts the moves the limits allow and moves the Nexus of an
// unattached volume off a drained node once no PG uses that node. Every agent runs it;
// all changes are compare-and-swap, so concurrent agents converge. It returns the
// number of moves started.
func (c *Client) ReconcileRebalance(ctx context.Context, opts RebalanceOpts) (int, error) {
	_, started, err := c.rebalance(ctx, opts.defaults(), true)
	return started, err
}

func (c *Client) rebalance(ctx context.Context, opts RebalanceOpts, apply bool) (RebalanceStatus, int, error) {
	var st RebalanceStatus
	// Read the move token before any state: a move started by another agent after this
	// point changes it and makes this pass's moves fail their CAS (counted stale).
	tok, err := c.etcd.Get(ctx, schema.RebalanceTokenKey())
	if err != nil {
		return st, 0, err
	}
	var tokRev int64
	if len(tok.Kvs) == 1 {
		tokRev = tok.Kvs[0].ModRevision
	}
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return st, 0, err
	}
	byID := map[string]NodeStatus{}
	for _, n := range nodes {
		byID[n.ID] = n
	}
	pm, err := placement.NewMap(placementNodes(nodes))
	if err != nil {
		return st, 0, err
	}
	vols, err := c.ListVolumes(ctx)
	if err != nil {
		return st, 0, err
	}
	snaps, err := c.ListSnapshots(ctx)
	if err != nil {
		return st, 0, err
	}
	snapping := map[string]bool{}
	for _, sn := range snaps {
		if sn.State == schema.SnapshotCreating {
			snapping[sn.SourceUUID] = true
		}
	}

	ro := RebuildOpts{inbound: map[string]int{}, outbound: map[string]int{}}
	var rvs []rebalanceVolume
	for _, v := range vols {
		if v.State == schema.VolDeleting {
			continue
		}
		s, err := c.GetVolume(ctx, v.UUID)
		if err != nil {
			if errors.Is(err, ErrNotFound) {
				continue
			}
			return st, 0, err
		}
		st.TotalPGs += len(s.PGs)
		for pg := range s.PGs {
			p := &s.PGs[pg]
			moving := false
			for _, x := range p.Pending {
				ro.addPendingLoad(&s.Volume, p, x.ID)
				moving = moving || x.Move
			}
			if moving {
				st.Moving++
			}
		}
		rv := rebalanceVolume{s: s}
		switch {
		case s.State != schema.VolReady || !s.Initialized:
			rv.blocked = "volume not started"
		case s.AppliedSizeBytes != 0 && s.AppliedSizeBytes < s.SizeBytes:
			rv.blocked = "expansion in progress"
		case snapping[s.UUID]:
			rv.blocked = "snapshot in progress"
		case !byID[s.NexusNode].Up:
			rv.blocked = "nexus node down"
		}
		if want, err := targetLayout(&s.Volume, pm); err == nil {
			rv.want = want
		} else if rv.blocked == "" {
			rv.blocked = "not enough eligible nodes"
		}
		rvs = append(rvs, rv)
	}
	st.MaxMoving = maxMoving(st.TotalPGs, opts.MaxMovingFraction)

	// Running moves first, then the wanted ones in priority order.
	type cand struct {
		mv   Move
		rv   *rebalanceVolume
		prio int
	}
	var cands []cand
	for i := range rvs {
		rv := &rvs[i]
		s := &rv.s
		for pg := range s.PGs {
			p := &s.PGs[pg]
			for _, x := range p.Pending {
				if x.Move {
					st.Moves = append(st.Moves, Move{Volume: s.Name, UUID: s.UUID, PG: uint32(pg),
						From: s.MemberNode(x.Replaces), To: s.MemberNode(x.ID), Reason: "move", Running: true})
				}
			}
			if rv.want == nil {
				continue
			}
			members := s.PGMembers(p)
			cur := make([]string, 0, len(members))
			for _, id := range members {
				cur = append(cur, s.MemberNode(id))
			}
			from, to, reason := planPG(cur, rv.want[pg], s.Replicas, byID)
			if reason == "" {
				continue
			}
			mv := Move{Volume: s.Name, UUID: s.UUID, PG: uint32(pg), From: from, To: to, Reason: reason}
			prio := 1
			if reason == "drain" || reason == "repair" {
				prio = 0
			}
			cands = append(cands, cand{mv: mv, rv: rv, prio: prio})
		}
	}
	sort.SliceStable(cands, func(i, j int) bool {
		if cands[i].prio != cands[j].prio {
			return cands[i].prio < cands[j].prio
		}
		if cands[i].mv.Volume != cands[j].mv.Volume {
			return cands[i].mv.Volume < cands[j].mv.Volume
		}
		return cands[i].mv.PG < cands[j].mv.PG
	})

	started := 0
	busy := map[string]bool{} // volume uuid: a move was written this pass (re-read next pass)
	for _, cd := range cands {
		mv := cd.mv
		s := &cd.rv.s
		p := &s.PGs[mv.PG]
		mv.Blocked = cd.rv.blocked
		if mv.Blocked == "" {
			mv.Blocked = moveBlocked(s, p, mv, byID, &ro, opts)
		}
		if mv.Blocked == "" && mv.To != "" && st.Moving >= st.MaxMoving {
			mv.Blocked = fmt.Sprintf("cluster-wide limit: %d of %d PGs moving", st.Moving, st.MaxMoving)
		}
		if mv.Blocked == "" && apply && !busy[s.UUID] {
			ok, err := c.startMove(ctx, s.UUID, s.Rev, &tokRev, mv)
			if err != nil {
				return st, started, err
			}
			if ok {
				busy[s.UUID] = true
				mv.Running = mv.To != ""
				if mv.To != "" {
					st.Moving++
					started++
					c.noteMoveLoad(s, p, mv, &ro)
				}
			} else {
				mv.Blocked = "membership changed; retried next pass"
			}
		} else if mv.Blocked == "" && busy[s.UUID] {
			mv.Blocked = "another move of this volume was just started"
		}
		st.Moves = append(st.Moves, mv)
	}

	// A drained node that no PG of a volume uses any more may still run its Nexus.
	for i := range rvs {
		s := &rvs[i].s
		nx, ok := byID[s.NexusNode]
		if !ok || drainRank(nx) != 0 || !nx.Up || !s.Initialized || s.State != schema.VolReady {
			continue
		}
		if nodeInVolumePGs(s, s.NexusNode) {
			continue
		}
		if s.AttachedNode != "" {
			st.NexusOnDrained = append(st.NexusOnDrained, s.Name)
			continue
		}
		target := busiestMember(s, byID)
		if target == "" || !apply {
			continue
		}
		if _, err := c.MoveNexus(ctx, s.UUID, target); err != nil && !errors.Is(err, ErrStale) {
			return st, started, fmt.Errorf("volume %s: move nexus off drained %s: %w", s.Name, s.NexusNode, err)
		}
	}
	return st, started, nil
}

// moveBlocked says why a move cannot start now, or "".
func moveBlocked(s *VolumeState, p *schema.PG, mv Move, byID map[string]NodeStatus, ro *RebuildOpts,
	opts RebalanceOpts) string {
	if len(p.Pending) != 0 {
		return "PG has a pending member"
	}
	members := s.PGMembers(p)
	if len(p.InSync) != len(members) {
		return "PG is not fully in sync"
	}
	for _, id := range members {
		if !slices.Contains(p.InSync, id) {
			return "PG is not fully in sync"
		}
		if n := s.MemberNode(id); !byID[n].Up {
			return "member node " + n + " is down"
		}
	}
	if mv.To == "" {
		return "" // trim: nothing to copy
	}
	if !byID[mv.To].Up {
		return "target node " + mv.To + " is down"
	}
	if len(members)+1 > MaxPGMembers {
		return fmt.Sprintf("PG already has %d members (data plane limit %d)", len(members), MaxPGMembers)
	}
	if s.MemberID(mv.To) == 0 && freeMemberID(&s.Volume) == 0 {
		return fmt.Sprintf("volume uses all %d member ids", MaxMembers)
	}
	if ro.inbound[mv.To] >= opts.MaxInbound {
		return fmt.Sprintf("target %s has %d rebuilds in (limit %d)", mv.To, ro.inbound[mv.To], opts.MaxInbound)
	}
	for _, id := range p.InSync {
		if n := s.MemberNode(id); ro.outbound[n] >= opts.MaxOutbound {
			return fmt.Sprintf("source %s has %d rebuilds out (limit %d)", n, ro.outbound[n], opts.MaxOutbound)
		}
	}
	return ""
}

func (c *Client) noteMoveLoad(s *VolumeState, p *schema.PG, mv Move, ro *RebuildOpts) {
	ro.inbound[mv.To]++
	for _, id := range p.InSync {
		if n := s.MemberNode(id); n != "" {
			ro.outbound[n]++
		}
	}
}

// startMove writes one move: a pending member on the target node (a new member id if
// the node is not a member of the volume yet), or, for a trim, the extra member dropped
// from the PG's member set. It commits only if the volume is still at planRev and the
// move token at *tokRev, the state the pass planned and counted moves from; on success
// *tokRev is the token's new revision, so the same pass may start its next move.
func (c *Client) startMove(ctx context.Context, uuid string, planRev int64, tokRev *int64, mv Move) (bool, error) {
	s, err := c.readPG(ctx, uuid, mv.PG)
	if err != nil {
		return false, err
	}
	if s.volRev != planRev {
		return false, nil
	}
	s.pg = mv.PG
	if s.v.State == schema.VolDeleting || mv.PG >= s.v.PGCount || len(s.p.Pending) != 0 {
		return false, nil
	}
	members := effectiveMembers(&s.v, &s.p)
	if len(s.p.InSync) != len(members) {
		return false, nil
	}
	from := uint32(0)
	if mv.From != "" {
		from = s.v.MemberID(mv.From)
		if from == 0 || !slices.Contains(members, from) || !slices.Contains(s.p.InSync, from) {
			return false, nil
		}
	}
	v := s.v
	p := s.p
	if mv.To == "" {
		// Trim: the member leaves the member set now and stays in sync until the Nexus
		// retires it, exactly like the end of a move.
		if from == 0 || len(members) <= 1 {
			return false, nil
		}
		p.Members = slices.DeleteFunc(slices.Clone(members), func(id uint32) bool { return id == from })
	} else {
		for _, id := range members {
			if s.v.MemberNode(id) == mv.To {
				return false, nil
			}
		}
		id := v.MemberID(mv.To)
		if id == 0 {
			if id = freeMemberID(&v); id == 0 {
				return false, nil
			}
			v.Members = append(slices.Clone(v.Members), schema.Member{ID: id, Node: mv.To})
		}
		// A member id still in the in-sync set (a member retired from this PG whose
		// Nexus has not ejected it yet) cannot come back as a fresh copy.
		if slices.Contains(s.p.InSync, id) {
			return false, nil
		}
		p.Members = append(slices.Clone(members), id)
		p.Pending = []schema.PendingMember{{ID: id, Replaces: from, Move: true}}
	}
	vkey, pkey, tkey := schema.VolumeKey(v.UUID), schema.PGKey(v.UUID, mv.PG), schema.RebalanceTokenKey()
	cmp := []clientv3.Cmp{
		clientv3.Compare(clientv3.ModRevision(vkey), "=", s.volRev),
		clientv3.Compare(clientv3.ModRevision(tkey), "=", *tokRev),
	}
	if s.pgRev == 0 {
		cmp = append(cmp, clientv3.Compare(clientv3.CreateRevision(pkey), "=", 0))
	} else {
		cmp = append(cmp, clientv3.Compare(clientv3.ModRevision(pkey), "=", s.pgRev))
	}
	// The volume is always written so its ModRevision changes (see addPendingReplacement).
	txn, err := c.etcd.Txn(ctx).If(cmp...).
		Then(clientv3.OpPut(vkey, mustJSON(v)), clientv3.OpPut(pkey, mustJSON(p)),
			clientv3.OpPut(tkey, v.UUID)).Commit()
	if err != nil {
		return false, err
	}
	if txn.Succeeded {
		*tokRev = txn.Header.Revision
	}
	return txn.Succeeded, nil
}

// nodeInVolumePGs reports whether any PG of the volume still refers to node.
func nodeInVolumePGs(s *VolumeState, node string) bool {
	id := s.MemberID(node)
	if id == 0 {
		return false
	}
	for pg := range s.PGs {
		p := &s.PGs[pg]
		if slices.Contains(s.PGMembers(p), id) || slices.Contains(p.InSync, id) {
			return true
		}
		for _, x := range p.Pending {
			if x.ID == id {
				return true
			}
		}
	}
	return false
}

// busiestMember is the up, admin-in member hosting the most PGs (ties: lowest id).
func busiestMember(s *VolumeState, byID map[string]NodeStatus) string {
	best, bestN := "", 0
	for _, m := range s.Members {
		n := byID[m.Node]
		if !n.Up || drainRank(n) == 0 {
			continue
		}
		k := 0
		for pg := range s.PGs {
			if slices.Contains(s.PGMembers(&s.PGs[pg]), m.ID) {
				k++
			}
		}
		if k > bestN {
			best, bestN = m.Node, k
		}
	}
	return best
}
