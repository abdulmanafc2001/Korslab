package cluster

import (
	"context"
	"encoding/json"
	"fmt"
	"reflect"
	"slices"
	"strings"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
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

// RequestDiskClaim asks node's agent to add disk id to its pool. The disk must be in
// the inventory and eligible now; the agent checks again before it writes anything.
func (c *Client) RequestDiskClaim(ctx context.Context, node, id string) error {
	resp, err := c.etcd.Get(ctx, schema.DiskKey(node, id))
	if err != nil {
		return err
	}
	if len(resp.Kvs) == 0 {
		return fmt.Errorf("node %s has no disk %s in its inventory: %w", node, id, ErrNotFound)
	}
	var d schema.Disk
	if err := json.Unmarshal(resp.Kvs[0].Value, &d); err != nil {
		return err
	}
	if d.State != schema.DiskEligible {
		return fmt.Errorf("disk %s on %s is %s (%s): only an eligible disk can be added", id, node, d.State, d.Reason)
	}
	_, err = c.etcd.Put(ctx, schema.DiskClaimKey(node, id), mustJSON(schema.DiskClaim{Requested: time.Now().UTC()}))
	return err
}

// RequestDiskRemove asks node's agent to drain disk id (move its data to the pool's
// other disks, of the same tier unless anyTier) and then remove and wipe it. The disk
// must be a member of the node's pool in the inventory.
func (c *Client) RequestDiskRemove(ctx context.Context, node, id string, anyTier bool) error {
	resp, err := c.etcd.Get(ctx, schema.DiskKey(node, id))
	if err != nil {
		return err
	}
	if len(resp.Kvs) == 0 {
		return fmt.Errorf("node %s has no disk %s in its inventory: %w", node, id, ErrNotFound)
	}
	var d schema.Disk
	if err := json.Unmarshal(resp.Kvs[0].Value, &d); err != nil {
		return err
	}
	if d.State != schema.DiskMember || !strings.HasPrefix(d.Reason, "this node's pool") {
		return fmt.Errorf("disk %s on %s is %s (%s): only a disk of the node's pool can be removed",
			id, node, d.State, d.Reason)
	}
	_, err = c.etcd.Put(ctx, schema.DiskClaimKey(node, id), mustJSON(schema.DiskClaim{
		Requested: time.Now().UTC(), Action: schema.DiskRemove, AnyTier: anyTier}))
	return err
}

// RequestDiskReplace asks node's agent to replace a failed/missing member disk (oldID,
// in the node's pool) with the empty disk newID. The claim is kept on newID.
func (c *Client) RequestDiskReplace(ctx context.Context, node, oldID, newID string) error {
	if oldID == newID {
		return fmt.Errorf("the failed disk and the replacement must be different disks")
	}
	get := func(id string) (*schema.Disk, error) {
		resp, err := c.etcd.Get(ctx, schema.DiskKey(node, id))
		if err != nil {
			return nil, err
		}
		if len(resp.Kvs) == 0 {
			return nil, fmt.Errorf("node %s has no disk %s in its inventory: %w", node, id, ErrNotFound)
		}
		var d schema.Disk
		if err := json.Unmarshal(resp.Kvs[0].Value, &d); err != nil {
			return nil, err
		}
		return &d, nil
	}
	old, err := get(oldID)
	if err != nil {
		return err
	}
	if old.State != schema.DiskMember && old.State != schema.DiskIneligible {
		return fmt.Errorf("disk %s on %s is %s (%s): only a member of the node's pool can be replaced",
			oldID, node, old.State, old.Reason)
	}
	if old.State == schema.DiskIneligible {
		return fmt.Errorf("disk %s on %s is ineligible (%s): only a member of the node's pool can be replaced",
			oldID, node, old.Reason)
	}
	if old.PoolDiskID == 0 {
		return fmt.Errorf("disk %s on %s has no pool disk id", oldID, node)
	}
	nd, err := get(newID)
	if err != nil {
		return err
	}
	if nd.State != schema.DiskEligible {
		return fmt.Errorf("disk %s on %s is %s (%s): only an eligible disk can replace a failed one",
			newID, node, nd.State, nd.Reason)
	}
	_, err = c.etcd.Put(ctx, schema.DiskClaimKey(node, newID), mustJSON(schema.DiskClaim{
		Requested: time.Now().UTC(), Action: schema.DiskReplace, ReplaceDiskID: old.PoolDiskID}))
	return err
}

// UpdateDiskClaim rewrites a pending request (the agent's progress note).
func (c *Client) UpdateDiskClaim(ctx context.Context, node, id string, req schema.DiskClaim) error {
	_, err := c.etcd.Put(ctx, schema.DiskClaimKey(node, id), mustJSON(req))
	return err
}

// ListDiskClaims returns node's pending claim requests by disk id.
func (c *Client) ListDiskClaims(ctx context.Context, node string) (map[string]schema.DiskClaim, error) {
	resp, err := c.etcd.Get(ctx, schema.DiskClaimsPrefix(node), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := map[string]schema.DiskClaim{}
	for _, kv := range resp.Kvs {
		var r schema.DiskClaim
		if err := json.Unmarshal(kv.Value, &r); err != nil {
			return nil, err
		}
		out[schema.IDFromKey(string(kv.Key))] = r
	}
	return out, nil
}

// FinishDiskClaim deletes the request (errMsg "") or records why it failed.
func (c *Client) FinishDiskClaim(ctx context.Context, node, id string, req schema.DiskClaim, errMsg string) error {
	if errMsg == "" {
		_, err := c.etcd.Delete(ctx, schema.DiskClaimKey(node, id))
		return err
	}
	req.Error = errMsg
	_, err := c.etcd.Put(ctx, schema.DiskClaimKey(node, id), mustJSON(req))
	return err
}
