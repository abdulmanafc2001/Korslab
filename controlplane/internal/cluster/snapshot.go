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

	"korslab/controlplane/internal/schema"
)

// CreateSnapshotOpts are the inputs of CreateSnapshot.
type CreateSnapshotOpts struct {
	Name                  string
	SourceRef             string // source volume name or UUID
	UUID                  string // empty: a random one
	ApplicationConsistent bool   // freeze the attached host filesystem first (fsfreeze hook)
}

// SnapshotState is a snapshot with its per-node results, read at one revision.
type SnapshotState struct {
	schema.Snapshot
	Nodes   map[string]schema.SnapshotNode
	Freezes map[string]schema.SnapshotFreezeNode
}

// CreateSnapshot records a crash-consistent snapshot request for a ready volume. The
// source volume's Nexus agent freezes writes, the member agents snapshot their local
// shards, and the agent marks the snapshot ready (spec 5.10, 9).
func (c *Client) CreateSnapshot(ctx context.Context, o CreateSnapshotOpts) (schema.Snapshot, error) {
	if err := schema.ValidID(o.Name); err != nil {
		return schema.Snapshot{}, fmt.Errorf("snapshot name: %w", err)
	}
	s, err := c.GetVolume(ctx, o.SourceRef)
	if err != nil {
		return schema.Snapshot{}, err
	}
	if s.State == schema.VolDeleting {
		return schema.Snapshot{}, fmt.Errorf("volume %s is being deleted", s.Name)
	}
	if s.State != schema.VolReady || !s.Initialized {
		return schema.Snapshot{}, fmt.Errorf("volume %s is not ready", s.Name)
	}
	if s.Encrypted && s.LineageID == "" {
		return schema.Snapshot{}, fmt.Errorf("volume %s is encrypted without a lineage id", s.Name)
	}
	if o.ApplicationConsistent && s.AttachedNode == "" {
		return schema.Snapshot{}, fmt.Errorf("volume %s is not attached; fsfreeze snapshot needs a mounted filesystem", s.Name)
	}
	// The snapshot captures every member that holds an in-sync copy. Phase 2 gives every
	// PG the same member set; the union keeps this correct for per-PG members too.
	inSync := map[uint32]bool{}
	for pg := range s.PGs {
		for _, id := range s.PGs[pg].InSync {
			inSync[id] = true
		}
	}
	if len(inSync) == 0 {
		return schema.Snapshot{}, fmt.Errorf("volume %s has no in-sync member", s.Name)
	}
	var members []schema.Member
	seenNode := map[string]bool{}
	for _, m := range s.Members {
		if !inSync[m.ID] {
			continue
		}
		if seenNode[m.Node] {
			return schema.Snapshot{}, fmt.Errorf("volume %s has two in-sync members on node %s", s.Name, m.Node)
		}
		seenNode[m.Node] = true
		members = append(members, m)
	}
	sort.Slice(members, func(i, j int) bool { return members[i].ID < members[j].ID })
	if len(members) == 0 {
		return schema.Snapshot{}, fmt.Errorf("volume %s has no in-sync members in its member table", s.Name)
	}
	// Each PG's in-sync set: a member's shard snapshot is only valid for those PGs
	// (striped volumes, and any PG whose member was replaced).
	pgInSync := make([][]uint32, len(s.PGs))
	for pg := range s.PGs {
		if len(s.PGs[pg].InSync) == 0 {
			return schema.Snapshot{}, fmt.Errorf("volume %s PG %d has no in-sync member", s.Name, pg)
		}
		pgInSync[pg] = slices.Clone(s.PGs[pg].InSync)
		slices.Sort(pgInSync[pg])
	}
	if o.UUID == "" {
		o.UUID = NewUUID()
	}
	snap := schema.Snapshot{
		UUID: o.UUID, Name: o.Name, SourceUUID: s.UUID, SizeBytes: s.SizeBytes,
		Members: members, PGCount: s.PGCount, PGInSync: pgInSync, OwnerNode: s.NexusNode, Generation: s.Generation,
		State: schema.SnapshotCreating, Created: time.Now().UTC().Truncate(time.Second),
		ApplicationConsistent: o.ApplicationConsistent, HostNode: s.AttachedNode,
		Encrypted: s.Encrypted, LineageID: s.LineageID, LayoutUUID: s.SegmentLayout(), Replicas: s.Replicas,
	}
	if o.ApplicationConsistent {
		snap.Phase = schema.SnapshotPhaseFreezing
	}
	txn, err := c.etcd.Txn(ctx).If(
		clientv3.Compare(clientv3.CreateRevision(schema.SnapshotNameKey(snap.Name)), "=", 0),
		clientv3.Compare(clientv3.CreateRevision(schema.SnapshotKey(snap.UUID)), "=", 0),
	).Then(
		clientv3.OpPut(schema.SnapshotNameKey(snap.Name), snap.UUID),
		clientv3.OpPut(schema.SnapshotKey(snap.UUID), mustJSON(snap)),
	).Commit()
	if err != nil {
		return schema.Snapshot{}, err
	}
	if !txn.Succeeded {
		return schema.Snapshot{}, fmt.Errorf("%q: %w", snap.Name, ErrExists)
	}
	return snap, nil
}

// GetSnapshot reads a snapshot by uuid or name, with every node's result.
func (c *Client) GetSnapshot(ctx context.Context, ref string) (SnapshotState, error) {
	uuid := ref
	if get, err := c.etcd.Get(ctx, schema.SnapshotNameKey(ref)); err != nil {
		return SnapshotState{}, err
	} else if len(get.Kvs) == 1 {
		uuid = string(get.Kvs[0].Value)
	}
	get, err := c.etcd.Get(ctx, schema.SnapshotKey(uuid))
	if err != nil {
		return SnapshotState{}, err
	}
	if len(get.Kvs) == 0 {
		return SnapshotState{}, fmt.Errorf("%q: %w", ref, ErrNotFound)
	}
	var st SnapshotState
	if err := json.Unmarshal(get.Kvs[0].Value, &st.Snapshot); err != nil {
		return SnapshotState{}, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
	}
	st.Nodes = map[string]schema.SnapshotNode{}
	nodes, err := c.etcd.Get(ctx, schema.SnapshotNodesPrefix(uuid), clientv3.WithPrefix(),
		clientv3.WithRev(get.Header.Revision))
	if err != nil {
		return SnapshotState{}, err
	}
	for _, kv := range nodes.Kvs {
		var n schema.SnapshotNode
		if err := json.Unmarshal(kv.Value, &n); err != nil {
			return SnapshotState{}, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		st.Nodes[schema.IDFromKey(string(kv.Key))] = n
	}
	st.Freezes = map[string]schema.SnapshotFreezeNode{}
	freezes, err := c.etcd.Get(ctx, schema.SnapshotFreezesPrefix(uuid), clientv3.WithPrefix(),
		clientv3.WithRev(get.Header.Revision))
	if err != nil {
		return SnapshotState{}, err
	}
	for _, kv := range freezes.Kvs {
		var f schema.SnapshotFreezeNode
		if err := json.Unmarshal(kv.Value, &f); err != nil {
			return SnapshotState{}, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		st.Freezes[schema.IDFromKey(string(kv.Key))] = f
	}
	return st, nil
}

// ListSnapshots returns every snapshot record, sorted by name.
func (c *Client) ListSnapshots(ctx context.Context) ([]schema.Snapshot, error) {
	get, err := c.etcd.Get(ctx, schema.SnapshotsPrefix(), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := make([]schema.Snapshot, 0, len(get.Kvs))
	for _, kv := range get.Kvs {
		var s schema.Snapshot
		if err := json.Unmarshal(kv.Value, &s); err != nil {
			return nil, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		out = append(out, s)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}

// updateSnapshot applies fn to the snapshot record with a compare-and-swap loop.
func (c *Client) updateSnapshot(ctx context.Context, uuid string,
	fn func(*schema.Snapshot) error) (schema.Snapshot, error) {
	key := schema.SnapshotKey(uuid)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return schema.Snapshot{}, err
		}
		if len(get.Kvs) == 0 {
			return schema.Snapshot{}, fmt.Errorf("%s: %w", uuid, ErrNotFound)
		}
		var s schema.Snapshot
		if err := json.Unmarshal(get.Kvs[0].Value, &s); err != nil {
			return schema.Snapshot{}, err
		}
		if err := fn(&s); err != nil {
			return s, err
		}
		txn, err := c.etcd.Txn(ctx).
			If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
			Then(clientv3.OpPut(key, mustJSON(s))).Commit()
		if err != nil {
			return schema.Snapshot{}, err
		}
		if txn.Succeeded {
			return s, nil
		}
	}
}

// BeginSnapshotPhase moves a creating snapshot owned by owner/gen to the snapshotting
// phase, after the Nexus I/O barrier is active. pgInSync, when not nil, is the Nexus's
// in-sync set of every PG read after the barrier went up (Phase 3.4): it replaces the
// sets recorded at request time, and Members becomes the members it names. Members of
// the volume map ids to nodes. It returns the updated record.
func (c *Client) BeginSnapshotPhase(ctx context.Context, uuid, owner string, gen uint64,
	pgInSync [][]uint32, members []schema.Member) (schema.Snapshot, error) {
	return c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		if s.State != schema.SnapshotCreating || s.Phase == schema.SnapshotPhaseSnapshotting {
			return nil
		}
		if s.OwnerNode != owner || s.Generation != gen {
			return fmt.Errorf("snapshot %s is owned by %s generation %d", s.Name, s.OwnerNode, s.Generation)
		}
		if pgInSync != nil {
			layout, err := barrierLayout(s, pgInSync, members)
			if err != nil {
				return err
			}
			s.Members, s.PGInSync = layout, make([][]uint32, len(pgInSync))
			for pg, set := range pgInSync {
				s.PGInSync[pg] = slices.Clone(set)
				slices.Sort(s.PGInSync[pg])
			}
		}
		s.Phase = schema.SnapshotPhaseSnapshotting
		return nil
	})
}

// barrierLayout checks the Nexus's in-sync sets against the snapshot and returns the
// members they name, sorted by id.
func barrierLayout(s *schema.Snapshot, pgInSync [][]uint32, members []schema.Member) ([]schema.Member, error) {
	if s.PGCount != 0 && uint32(len(pgInSync)) != s.PGCount {
		return nil, fmt.Errorf("snapshot %s: the Nexus reports %d PGs, the volume had %d", s.Name, len(pgInSync), s.PGCount)
	}
	node := map[uint32]string{}
	for _, m := range members {
		node[m.ID] = m.Node
	}
	used := map[uint32]bool{}
	for pg, set := range pgInSync {
		if len(set) == 0 {
			return nil, fmt.Errorf("snapshot %s: PG %d has no in-sync member at the barrier", s.Name, pg)
		}
		for _, id := range set {
			if node[id] == "" {
				return nil, fmt.Errorf("snapshot %s: PG %d in-sync member %d has no node", s.Name, pg, id)
			}
			used[id] = true
		}
	}
	var out []schema.Member
	seen := map[string]bool{}
	for id := range used {
		if seen[node[id]] {
			return nil, fmt.Errorf("snapshot %s: two in-sync members on node %s", s.Name, node[id])
		}
		seen[node[id]] = true
		out = append(out, schema.Member{ID: id, Node: node[id]})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out, nil
}

// CompleteSnapshot ends a creating snapshot whose barrier phase is over (Phase 3.4). done
// lists the member nodes whose local snapshot was taken while the barrier held. Each PG
// keeps its in-sync members that are done; if some PG keeps none, the snapshot fails.
// Otherwise it becomes ready, Degraded when some PG lost a copy, and the members that
// are not done move to Cleanup so their agents delete whatever they created.
func (c *Client) CompleteSnapshot(ctx context.Context, uuid, owner string, done []string) (schema.Snapshot, error) {
	return c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		if s.State != schema.SnapshotCreating {
			return nil
		}
		if s.OwnerNode != owner {
			return fmt.Errorf("snapshot %s is owned by %s", s.Name, s.OwnerNode)
		}
		if s.Phase != schema.SnapshotPhaseSnapshotting {
			return fmt.Errorf("snapshot %s is not in the snapshotting phase", s.Name)
		}
		ok := map[uint32]bool{}
		var keep, drop []schema.Member
		for _, m := range s.Members {
			if slices.Contains(done, m.Node) {
				ok[m.ID] = true
				keep = append(keep, m)
			} else {
				drop = append(drop, m)
			}
		}
		sets := make([][]uint32, len(s.PGInSync))
		degraded := false
		for pg, set := range s.PGInSync {
			for _, id := range set {
				if ok[id] {
					sets[pg] = append(sets[pg], id)
				}
			}
			if len(sets[pg]) == 0 {
				s.Phase, s.State = "", schema.SnapshotFailed
				s.Error = fmt.Sprintf("PG %d: no in-sync member took its local snapshot", pg)
				return nil
			}
			degraded = degraded || len(sets[pg]) < len(set)
		}
		if len(s.PGInSync) == 0 && len(drop) > 0 { // pre-3.1 record: every member in every PG
			s.Phase, s.State = "", schema.SnapshotFailed
			s.Error = "a member did not take its local snapshot"
			return nil
		}
		s.Phase, s.State, s.Error = "", schema.SnapshotReady, ""
		if len(s.PGInSync) != 0 {
			s.PGInSync = sets
		}
		s.Members, s.Degraded = keep, degraded || len(drop) > 0
		s.Cleanup = append(s.Cleanup, drop...)
		return nil
	})
}

// FailSnapshot fails a snapshot that is still creating after maxAge, whoever owns it: its
// owner died or lost the volume before it could end it (Phase 3.4). The members' agents
// then delete the local snapshots they took. It reports whether it failed the snapshot.
func (c *Client) FailSnapshot(ctx context.Context, uuid string, maxAge time.Duration, now time.Time) (bool, error) {
	failed := false
	_, err := c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		failed = false
		if s.State != schema.SnapshotCreating || now.Sub(s.Created) < maxAge {
			return nil
		}
		s.Phase, s.State = "", schema.SnapshotFailed
		s.Error = fmt.Sprintf("not finished after %s: the owning Nexus (%s, generation %d) went away", maxAge, s.OwnerNode, s.Generation)
		failed = true
		return nil
	})
	return failed, err
}

// ReapSnapshots fails every snapshot still creating after maxAge (see FailSnapshot) and
// ends the cleanup of ready snapshots whose cleanup members are done.
func (c *Client) ReapSnapshots(ctx context.Context, maxAge time.Duration) error {
	snaps, err := c.ListSnapshots(ctx)
	if err != nil {
		return err
	}
	now := time.Now().UTC()
	var errs []error
	for _, st := range snaps {
		switch {
		case st.State == schema.SnapshotCreating && now.Sub(st.Created) >= maxAge:
			if _, err := c.FailSnapshot(ctx, st.UUID, maxAge, now); err != nil && !errors.Is(err, ErrNotFound) {
				errs = append(errs, err)
			}
		case st.State == schema.SnapshotReady && len(st.Cleanup) > 0:
			if err := c.finishSnapshotCleanup(ctx, st.UUID); err != nil && !errors.Is(err, ErrNotFound) {
				errs = append(errs, err)
			}
		case st.State == schema.SnapshotDeleting || st.State == schema.SnapshotFailed:
			if err := c.finishSnapshotDelete(ctx, st.UUID); err != nil {
				errs = append(errs, err)
			}
		}
	}
	return errors.Join(errs...)
}

// FinishSnapshotCleanup is called by a cleanup member's agent after it deleted its local
// snapshot of a ready snapshot and recorded Deleted.
func (c *Client) FinishSnapshotCleanup(ctx context.Context, uuid string) error {
	return c.finishSnapshotCleanup(ctx, uuid)
}

// finishSnapshotCleanup drops the cleanup entries whose node deleted its local snapshot
// (or no longer exists), with their node records.
func (c *Client) finishSnapshotCleanup(ctx context.Context, uuid string) error {
	st, err := c.GetSnapshot(ctx, uuid)
	if err != nil {
		return err
	}
	if st.State != schema.SnapshotReady || len(st.Cleanup) == 0 {
		return nil
	}
	gone, err := c.removedNodes(ctx)
	if err != nil {
		return err
	}
	finished := map[string]bool{}
	for _, m := range st.Cleanup {
		if n, ok := st.Nodes[m.Node]; ok && n.Deleted || gone(m.Node) {
			finished[m.Node] = true
		}
	}
	if len(finished) == 0 {
		return nil
	}
	_, err = c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		s.Cleanup = slices.DeleteFunc(s.Cleanup, func(m schema.Member) bool {
			return finished[m.Node] && !slices.ContainsFunc(s.Members, func(x schema.Member) bool { return x.Node == m.Node })
		})
		return nil
	})
	if err != nil {
		return err
	}
	for node := range finished {
		if slices.ContainsFunc(st.Members, func(x schema.Member) bool { return x.Node == node }) {
			continue
		}
		if _, err := c.etcd.Delete(ctx, schema.SnapshotNodeKey(uuid, node)); err != nil {
			return err
		}
	}
	return nil
}

// removedNodes returns a test for node ids that have no membership record any more
// (korsctl node remove): such a node can never delete its local snapshots, and its
// disks are gone with it.
func (c *Client) removedNodes(ctx context.Context) (func(string) bool, error) {
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return nil, err
	}
	known := map[string]bool{}
	for _, n := range nodes {
		known[n.ID] = true
	}
	return func(id string) bool { return !known[id] }, nil
}

// FinishSnapshot records the result of snapshot creation. success moves it to ready;
// failure records the error (the member agents then clean up their local snapshots).
func (c *Client) FinishSnapshot(ctx context.Context, uuid, owner string, success bool, msg string) error {
	_, err := c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		if s.State != schema.SnapshotCreating {
			return nil
		}
		if s.OwnerNode != owner {
			return fmt.Errorf("snapshot %s is owned by %s", s.Name, s.OwnerNode)
		}
		if success && s.Phase != schema.SnapshotPhaseSnapshotting {
			return fmt.Errorf("snapshot %s is not in the snapshotting phase", s.Name)
		}
		s.Phase = ""
		if success {
			s.State, s.Error = schema.SnapshotReady, ""
		} else {
			s.State, s.Error = schema.SnapshotFailed, msg
		}
		return nil
	})
	return err
}

// PutSnapshotNode records one member's result (or deletion) for a snapshot.
func (c *Client) PutSnapshotNode(ctx context.Context, uuid, node string, n schema.SnapshotNode) error {
	if n.Node == "" {
		n.Node = node
	}
	_, err := c.etcd.Put(ctx, schema.SnapshotNodeKey(uuid, node), mustJSON(n))
	return err
}

// PutSnapshotFreeze records one CSI node plugin's fsfreeze hook result.
func (c *Client) PutSnapshotFreeze(ctx context.Context, uuid, node string, n schema.SnapshotFreezeNode) error {
	if n.Node == "" {
		n.Node = node
	}
	_, err := c.etcd.Put(ctx, schema.SnapshotFreezeKey(uuid, node), mustJSON(n))
	return err
}

// DeleteSnapshot marks a snapshot for deletion. Member agents remove their local shard
// snapshots and the last one removes the records.
func (c *Client) DeleteSnapshot(ctx context.Context, ref string) (schema.Snapshot, error) {
	st, err := c.GetSnapshot(ctx, ref)
	if err != nil {
		return schema.Snapshot{}, err
	}
	s, err := c.updateSnapshot(ctx, st.UUID, func(s *schema.Snapshot) error {
		if s.State != schema.SnapshotDeleting {
			s.State, s.Phase, s.Error = schema.SnapshotDeleting, "", ""
		}
		return nil
	})
	if err != nil {
		return s, err
	}
	return s, c.finishSnapshotDelete(ctx, st.UUID)
}

// snapshotDeleteComplete reports whether every member (and cleanup member) has deleted
// its local snapshot. A node removed from the cluster counts as done (Phase 3.4): it can
// never report, and its data went with it.
func snapshotDeleteComplete(st SnapshotState, gone func(string) bool) bool {
	for _, m := range append(slices.Clone(st.Members), st.Cleanup...) {
		n, ok := st.Nodes[m.Node]
		if (!ok || !n.Deleted) && !gone(m.Node) {
			return false
		}
	}
	return true
}

// finishSnapshotDelete removes the snapshot, its name and its node records once every
// member agent has deleted its local shard snapshot.
func (c *Client) finishSnapshotDelete(ctx context.Context, uuid string) error {
	st, err := c.GetSnapshot(ctx, uuid)
	if err != nil {
		if errors.Is(err, ErrNotFound) {
			return nil
		}
		return err
	}
	if st.State != schema.SnapshotDeleting && st.State != schema.SnapshotFailed {
		return nil
	}
	gone, err := c.removedNodes(ctx)
	if err != nil {
		return err
	}
	if !snapshotDeleteComplete(st, gone) {
		return nil
	}
	get, err := c.etcd.Get(ctx, schema.SnapshotKey(uuid))
	if err != nil || len(get.Kvs) == 0 {
		return err
	}
	txn, err := c.etcd.Txn(ctx).If(
		clientv3.Compare(clientv3.ModRevision(schema.SnapshotKey(uuid)), "=", get.Kvs[0].ModRevision),
	).Then(
		clientv3.OpDelete(schema.SnapshotKey(uuid)),
		clientv3.OpDelete(schema.SnapshotNameKey(st.Name)),
		clientv3.OpDelete(schema.SnapshotNodesPrefix(uuid), clientv3.WithPrefix()),
		clientv3.OpDelete(schema.SnapshotFreezesPrefix(uuid), clientv3.WithPrefix()),
	).Commit()
	if err != nil || !txn.Succeeded {
		return err
	}
	if st.Encrypted {
		return c.maybeDeleteKey(ctx, st.LineageID)
	}
	return nil
}

// FinishSnapshotDelete is called by a member agent after it records Deleted for its
// local snapshot, or by the owning agent after a failure.
func (c *Client) FinishSnapshotDelete(ctx context.Context, uuid string) error {
	return c.finishSnapshotDelete(ctx, uuid)
}
