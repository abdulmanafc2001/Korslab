package cluster

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"slices"
	"sort"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

// Rebuild defaults from spec 5.8.
const (
	DefaultDownOutInterval = 10 * time.Minute
	DefaultMaxRebuildIn    = 4
	DefaultMaxRebuildOut   = 4
)

// RebuildOpts controls the node-failure reconciler.
type RebuildOpts struct {
	Grace        time.Duration // down_out_interval: wait before replacing a DOWN node
	MaxInbound   int           // PG rebuilds into one node at once (0 = default 4)
	MaxOutbound  int           // PG rebuilds out of one source node at once (0 = default 4)
	AutoFailover bool

	// rebuild load across every volume in this reconcile pass (spec 5.8: per-node limits)
	inbound  map[string]int
	outbound map[string]int
}

func (o RebuildOpts) defaults() RebuildOpts {
	if o.Grace < 0 {
		o.Grace = 0
	}
	if o.MaxInbound == 0 {
		o.MaxInbound = DefaultMaxRebuildIn
	}
	if o.MaxOutbound == 0 {
		o.MaxOutbound = DefaultMaxRebuildOut
	}
	return o
}

// markNodeDown records when a node was first seen without a liveness lease. The compare
// includes the alive key so a node that came back meanwhile is never marked.
func (c *Client) markNodeDown(ctx context.Context, id string, at time.Time) error {
	key := schema.NodeKey(id)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil || len(get.Kvs) == 0 {
			return err
		}
		var n schema.Node
		if err := json.Unmarshal(get.Kvs[0].Value, &n); err != nil {
			return err
		}
		if !n.DownSince.IsZero() {
			return nil
		}
		n.DownSince = at
		b, _ := json.Marshal(n)
		txn, err := c.etcd.Txn(ctx).If(
			clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision),
			clientv3.Compare(clientv3.CreateRevision(schema.AliveKey(id)), "=", 0),
		).Then(clientv3.OpPut(key, string(b))).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			return nil
		}
		if get, err := c.etcd.Get(ctx, schema.AliveKey(id)); err != nil || len(get.Kvs) != 0 {
			return err
		}
	}
}

// clearNodeDown forgets a failure once the node's lease is back.
func (c *Client) clearNodeDown(ctx context.Context, id string) error {
	key := schema.NodeKey(id)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil || len(get.Kvs) == 0 {
			return err
		}
		var n schema.Node
		if err := json.Unmarshal(get.Kvs[0].Value, &n); err != nil {
			return err
		}
		if n.DownSince.IsZero() {
			return nil
		}
		n.DownSince = time.Time{}
		b, _ := json.Marshal(n)
		txn, err := c.etcd.Txn(ctx).If(
			clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision),
			clientv3.Compare(clientv3.CreateRevision(schema.AliveKey(id)), ">", 0),
		).Then(clientv3.OpPut(key, string(b))).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			return nil
		}
		if get, err := c.etcd.Get(ctx, schema.AliveKey(id)); err != nil || len(get.Kvs) == 0 {
			return err
		}
	}
}

// ReconcileFailures advances the M6 failure state machine. Every agent runs it; all
// changes are etcd compare-and-swap so concurrent agents converge on the same result.
//
//   - alive missing: record DownSince; alive back: clear it
//   - the Nexus of a started volume whose node is DOWN moves to a healthy node at once
//   - a PG keeps its failed member during the grace period (it can rejoin incrementally)
//   - after grace a down member is replaced by the PG's next HRW candidate, as pending
//   - when the pending member's in-sync CAS succeeded, the failed member is retired
func (c *Client) ReconcileFailures(ctx context.Context, opts RebuildOpts) error {
	opts = opts.defaults()
	now := time.Now().UTC()
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return err
	}
	for _, n := range nodes {
		if n.Up && !n.DownSince.IsZero() {
			if err := c.clearNodeDown(ctx, n.ID); err != nil {
				return err
			}
		} else if !n.Up && n.DownSince.IsZero() {
			if err := c.markNodeDown(ctx, n.ID, now); err != nil {
				return err
			}
		}
	}
	nodes, err = c.ListNodes(ctx)
	if err != nil {
		return err
	}
	byID := map[string]NodeStatus{}
	for _, n := range nodes {
		byID[n.ID] = n
	}

	vols, err := c.ListVolumes(ctx)
	if err != nil {
		return err
	}
	if opts.AutoFailover {
		for _, v := range vols {
			if v.State == schema.VolDeleting || !v.Initialized {
				continue
			}
			nx, ok := byID[v.NexusNode]
			if ok && nx.Up {
				continue
			}
			target := failoverTarget(v, nodes)
			if target == "" {
				continue
			}
			if _, err := c.MoveNexus(ctx, v.UUID, target); err != nil && !errors.Is(err, ErrStale) {
				c.logFailure(fmt.Errorf("volume %s: auto failover to %s: %w", v.Name, target, err))
			}
		}
		vols, err = c.ListVolumes(ctx)
		if err != nil {
			return err
		}
	}

	opts.inbound, opts.outbound = map[string]int{}, map[string]int{}
	for _, v := range vols {
		if v.State == schema.VolDeleting {
			continue
		}
		s, err := c.GetVolume(ctx, v.UUID)
		if err != nil {
			continue
		}
		for pg := range s.PGs {
			p := &s.PGs[pg]
			for _, pm := range p.Pending {
				opts.addPendingLoad(&s.Volume, p, pm.ID)
			}
		}
	}

	var errs []error
	for _, v := range vols {
		if v.State == schema.VolDeleting {
			continue
		}
		if err := c.reconcileVolumeFailures(ctx, v.UUID, byID, opts, now); err != nil {
			errs = append(errs, fmt.Errorf("volume %s: %w", v.Name, err))
		}
	}
	return errors.Join(errs...)
}

func (c *Client) logFailure(err error) {
	// Kept as a hook for callers that install a logger; reconciliation retries next pass.
	_ = err
}

func failoverTarget(v schema.Volume, nodes []NodeStatus) string {
	members := map[string]bool{}
	for _, m := range v.Members {
		if m.Node != v.NexusNode {
			members[m.Node] = true
		}
	}
	var healthy, any []string
	for _, n := range nodes {
		if !n.Up || n.Admin != schema.AdminIn || n.WeightTB <= 0 || n.ID == v.NexusNode {
			continue
		}
		any = append(any, n.ID)
		if members[n.ID] {
			healthy = append(healthy, n.ID)
		}
	}
	sort.Strings(healthy)
	sort.Strings(any)
	if len(healthy) > 0 {
		return healthy[0]
	}
	if len(any) > 0 {
		return any[0]
	}
	return ""
}

func (c *Client) reconcileVolumeFailures(ctx context.Context, uuid string, nodes map[string]NodeStatus,
	opts RebuildOpts, now time.Time) error {
	s, err := c.GetVolume(ctx, uuid)
	if err != nil {
		return err
	}
	if s.State == schema.VolDeleting {
		return nil
	}
	for pg := uint32(0); pg < uint32(len(s.PGs)); pg++ {
		if err := c.reconcilePGFailures(ctx, uuid, pg, nodes, opts, now); err != nil {
			return err
		}
	}
	return c.cleanupVolumeMembers(ctx, uuid)
}

type pgSnapshot struct {
	v      schema.Volume
	p      schema.PG
	pg     uint32
	volRev int64
	pgRev  int64 // 0 when the PG key does not exist
	allPGs []schema.PG
}

func (c *Client) readPG(ctx context.Context, uuid string, pg uint32) (pgSnapshot, error) {
	vkey, pkey := schema.VolumeKey(uuid), schema.PGKey(uuid, pg)
	get, err := c.etcd.Txn(ctx).Then(clientv3.OpGet(vkey), clientv3.OpGet(pkey)).Commit()
	if err != nil {
		return pgSnapshot{}, err
	}
	vr, pr := get.Responses[0].GetResponseRange(), get.Responses[1].GetResponseRange()
	if len(vr.Kvs) == 0 {
		return pgSnapshot{}, fmt.Errorf("%s: %w", uuid, ErrNotFound)
	}
	var s pgSnapshot
	if err := json.Unmarshal(vr.Kvs[0].Value, &s.v); err != nil {
		return s, err
	}
	s.volRev = vr.Kvs[0].ModRevision
	if len(pr.Kvs) != 0 {
		if err := json.Unmarshal(pr.Kvs[0].Value, &s.p); err != nil {
			return s, err
		}
		s.pgRev = pr.Kvs[0].ModRevision
	}
	rev := clientv3.WithRev(vr.Header.Revision)
	pgs, err := c.etcd.Get(ctx, schema.PGsPrefix(uuid), clientv3.WithPrefix(), rev)
	if err != nil {
		return s, err
	}
	s.allPGs = make([]schema.PG, s.v.PGCount)
	for _, kv := range pgs.Kvs {
		var pg schema.PG
		var n uint32
		if _, err := fmt.Sscanf(schema.IDFromKey(string(kv.Key)), "%d", &n); err == nil && n < s.v.PGCount {
			if json.Unmarshal(kv.Value, &pg) == nil {
				s.allPGs[n] = pg
			}
		}
	}
	return s, nil
}

func effectiveMembers(v *schema.Volume, p *schema.PG) []uint32 {
	if len(p.Members) != 0 {
		return slices.Clone(p.Members)
	}
	ids := make([]uint32, len(v.Members))
	for i, m := range v.Members {
		ids[i] = m.ID
	}
	return ids
}

func (c *Client) writePG(ctx context.Context, s *pgSnapshot, p schema.PG) (bool, error) {
	pkey := schema.PGKey(s.v.UUID, s.pg)
	cmp := []clientv3.Cmp{clientv3.Compare(clientv3.ModRevision(schema.VolumeKey(s.v.UUID)), "=", s.volRev)}
	if s.pgRev == 0 {
		cmp = append(cmp, clientv3.Compare(clientv3.CreateRevision(pkey), "=", 0))
	} else {
		cmp = append(cmp, clientv3.Compare(clientv3.ModRevision(pkey), "=", s.pgRev))
	}
	txn, err := c.etcd.Txn(ctx).If(cmp...).
		Then(clientv3.OpPut(schema.VolumeKey(s.v.UUID), mustJSON(s.v)),
			clientv3.OpPut(pkey, mustJSON(p))).Commit()
	if err != nil {
		return false, err
	}
	return txn.Succeeded, nil
}

// addPendingLoad records one active rebuild: the target gets an inbound slot, and every
// in-sync source (excluding other pending members) takes an outbound slot.
func (o *RebuildOpts) addPendingLoad(v *schema.Volume, p *schema.PG, pendingID uint32) {
	if n := v.MemberNode(pendingID); n != "" {
		o.inbound[n]++
	}
	pending := map[uint32]bool{}
	for _, pm := range p.Pending {
		pending[pm.ID] = true
	}
	for _, id := range p.InSync {
		if pending[id] {
			continue
		}
		if n := v.MemberNode(id); n != "" {
			o.outbound[n]++
		}
	}
}

func (o *RebuildOpts) removePendingLoad(v *schema.Volume, p *schema.PG, pm schema.PendingMember) {
	if n := v.MemberNode(pm.ID); n != "" && o.inbound[n] > 0 {
		o.inbound[n]--
	}
	pending := map[uint32]bool{}
	for _, x := range p.Pending {
		pending[x.ID] = true
	}
	for _, id := range p.InSync {
		if pending[id] {
			continue
		}
		if n := v.MemberNode(id); n != "" && o.outbound[n] > 0 {
			o.outbound[n]--
		}
	}
}

func (c *Client) reconcilePGFailures(ctx context.Context, uuid string, pg uint32, nodes map[string]NodeStatus,
	opts RebuildOpts, now time.Time) error {
	for iter := 0; iter < 16; iter++ {
		s, err := c.readPG(ctx, uuid, pg)
		if err != nil {
			return err
		}
		s.pg = pg
		if s.v.State == schema.VolDeleting || pg >= s.v.PGCount {
			return nil
		}
		// 1. A pending member reached in_sync: retire the member it replaced.
		finalized := false
		for i, pm := range s.p.Pending {
			if !slices.Contains(s.p.InSync, pm.ID) {
				continue
			}
			np := s.p
			np.Pending = append(append([]schema.PendingMember{}, np.Pending[:i]...), np.Pending[i+1:]...)
			np.Members = effectiveMembers(&s.v, &s.p)
			if pm.Replaces != 0 && pm.Replaces != pm.ID {
				np.Members = slices.DeleteFunc(np.Members, func(id uint32) bool { return id == pm.Replaces })
			}
			if !slices.Contains(np.Members, pm.ID) {
				np.Members = append(np.Members, pm.ID)
			}
			ok, err := c.writePG(ctx, &s, np)
			if err != nil {
				return err
			}
			if ok {
				opts.removePendingLoad(&s.v, &s.p, pm)
				return c.reconcilePGFailures(ctx, uuid, pg, nodes, opts, now)
			}
			finalized = true
			break
		}
		if finalized {
			continue
		}

		// 2. Cancel a pending copy when the failed member came back (and the replacement
		//    is not in sync yet), or when the replacement's target went down. A rebalancer
		//    move (Phase 3.3) replaces a healthy member, so only its target counts: it is
		//    cancelled when the target is down, drained or has no weight any more.
		cancelled := false
		for i, pm := range s.p.Pending {
			oldNode := s.v.MemberNode(pm.Replaces)
			newNode := s.v.MemberNode(pm.ID)
			oldBack := oldNode != "" && nodes[oldNode].Up
			newDown := newNode != "" && !nodes[newNode].Up
			if pm.Move {
				nn, ok := nodes[newNode]
				oldBack = false
				newDown = newNode == "" || !ok || !nn.Up || nn.Admin != schema.AdminIn || nn.WeightTB <= 0
			}
			if !oldBack && !newDown {
				continue
			}
			np := s.p
			np.Pending = append(append([]schema.PendingMember{}, np.Pending[:i]...), np.Pending[i+1:]...)
			np.Members = effectiveMembers(&s.v, &s.p)
			np.Members = slices.DeleteFunc(np.Members, func(id uint32) bool { return id == pm.ID })
			ok, err := c.writePG(ctx, &s, np)
			if err != nil {
				return err
			}
			if ok {
				opts.removePendingLoad(&s.v, &s.p, pm)
				return c.reconcilePGFailures(ctx, uuid, pg, nodes, opts, now)
			}
			cancelled = true
			break
		}
		if cancelled {
			continue
		}

		// 3. Replace a failed member after down_out_interval with the next HRW node.
		changed, err := c.maybeAddReplacement(ctx, &s, uuid, pg, nodes, opts, now)
		if err != nil {
			return err
		}
		if changed {
			continue
		}
		return nil
	}
	return fmt.Errorf("PG %d: too many concurrent membership changes", pg)
}

func (c *Client) maybeAddReplacement(ctx context.Context, s *pgSnapshot, uuid string, pg uint32,
	nodes map[string]NodeStatus, opts RebuildOpts, now time.Time) (bool, error) {
	members := effectiveMembers(&s.v, &s.p)
	for _, id := range members {
		if slices.Contains(s.p.InSync, id) {
			continue
		}
		replaced := false
		for _, pm := range s.p.Pending {
			if pm.ID == id || pm.Replaces == id {
				replaced = true
			}
		}
		if replaced {
			continue
		}
		// Replacement is only for a DOWN member past its grace period.
		n := s.v.MemberNode(id)
		ns, ok := nodes[n]
		if !ok || ns.Up || ns.DownSince.IsZero() || now.Sub(ns.DownSince) < opts.Grace {
			continue
		}
		if len(s.p.InSync) == 0 {
			continue
		}
		// Outbound limit: every in-sync source may serve the copy, so all must be below it.
		sourcable := len(s.p.InSync) > 0
		for _, sid := range s.p.InSync {
			sn := s.v.MemberNode(sid)
			if sn == "" || opts.outbound[sn] >= opts.MaxOutbound {
				sourcable = false
				break
			}
		}
		if !sourcable {
			continue
		}
		exclude := map[string]bool{}
		usedRacks := map[string]bool{}
		for _, mid := range members {
			mn := s.v.MemberNode(mid)
			exclude[mn] = true
			if mn != n {
				if nn, ok := nodes[mn]; ok {
					usedRacks[nn.Rack] = true
				}
			}
		}
		for _, pm := range s.p.Pending {
			if mn := s.v.MemberNode(pm.ID); mn != "" {
				exclude[mn] = true
			}
		}
		// With every member id taken (a striped volume uses at most MaxMembers nodes),
		// the replacement must be a node the volume already uses.
		full := freeMemberID(&s.v) == 0
		var cands []placement.Node
		for _, nn := range nodes {
			if nn.Up && nn.Admin == schema.AdminIn && nn.WeightTB > 0 && !exclude[nn.ID] &&
				(!full || s.v.MemberID(nn.ID) != 0) {
				cands = append(cands, placement.Node{ID: nn.ID, Rack: nn.Rack, Weight: nn.WeightTB})
			}
		}
		m, err := placement.NewMap(cands)
		if err != nil {
			continue
		}
		target := ""
		for {
			// The layout key: a restored volume is placed like its source, whose nodes
			// hold its cloned data (Phase 3.3 rebalancer uses the same key).
			t, err := m.Next(placement.PGKey([]byte(s.v.SegmentLayout()), pg), exclude, usedRacks)
			if err != nil {
				break
			}
			if opts.inbound[t] < opts.MaxInbound {
				target = t
				break
			}
			exclude[t] = true
		}
		if target == "" {
			continue
		}
		added, newID, err := c.addPendingReplacement(ctx, s, pg, id, target)
		if err != nil {
			return false, err
		}
		if added {
			// Count the slot against the target by name: when the target was not a member
			// of the volume yet, s.v does not know newID and the slot would be lost, so the
			// next PG in this pass could pick the same node beyond its inbound limit.
			nv := s.v
			if nv.MemberNode(newID) == "" {
				nv.Members = append(slices.Clone(nv.Members), schema.Member{ID: newID, Node: target})
			}
			opts.addPendingLoad(&nv, &s.p, newID)
			return true, nil
		}
		// Lost a race: the outer loop re-reads and decides again.
		return false, nil
	}
	return false, nil
}

// addPendingReplacement atomically adds the target node's member (new id if the node is
// not yet a member of the volume) to the PG's member set and pending list.
func (c *Client) addPendingReplacement(ctx context.Context, s *pgSnapshot, pg uint32, failed uint32, target string) (bool, uint32, error) {
	members := effectiveMembers(&s.v, &s.p)
	if !slices.Contains(members, failed) || slices.Contains(s.p.InSync, failed) {
		return false, 0, nil
	}
	for _, pm := range s.p.Pending {
		if pm.Replaces == failed || pm.ID == failed {
			return false, 0, nil
		}
		if s.v.MemberNode(pm.ID) == target {
			return false, 0, nil
		}
	}
	for _, id := range members {
		if s.v.MemberNode(id) == target {
			return false, 0, nil
		}
	}
	id := s.v.MemberID(target)
	v := s.v
	if id == 0 {
		if id = freeMemberID(&v); id == 0 {
			return false, 0, nil
		}
		v.Members = append(slices.Clone(v.Members), schema.Member{ID: id, Node: target})
	}
	p := s.p
	p.Members = slices.Clone(members)
	p.Members = append(p.Members, id)
	p.Pending = append(slices.Clone(p.Pending), schema.PendingMember{ID: id, Replaces: failed})
	vkey, pkey := schema.VolumeKey(v.UUID), schema.PGKey(v.UUID, pg)
	// Always write the volume so its ModRevision changes: volume member cleanup uses it
	// as the serialization point against a concurrent replacement on another PG.
	txn, err := c.etcd.Txn(ctx).If(
		clientv3.Compare(clientv3.ModRevision(vkey), "=", s.volRev),
		clientv3.Compare(clientv3.ModRevision(pkey), "=", s.pgRev),
	).Then(clientv3.OpPut(vkey, mustJSON(v)), clientv3.OpPut(pkey, mustJSON(p))).Commit()
	if err != nil {
		return false, 0, err
	}
	return txn.Succeeded, id, nil
}

// cleanupVolumeMembers removes member records no PG refers to any more (a replaced,
// failed member), and only for volumes whose PGs all carry explicit member sets.
func (c *Client) cleanupVolumeMembers(ctx context.Context, uuid string) error {
	for {
		s, err := c.GetVolume(ctx, uuid)
		if err != nil {
			return err
		}
		referenced := map[uint32]bool{}
		explicit := true
		for i := range s.PGs {
			p := &s.PGs[i]
			if len(p.Members) == 0 {
				explicit = false
				break
			}
			for _, id := range p.Members {
				referenced[id] = true
			}
			for _, pm := range p.Pending {
				referenced[pm.ID] = true
			}
			for _, id := range p.InSync {
				referenced[id] = true
			}
		}
		if !explicit {
			return nil
		}
		var removed []string
		v := s.Volume
		v.Members = slices.DeleteFunc(slices.Clone(v.Members), func(m schema.Member) bool {
			if referenced[m.ID] {
				return false
			}
			removed = append(removed, m.Node)
			return true
		})
		if len(removed) == 0 {
			return nil
		}
		// The removed members' shard records go with them (unless the node is still a
		// member under another id): a node that stays down never removes its own record,
		// and the volume could otherwise never finish deleting.
		var drop []clientv3.Op
		for _, node := range removed {
			if v.MemberID(node) == 0 {
				drop = append(drop, clientv3.OpDelete(schema.ShardKey(uuid, node)))
			}
		}
		ok, err := c.casVolumeAt(ctx, &v, s.Rev, drop...)
		if err != nil {
			return err
		}
		if ok {
			return nil
		}
	}
}

func (c *Client) casVolumeAt(ctx context.Context, v *schema.Volume, rev int64, extra ...clientv3.Op) (bool, error) {
	key := schema.VolumeKey(v.UUID)
	txn, err := c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.ModRevision(key), "=", rev)).
		Then(append([]clientv3.Op{clientv3.OpPut(key, mustJSON(v))}, extra...)...).Commit()
	if err != nil {
		return false, err
	}
	return txn.Succeeded, nil
}

// freeMemberID returns the lowest member id (1..MaxMembers) the volume does not use, or
// 0 if all are taken. Ids of members cleaned up after a replacement are reused, so a
// volume never runs out of ids while it has fewer than MaxMembers members.
func freeMemberID(v *schema.Volume) uint32 {
	for id := uint32(1); id <= MaxMembers; id++ {
		if v.MemberNode(id) == "" {
			return id
		}
	}
	return 0
}
