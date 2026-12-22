package cluster

import (
	"context"
	"encoding/json"
	"sort"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// RebuildRecordTTL bounds how long a rebuild progress record outlives the agent that
// published it: each publish renews the lease.
const RebuildRecordTTL = 30 * time.Second

// progressLease returns a live lease for rebuild records, renewing or replacing it.
func (c *Client) progressLease(ctx context.Context) (clientv3.LeaseID, error) {
	c.rbMu.Lock()
	defer c.rbMu.Unlock()
	if c.rbLease != 0 {
		if _, err := c.etcd.KeepAliveOnce(ctx, c.rbLease); err == nil {
			return c.rbLease, nil
		}
	}
	l, err := c.etcd.Grant(ctx, int64(RebuildRecordTTL/time.Second))
	if err != nil {
		return 0, err
	}
	c.rbLease = l.ID
	return l.ID, nil
}

// SyncRebuilds makes the volume's rebuild records exactly recs: each is written under
// the progress lease, and records of members no longer rebuilding are removed.
func (c *Client) SyncRebuilds(ctx context.Context, uuid string, recs []schema.Rebuild) error {
	get, err := c.etcd.Get(ctx, schema.VolumeRebuildsPrefix(uuid), clientv3.WithPrefix(), clientv3.WithKeysOnly())
	if err != nil {
		return err
	}
	keep := map[string]bool{}
	var ops []clientv3.Op
	if len(recs) > 0 {
		lease, err := c.progressLease(ctx)
		if err != nil {
			return err
		}
		for _, r := range recs {
			k := schema.RebuildKey(uuid, r.PG, r.Member)
			keep[k] = true
			ops = append(ops, clientv3.OpPut(k, mustJSON(r), clientv3.WithLease(lease)))
		}
	}
	for _, kv := range get.Kvs {
		if !keep[string(kv.Key)] {
			ops = append(ops, clientv3.OpDelete(string(kv.Key)))
		}
	}
	for len(ops) > 0 {
		n := min(len(ops), 64) // etcd's default transaction size limit is 128 operations
		if _, err := c.etcd.Txn(ctx).Then(ops[:n]...).Commit(); err != nil {
			return err
		}
		ops = ops[n:]
	}
	return nil
}

// ListRebuilds returns the rebuild records of one volume (uuid), or of every volume
// (uuid ""), ordered by volume, PG and member.
func (c *Client) ListRebuilds(ctx context.Context, uuid string) ([]schema.Rebuild, error) {
	prefix := schema.RebuildsPrefix()
	if uuid != "" {
		prefix = schema.VolumeRebuildsPrefix(uuid)
	}
	get, err := c.etcd.Get(ctx, prefix, clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := make([]schema.Rebuild, 0, len(get.Kvs))
	for _, kv := range get.Kvs {
		var r schema.Rebuild
		if json.Unmarshal(kv.Value, &r) == nil {
			out = append(out, r)
		}
	}
	sort.Slice(out, func(i, j int) bool {
		a, b := out[i], out[j]
		if a.Volume != b.Volume {
			return a.Volume < b.Volume
		}
		if a.PG != b.PG {
			return a.PG < b.PG
		}
		return a.Member < b.Member
	})
	return out, nil
}
