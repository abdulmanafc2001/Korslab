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
		Encrypted: s.Encrypted, LineageID: s.LineageID, LayoutUUID: s.SegmentLayout(),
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
// phase, after the Nexus I/O barrier is active.
func (c *Client) BeginSnapshotPhase(ctx context.Context, uuid, owner string, gen uint64) error {
	_, err := c.updateSnapshot(ctx, uuid, func(s *schema.Snapshot) error {
		if s.State != schema.SnapshotCreating || s.Phase == schema.SnapshotPhaseSnapshotting {
			return nil
		}
		if s.OwnerNode != owner || s.Generation != gen {
			return fmt.Errorf("snapshot %s is owned by %s generation %d", s.Name, s.OwnerNode, s.Generation)
		}
		s.Phase = schema.SnapshotPhaseSnapshotting
		return nil
	})
	return err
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

// snapshotDeleteReady reports whether every member has deleted its local snapshot.
func snapshotDeleteComplete(st SnapshotState) bool {
	if len(st.Members) == 0 {
		return true
	}
	for _, m := range st.Members {
		n, ok := st.Nodes[m.Node]
		if !ok || !n.Deleted {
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
	if !snapshotDeleteComplete(st) {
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
