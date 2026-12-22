package cluster

import (
	"context"
	"crypto/rand"
	"encoding/json"
	"errors"
	"fmt"
	"slices"
	"sort"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

// Errors of the volume operations.
var (
	ErrExists   = errors.New("volume name already in use")
	ErrNotFound = errors.New("volume not found")
	// ErrStale: the caller's generation is no longer the volume's. The Nexus that sent
	// the commit was replaced and must fence itself.
	ErrStale = errors.New("stale generation: another Nexus owns the volume")
	// ErrAttached: RWO volume is attached to a different host.
	ErrAttached = errors.New("volume is attached to another node")
)

// MaxMembers is the data plane's member limit per volume (NVX_NEXUS_MAX_MEMBERS).
const MaxMembers = 16

// CreateVolumeOpts are the inputs of CreateVolume.
type CreateVolumeOpts struct {
	Name           string
	SizeBytes      uint64
	Replicas       int
	UUID           string // empty: a random one
	NexusNode      string // empty: the first placed member (its copy is local to the Nexus)
	SourceSnapshot string // empty: a new empty volume; else clone the snapshot's shard copies
	QoS            schema.QoS
	Encrypted      bool // encrypt at rest; a restored snapshot inherits its source lineage
}

// NewUUID returns a random RFC 4122 version 4 UUID.
func NewUUID() string {
	var b [16]byte
	_, _ = rand.Read(b[:])
	b[6] = b[6]&0x0f | 0x40
	b[8] = b[8]&0x3f | 0x80
	return fmt.Sprintf("%x-%x-%x-%x-%x", b[0:4], b[4:6], b[6:8], b[8:10], b[10:16])
}

// CreateVolume places the volume on Replicas eligible nodes (up and admin "in") with
// HRW and writes the volume, its name and its PG records in one transaction. Every PG
// starts with all members in sync. Phase 2: every PG gets PG 0's member set.
// With SourceSnapshot the members are the snapshot's in-sync member layout and each
// member agent clones its local shard snapshot when it creates the new shard.
func (c *Client) CreateVolume(ctx context.Context, o CreateVolumeOpts) (schema.Volume, error) {
	if err := schema.ValidID(o.Name); err != nil {
		return schema.Volume{}, fmt.Errorf("volume name: %w", err)
	}
	if o.Replicas < 1 || o.Replicas > MaxMembers {
		return schema.Volume{}, fmt.Errorf("replicas must be 1-%d", MaxMembers)
	}
	if o.SizeBytes == 0 || o.SizeBytes%(1<<20) != 0 {
		return schema.Volume{}, fmt.Errorf("size must be a positive multiple of 1 MiB")
	}
	if err := o.QoS.Validate(); err != nil {
		return schema.Volume{}, err
	}
	if o.UUID == "" {
		o.UUID = NewUUID()
	}
	var snap *schema.Snapshot
	if o.SourceSnapshot != "" {
		st, err := c.GetSnapshot(ctx, o.SourceSnapshot)
		if err != nil {
			return schema.Volume{}, fmt.Errorf("source snapshot: %w", err)
		}
		if st.State != schema.SnapshotReady {
			return schema.Volume{}, fmt.Errorf("snapshot %s is %s, not ready", st.Name, st.State)
		}
		if o.SizeBytes < st.SizeBytes {
			return schema.Volume{}, fmt.Errorf("size %d is smaller than snapshot %s (%d)", o.SizeBytes, st.Name, st.SizeBytes)
		}
		snap = &st.Snapshot
	}

	encrypted, lineageID := false, ""
	var newKey *schema.KeyRecord
	if snap != nil {
		if o.Encrypted && !snap.Encrypted {
			return schema.Volume{}, fmt.Errorf("snapshot %s is not encrypted", snap.Name)
		}
		encrypted, lineageID = snap.Encrypted, snap.LineageID
		if encrypted {
			if lineageID == "" {
				return schema.Volume{}, fmt.Errorf("snapshot %s is encrypted without a lineage id", snap.Name)
			}
			if _, err := c.GetKeyRecord(ctx, lineageID); err != nil {
				return schema.Volume{}, fmt.Errorf("snapshot key: %w", err)
			}
		}
	} else if o.Encrypted {
		if c.keys == nil {
			return schema.Volume{}, ErrKeyProvider
		}
		encrypted, lineageID = true, o.UUID
		dek, err := keys.GenerateDEK()
		if err != nil {
			return schema.Volume{}, fmt.Errorf("generate DEK: %w", err)
		}
		wrapped, kekID, err := c.keys.Wrap(dek, lineageID)
		keys.ZeroBytes(dek)
		if err != nil {
			return schema.Volume{}, fmt.Errorf("wrap DEK: %w", err)
		}
		if len(wrapped) == 0 || kekID == "" {
			return schema.Volume{}, fmt.Errorf("key provider returned an empty wrapped DEK")
		}
		newKey = &schema.KeyRecord{LineageID: lineageID, KEKID: kekID, WrappedDEK: wrapped,
			Created: time.Now().UTC().Truncate(time.Second)}
	}

	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return schema.Volume{}, err
	}
	var cand []placement.Node
	up := map[string]bool{}
	for _, n := range nodes {
		if n.Up && n.Admin == schema.AdminIn {
			cand = append(cand, placement.Node{ID: n.ID, Rack: n.Rack, Weight: n.WeightTB})
			up[n.ID] = true
		}
	}
	var members []schema.Member
	var replicas int
	var pgCount uint32
	if snap != nil {
		members = slices.Clone(snap.Members)
		if len(members) == 0 || len(members) > MaxMembers {
			return schema.Volume{}, fmt.Errorf("snapshot %s has %d members (1-%d supported)", snap.Name, len(members), MaxMembers)
		}
		seenNode := map[string]bool{}
		for _, m := range members {
			if m.Node == "" || seenNode[m.Node] {
				return schema.Volume{}, fmt.Errorf("snapshot %s has an invalid member layout", snap.Name)
			}
			seenNode[m.Node] = true
		}
		replicas = len(members)
		pgCount = placement.PGCount(o.SizeBytes)
	} else {
		m, err := placement.NewMap(cand)
		if err != nil {
			return schema.Volume{}, err
		}
		res, err := m.Place(placement.PGKey([]byte(o.UUID), 0), o.Replicas)
		if err != nil {
			return schema.Volume{}, fmt.Errorf("%w: %d eligible (up and in), %d needed", err, len(cand), o.Replicas)
		}
		for i, node := range res.Members {
			members = append(members, schema.Member{ID: uint32(i + 1), Node: node})
		}
		replicas = o.Replicas
		pgCount = placement.PGCount(o.SizeBytes)
	}
	if o.NexusNode == "" {
		if snap != nil {
			for _, m := range members {
				if up[m.Node] {
					o.NexusNode = m.Node
					break
				}
			}
			if o.NexusNode == "" {
				return schema.Volume{}, fmt.Errorf("no snapshot member is up and in")
			}
		} else {
			o.NexusNode = members[0].Node
		}
	} else if !up[o.NexusNode] {
		return schema.Volume{}, fmt.Errorf("nexus node %q is not up and in", o.NexusNode)
	}
	v := schema.Volume{
		UUID: o.UUID, Name: o.Name, SizeBytes: o.SizeBytes, Replicas: replicas,
		PGCount: pgCount, Members: members, NexusNode: o.NexusNode, State: schema.VolCreating,
		Created: time.Now().UTC().Truncate(time.Second), AppliedSizeBytes: o.SizeBytes,
		Encrypted: encrypted, LineageID: lineageID,
	}
	if snap != nil {
		v.SourceSnapshot = snap.UUID
	}
	v.SetQoS(o.QoS)
	ids := make([]uint32, len(members))
	for i, m := range members {
		ids[i] = m.ID
	}
	ops := []clientv3.Op{
		clientv3.OpPut(schema.NameKey(v.Name), v.UUID),
		clientv3.OpPut(schema.VolumeKey(v.UUID), mustJSON(v)),
	}
	for pg := uint32(0); pg < v.PGCount; pg++ {
		ops = append(ops, clientv3.OpPut(schema.PGKey(v.UUID, pg), mustJSON(schema.PG{Members: slices.Clone(ids), InSync: slices.Clone(ids)})))
	}
	cmps := []clientv3.Cmp{
		clientv3.Compare(clientv3.CreateRevision(schema.NameKey(v.Name)), "=", 0),
		clientv3.Compare(clientv3.CreateRevision(schema.VolumeKey(v.UUID)), "=", 0),
	}
	if newKey != nil {
		ops = append(ops, clientv3.OpPut(schema.KeyRecordKey(lineageID), mustJSON(*newKey)))
		cmps = append(cmps, clientv3.Compare(clientv3.CreateRevision(schema.KeyRecordKey(lineageID)), "=", 0))
	} else if encrypted {
		cmps = append(cmps, clientv3.Compare(clientv3.CreateRevision(schema.KeyRecordKey(lineageID)), ">", 0))
	}
	txn, err := c.etcd.Txn(ctx).If(cmps...).Then(ops...).Commit()
	if err != nil {
		return schema.Volume{}, err
	}
	if !txn.Succeeded {
		return schema.Volume{}, fmt.Errorf("%q: %w", v.Name, ErrExists)
	}
	return v, nil
}

// VolumeState is a volume with its PG and shard records, read at one revision.
type VolumeState struct {
	schema.Volume
	PGs    []schema.PG    // index = PG number
	Shards []schema.Shard // sorted by member id
	Rev    int64          // volume record's ModRevision
}

// GetVolume reads a volume by uuid or name.
func (c *Client) GetVolume(ctx context.Context, ref string) (VolumeState, error) {
	uuid := ref
	if get, err := c.etcd.Get(ctx, schema.NameKey(ref)); err != nil {
		return VolumeState{}, err
	} else if len(get.Kvs) == 1 {
		uuid = string(get.Kvs[0].Value)
	}
	get, err := c.etcd.Get(ctx, schema.VolumeKey(uuid))
	if err != nil {
		return VolumeState{}, err
	}
	if len(get.Kvs) == 0 {
		return VolumeState{}, fmt.Errorf("%q: %w", ref, ErrNotFound)
	}
	var s VolumeState
	if err := json.Unmarshal(get.Kvs[0].Value, &s.Volume); err != nil {
		return VolumeState{}, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
	}
	s.Rev = get.Kvs[0].ModRevision
	rev := clientv3.WithRev(get.Header.Revision)
	pgs, err := c.etcd.Get(ctx, schema.PGsPrefix(uuid), clientv3.WithPrefix(), rev)
	if err != nil {
		return VolumeState{}, err
	}
	s.PGs = make([]schema.PG, s.PGCount)
	for _, kv := range pgs.Kvs {
		var pg schema.PG
		var n uint32
		if _, err := fmt.Sscanf(schema.IDFromKey(string(kv.Key)), "%d", &n); err != nil || n >= s.PGCount {
			continue
		}
		if err := json.Unmarshal(kv.Value, &pg); err != nil {
			return VolumeState{}, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		s.PGs[n] = pg
	}
	sh, err := c.etcd.Get(ctx, schema.ShardsPrefix(uuid), clientv3.WithPrefix(), rev)
	if err != nil {
		return VolumeState{}, err
	}
	for _, kv := range sh.Kvs {
		var x schema.Shard
		if json.Unmarshal(kv.Value, &x) == nil {
			s.Shards = append(s.Shards, x)
		}
	}
	sort.Slice(s.Shards, func(i, j int) bool { return s.Shards[i].ID < s.Shards[j].ID })
	return s, nil
}

// ListVolumes returns every volume record, sorted by name.
func (c *Client) ListVolumes(ctx context.Context) ([]schema.Volume, error) {
	get, err := c.etcd.Get(ctx, schema.VolumesPrefix(), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := make([]schema.Volume, 0, len(get.Kvs))
	for _, kv := range get.Kvs {
		var v schema.Volume
		if err := json.Unmarshal(kv.Value, &v); err != nil {
			return nil, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		out = append(out, v)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}

// updateVolume applies fn to the volume record with a compare-and-swap loop. fn may
// refuse (its error is returned) or change the record.
func (c *Client) updateVolume(ctx context.Context, uuid string, fn func(v *schema.Volume) error,
	extra func(v *schema.Volume) []clientv3.Op) (schema.Volume, error) {
	key := schema.VolumeKey(uuid)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return schema.Volume{}, err
		}
		if len(get.Kvs) == 0 {
			return schema.Volume{}, fmt.Errorf("%s: %w", uuid, ErrNotFound)
		}
		var v schema.Volume
		if err := json.Unmarshal(get.Kvs[0].Value, &v); err != nil {
			return schema.Volume{}, err
		}
		if err := fn(&v); err != nil {
			return v, err
		}
		ops := []clientv3.Op{clientv3.OpPut(key, mustJSON(v))}
		if extra != nil {
			ops = append(ops, extra(&v)...)
		}
		txn, err := c.etcd.Txn(ctx).
			If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
			Then(ops...).Commit()
		if err != nil {
			return schema.Volume{}, err
		}
		if txn.Succeeded {
			return v, nil
		}
	}
}

// ClaimNexus makes node the volume's Nexus for a new generation: every in-sync commit
// of an earlier Nexus instance is refused from now on. Called by the Nexus node's agent
// before it starts the Nexus (each start, including restarts).
func (c *Client) ClaimNexus(ctx context.Context, uuid, node string) (schema.Volume, error) {
	return c.updateVolume(ctx, uuid, func(v *schema.Volume) error {
		if v.State == schema.VolDeleting {
			return fmt.Errorf("volume %s is being deleted", v.Name)
		}
		if v.NexusNode != node {
			return fmt.Errorf("volume %s: nexus node is %q, not %q", v.Name, v.NexusNode, node)
		}
		v.Generation++
		return nil
	}, nil)
}

// MoveNexus makes node the volume's Nexus node: a failover (spec 10.1). The generation
// goes up in the same compare-and-swap, so every in-sync commit of the Nexus that ran so
// far is refused from now on. node's agent then claims the next generation and its Nexus
// takes every shard's reservation over before it serves I/O, which fences the old one at
// the storage level too (its reads and writes fail), even if it never talks to etcd again.
// Only a started volume moves: a new one has no metadata to start from. Moving to the
// node that already runs the Nexus changes nothing.
func (c *Client) MoveNexus(ctx context.Context, ref, node string) (schema.Volume, error) {
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return schema.Volume{}, err
	}
	if !slices.ContainsFunc(nodes, func(n NodeStatus) bool { return n.ID == node }) {
		return schema.Volume{}, fmt.Errorf("no node %q", node)
	}
	errSame := errors.New("same node")
	v, err := c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		switch {
		case v.State == schema.VolDeleting:
			return fmt.Errorf("volume %s is being deleted", v.Name)
		case !v.Initialized:
			return fmt.Errorf("volume %s has not started yet: nothing to fail over", v.Name)
		case v.NexusNode == node:
			return errSame
		}
		v.NexusNode = node
		v.Generation++
		return nil
	}, nil)
	if errors.Is(err, errSame) {
		return v, nil
	}
	return v, err
}

// AttachVolume attaches an RWO volume to node. A volume already attached to another
// node refuses the request with ErrAttached. Repeating a publish for the same node is
// idempotent and refreshes the host NQN.
func (c *Client) AttachVolume(ctx context.Context, ref, node, hostNQN string) (schema.Volume, error) {
	if node == "" || hostNQN == "" {
		return schema.Volume{}, fmt.Errorf("attach needs a node and a host NQN")
	}
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	return c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		if v.State == schema.VolDeleting {
			return fmt.Errorf("volume %s is being deleted", v.Name)
		}
		if v.State != schema.VolReady || !v.Initialized {
			return fmt.Errorf("volume %s is not ready", v.Name)
		}
		if v.AttachedNode != "" && v.AttachedNode != node {
			return fmt.Errorf("volume %s is attached to %s: %w", v.Name, v.AttachedNode, ErrAttached)
		}
		v.AttachedNode, v.AttachedHostNQN = node, hostNQN
		return nil
	}, nil)
}

// DetachVolume clears the attachment if it belongs to node (empty node clears it
// unconditionally). It is idempotent: an unattached volume or another node's attachment
// is left alone and succeeds.
func (c *Client) DetachVolume(ctx context.Context, ref, node string) (schema.Volume, error) {
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	return c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		if v.AttachedNode == "" || (node != "" && v.AttachedNode != node) {
			return nil
		}
		v.AttachedNode, v.AttachedHostNQN = "", ""
		return nil
	}, nil)
}

// ExpandVolume updates the desired size of a ready volume. The member agents grow their
// shards and the Nexus agent grows the Nexus once every in-sync shard is large enough;
// AppliedSizeBytes records the size the Nexus has reached.
func (c *Client) ExpandVolume(ctx context.Context, ref string, size uint64) (schema.Volume, error) {
	if size == 0 || size%(1<<20) != 0 {
		return schema.Volume{}, fmt.Errorf("size must be a positive multiple of 1 MiB")
	}
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	if s.State == schema.VolDeleting {
		return schema.Volume{}, fmt.Errorf("volume %s is being deleted", s.Name)
	}
	if size < s.SizeBytes {
		return schema.Volume{}, fmt.Errorf("cannot shrink volume %s from %d to %d", s.Name, s.SizeBytes, size)
	}
	if size == s.SizeBytes {
		return s.Volume, nil
	}
	var extendFrom uint32
	return c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		if v.State == schema.VolDeleting {
			return fmt.Errorf("volume %s is being deleted", v.Name)
		}
		if size < v.SizeBytes {
			return fmt.Errorf("cannot shrink volume %s from %d to %d", v.Name, v.SizeBytes, size)
		}
		if v.AppliedSizeBytes == 0 {
			v.AppliedSizeBytes = v.SizeBytes
		}
		extendFrom = v.PGCount
		v.SizeBytes = size
		v.PGCount = placement.PGCount(size)
		return nil
	}, func(v *schema.Volume) []clientv3.Op {
		if extendFrom >= v.PGCount {
			return nil
		}
		ids := make([]uint32, len(v.Members))
		for i, m := range v.Members {
			ids[i] = m.ID
		}
		ops := make([]clientv3.Op, 0, v.PGCount-extendFrom)
		for pg := extendFrom; pg < v.PGCount; pg++ {
			ops = append(ops, clientv3.OpPut(schema.PGKey(v.UUID, pg),
				mustJSON(schema.PG{Members: slices.Clone(ids), InSync: slices.Clone(ids)})))
		}
		return ops
	})
}

// MarkExpanded records the size the Nexus has actually reached (after every in-sync
// shard was grown and nvx_rvol_grow succeeded).
func (c *Client) MarkExpanded(ctx context.Context, uuid string, size uint64) error {
	_, err := c.updateVolume(ctx, uuid, func(v *schema.Volume) error {
		if v.State == schema.VolDeleting {
			return fmt.Errorf("volume %s is being deleted", v.Name)
		}
		if size > v.SizeBytes {
			return fmt.Errorf("volume %s target %d < applied %d", v.Name, v.SizeBytes, size)
		}
		if size > v.AppliedSizeBytes {
			v.AppliedSizeBytes = size
		}
		return nil
	}, nil)
	return err
}

// MarkInitialized records that the Nexus of generation gen wrote fresh metadata: later
// starts must pass the committed in-sync sets.
func (c *Client) MarkInitialized(ctx context.Context, uuid string, gen uint64) error {
	_, err := c.updateVolume(ctx, uuid, func(v *schema.Volume) error {
		if v.Generation != gen {
			return ErrStale
		}
		v.Initialized, v.State = true, schema.VolReady
		return nil
	}, nil)
	return err
}

// CommitInSync is the spec 5.5 membership commit: PG pg's in-sync set becomes inSync,
// only if the volume's generation is still gen. ErrStale means the caller was replaced.
// The volume record is part of the comparison (its ModRevision), so a concurrent claim
// cannot slip between the generation check and the write.
func (c *Client) CommitInSync(ctx context.Context, uuid string, gen uint64, pg uint32, inSync []uint32) error {
	vkey, pkey := schema.VolumeKey(uuid), schema.PGKey(uuid, pg)
	for {
		get, err := c.etcd.Txn(ctx).Then(clientv3.OpGet(vkey), clientv3.OpGet(pkey)).Commit()
		if err != nil {
			return err
		}
		vr, pr := get.Responses[0].GetResponseRange(), get.Responses[1].GetResponseRange()
		if len(vr.Kvs) == 0 {
			return fmt.Errorf("%s: %w", uuid, ErrNotFound)
		}
		var v schema.Volume
		if err := json.Unmarshal(vr.Kvs[0].Value, &v); err != nil {
			return err
		}
		// A volume being deleted loses its shards one by one: fence the Nexus rather
		// than record the ejections that causes.
		if v.Generation != gen || v.State == schema.VolDeleting {
			return ErrStale
		}
		if pg >= v.PGCount {
			return fmt.Errorf("volume %s has %d PGs, not %d", v.Name, v.PGCount, pg+1)
		}
		if len(inSync) == 0 {
			return fmt.Errorf("an in-sync set cannot be empty")
		}
		for i, id := range inSync {
			if v.MemberNode(id) == "" || slices.Contains(inSync[:i], id) {
				return fmt.Errorf("in-sync set %v: member %d is not a member of %s (or repeated)", inSync, id, v.Name)
			}
		}
		var p schema.PG
		cmp := []clientv3.Cmp{clientv3.Compare(clientv3.ModRevision(vkey), "=", vr.Kvs[0].ModRevision)}
		if len(pr.Kvs) == 1 {
			if err := json.Unmarshal(pr.Kvs[0].Value, &p); err != nil {
				return err
			}
			cmp = append(cmp, clientv3.Compare(clientv3.ModRevision(pkey), "=", pr.Kvs[0].ModRevision))
		} else {
			cmp = append(cmp, clientv3.Compare(clientv3.CreateRevision(pkey), "=", 0))
		}
		p.InSync = slices.Clone(inSync)
		p.Epoch++
		txn, err := c.etcd.Txn(ctx).If(cmp...).Then(clientv3.OpPut(pkey, mustJSON(p))).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			return nil
		}
	}
}

// PutShard publishes (or refreshes) a member's shard record.
func (c *Client) PutShard(ctx context.Context, uuid string, s schema.Shard) error {
	_, err := c.etcd.Put(ctx, schema.ShardKey(uuid, s.Node), mustJSON(s))
	return err
}

// DeleteVolume marks a volume for deletion. Agents tear their parts down and call
// RemoveShard; the last shard removal deletes the records.
func (c *Client) DeleteVolume(ctx context.Context, ref string) (schema.Volume, error) {
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	v, err := c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		if v.AttachedNode != "" {
			return fmt.Errorf("volume %s is attached to %s: %w", v.Name, v.AttachedNode, ErrAttached)
		}
		v.State = schema.VolDeleting
		return nil
	}, nil)
	if err != nil {
		return v, err
	}
	return v, c.finishDelete(ctx, s.UUID)
}

// RemoveShard drops node's shard record of a volume being deleted, and the volume's
// records once no shard is left.
func (c *Client) RemoveShard(ctx context.Context, uuid, node string) error {
	if _, err := c.etcd.Delete(ctx, schema.ShardKey(uuid, node)); err != nil {
		return err
	}
	return c.finishDelete(ctx, uuid)
}

// finishDelete removes the records of a deleting volume that has no shard left. The
// transaction re-checks both conditions, so a shard published meanwhile keeps them.
func (c *Client) finishDelete(ctx context.Context, uuid string) error {
	get, err := c.etcd.Get(ctx, schema.VolumeKey(uuid))
	if err != nil || len(get.Kvs) == 0 {
		return err
	}
	var v schema.Volume
	if err := json.Unmarshal(get.Kvs[0].Value, &v); err != nil || v.State != schema.VolDeleting {
		return err
	}
	sh, err := c.etcd.Get(ctx, schema.ShardsPrefix(uuid), clientv3.WithPrefix(), clientv3.WithCountOnly())
	if err != nil || sh.Count > 0 {
		return err
	}
	// A shard key created after the count above has a newer revision than sh.Header.
	leaseGet, _ := c.etcd.Get(ctx, schema.QoSLeaseKey(uuid))
	txn, err := c.etcd.Txn(ctx).If(
		clientv3.Compare(clientv3.ModRevision(schema.VolumeKey(uuid)), "=", get.Kvs[0].ModRevision),
		clientv3.Compare(clientv3.CreateRevision(schema.ShardsPrefix(uuid)).WithPrefix(), "<", sh.Header.Revision+1),
	).Then(
		clientv3.OpDelete(schema.VolumeKey(uuid)),
		clientv3.OpDelete(schema.NameKey(v.Name)),
		clientv3.OpDelete(schema.PGsPrefix(uuid), clientv3.WithPrefix()),
		clientv3.OpDelete(schema.QoSLeaseKey(uuid)),
	).Commit()
	if err != nil || !txn.Succeeded {
		return err
	}
	if len(leaseGet.Kvs) == 1 {
		var l schema.QoSLease
		if json.Unmarshal(leaseGet.Kvs[0].Value, &l) == nil && l.LeaseID != 0 {
			rctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_, _ = c.etcd.Revoke(rctx, clientv3.LeaseID(l.LeaseID))
			cancel()
		}
	}
	if v.Encrypted {
		return c.maybeDeleteKey(ctx, v.LineageID)
	}
	return nil
}

// WatchVolumes calls fn with the current revision once, then after every change under
// the volume, PG or shard prefixes, until ctx ends or the watch fails.
func (c *Client) WatchVolumes(ctx context.Context, fn func()) error {
	wctx, cancel := context.WithCancel(clientv3.WithRequireLeader(ctx))
	defer cancel()
	ch := c.etcd.Watch(wctx, schema.Prefix+"/", clientv3.WithPrefix(), clientv3.WithCreatedNotify())
	fn()
	for {
		select {
		case <-ctx.Done():
			return nil
		case resp, ok := <-ch:
			if !ok {
				return errors.New("etcd watch closed")
			}
			if err := resp.Err(); err != nil {
				return err
			}
			if len(resp.Events) > 0 {
				fn()
			}
		}
	}
}

func mustJSON(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		panic(err)
	}
	return string(b)
}
