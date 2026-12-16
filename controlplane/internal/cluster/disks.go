package cluster

import (
	"context"
	"encoding/json"
	"reflect"
	"slices"
	"strings"

	clientv3 "go.etcd.io/etcd/client/v3"

	"nuvex/controlplane/internal/schema"
)

// SyncDisks makes node's inventory in etcd equal to disks: new and changed records are
// written, records of disks no longer present are deleted. A record that changed only
// in Seen is left alone, so a steady node writes nothing. It returns how many records
// it wrote and deleted.
func (c *Client) SyncDisks(ctx context.Context, node string, disks []schema.Disk) (put, del int, err error) {
	old, err := c.ListDisks(ctx, node)
	if err != nil {
		return 0, 0, err
	}
	have := map[string]schema.Disk{}
	for _, d := range old {
		have[d.ID] = d
	}
	var ops []clientv3.Op
	seen := map[string]bool{}
	for _, d := range disks {
		if err := schema.ValidID(d.ID); err != nil || seen[d.ID] {
			continue // a duplicate or unusable id (two devices, one serial) is not recorded
		}
		seen[d.ID] = true
		d.Node = node
		if o, ok := have[d.ID]; ok {
			cmp := d
			cmp.Seen = o.Seen
			if reflect.DeepEqual(cmp, o) {
				continue
			}
		}
		ops = append(ops, clientv3.OpPut(schema.DiskKey(node, d.ID), mustJSON(d)))
		put++
	}
	for id := range have {
		if !seen[id] {
			ops = append(ops, clientv3.OpDelete(schema.DiskKey(node, id)))
			del++
		}
	}
	for len(ops) > 0 {
		n := min(len(ops), 64) // etcd's default limit is 128 operations per txn
		if _, err := c.etcd.Txn(ctx).Then(ops[:n]...).Commit(); err != nil {
			return 0, 0, err
		}
		ops = ops[n:]
	}
	return put, del, nil
}

// ListDisks returns the inventory of node, or of every node when node is "".
func (c *Client) ListDisks(ctx context.Context, node string) ([]schema.Disk, error) {
	prefix := schema.DisksPrefix()
	if node != "" {
		prefix = schema.NodeDisksPrefix(node)
	}
	resp, err := c.etcd.Get(ctx, prefix, clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	var out []schema.Disk
	for _, kv := range resp.Kvs {
		var d schema.Disk
		if err := json.Unmarshal(kv.Value, &d); err != nil {
			return nil, err
		}
		out = append(out, d)
	}
	slices.SortFunc(out, func(a, b schema.Disk) int {
		if c := strings.Compare(a.Node, b.Node); c != 0 {
			return c
		}
		return strings.Compare(a.Name, b.Name)
	})
	return out, nil
}
