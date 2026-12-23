// Package cluster is the control plane's view of etcd: node membership and liveness.
package cluster

import (
	"context"
	"encoding/json"
	"fmt"
	"sort"
	"sync"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

// Client wraps an etcd client.
type Client struct {
	etcd *clientv3.Client
	keys keys.Provider

	rbMu    sync.Mutex // guards rbLease: the lease of this client's rebuild records
	rbLease clientv3.LeaseID
}

// SetKeyProvider installs the KEK provider used to create and rotate key records.
func (c *Client) SetKeyProvider(p keys.Provider) { c.keys = p }

// KeyProvider returns the installed KEK provider, or nil.
func (c *Client) KeyProvider() keys.Provider { return c.keys }

// Dial connects to etcd.
func Dial(endpoints []string, timeout time.Duration) (*Client, error) {
	c, err := clientv3.New(clientv3.Config{Endpoints: endpoints, DialTimeout: timeout})
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	if _, err := c.Status(ctx, endpoints[0]); err != nil {
		c.Close()
		return nil, fmt.Errorf("etcd %v not reachable: %w", endpoints, err)
	}
	return &Client{etcd: c}, nil
}

func (c *Client) Close() error { return c.etcd.Close() }

// RegisterNode creates or updates the persistent membership record. An existing
// record keeps its admin state and registration time; address, rack and weight are
// refreshed from the agent's configuration.
func (c *Client) RegisterNode(ctx context.Context, n schema.Node) (schema.Node, error) {
	if err := schema.ValidID(n.ID); err != nil {
		return n, err
	}
	key := schema.NodeKey(n.ID)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return n, err
		}
		cmp := clientv3.Compare(clientv3.CreateRevision(key), "=", 0)
		if len(get.Kvs) == 1 {
			var old schema.Node
			if err := json.Unmarshal(get.Kvs[0].Value, &old); err == nil {
				n.Admin, n.Registered, n.DownSince = old.Admin, old.Registered, old.DownSince
				n.WeightOverrideTB = old.WeightOverrideTB
			}
			cmp = clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)
		}
		if n.Admin == "" {
			n.Admin = schema.AdminIn
		}
		if n.Registered.IsZero() {
			n.Registered = time.Now().UTC().Truncate(time.Second)
		}
		val, _ := json.Marshal(n)
		txn, err := c.etcd.Txn(ctx).If(cmp).Then(clientv3.OpPut(key, string(val))).Commit()
		if err != nil {
			return n, err
		}
		if txn.Succeeded {
			return n, nil
		}
		// Lost a race with another writer: re-read and retry (compare-and-swap loop).
	}
}

// Heartbeat publishes the node's liveness key under a TTL lease and renews it until
// ctx ends. It returns when ctx is cancelled (revoking the lease, so the node shows
// down at once) or when the lease is lost (etcd unreachable longer than the TTL).
func (c *Client) Heartbeat(ctx context.Context, id, version string, ttl time.Duration, ready func()) error {
	lease, err := c.etcd.Grant(ctx, int64(ttl/time.Second))
	if err != nil {
		return err
	}
	val, _ := json.Marshal(schema.Alive{ID: id, Version: version, Since: time.Now().UTC().Truncate(time.Second)})
	if _, err := c.etcd.Put(ctx, schema.AliveKey(id), string(val), clientv3.WithLease(lease.ID)); err != nil {
		return err
	}
	ka, err := c.etcd.KeepAlive(ctx, lease.ID)
	if err != nil {
		return err
	}
	if ready != nil {
		ready()
	}
	for {
		select {
		case <-ctx.Done():
			rctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			defer cancel()
			_, _ = c.etcd.Revoke(rctx, lease.ID)
			return nil
		case _, ok := <-ka:
			if !ok {
				return fmt.Errorf("liveness lease lost (etcd unreachable for more than %s)", ttl)
			}
		}
	}
}

// NodeStatus joins membership with liveness for display.
// Node.WeightTB is the effective placement weight (the operator's override when set);
// ConfiguredWeightTB is the weight the agent registered with.
type NodeStatus struct {
	schema.Node
	ConfiguredWeightTB float64
	Up                 bool
	Version            string
	UpSince            time.Time
}

// ListNodes returns all registered nodes, sorted by rack then id.
func (c *Client) ListNodes(ctx context.Context) ([]NodeStatus, error) {
	// One revision for both reads, so membership and liveness are consistent.
	nodes, err := c.etcd.Get(ctx, schema.NodesPrefix(), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	alive, err := c.etcd.Get(ctx, schema.AlivePrefix(), clientv3.WithPrefix(), clientv3.WithRev(nodes.Header.Revision))
	if err != nil {
		return nil, err
	}
	live := map[string]schema.Alive{}
	for _, kv := range alive.Kvs {
		var a schema.Alive
		if json.Unmarshal(kv.Value, &a) == nil {
			live[schema.IDFromKey(string(kv.Key))] = a
		}
	}
	out := make([]NodeStatus, 0, len(nodes.Kvs))
	for _, kv := range nodes.Kvs {
		var n schema.Node
		if err := json.Unmarshal(kv.Value, &n); err != nil {
			return nil, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		a, up := live[n.ID]
		cfg := n.WeightTB
		n.WeightTB = n.EffectiveWeight()
		out = append(out, NodeStatus{Node: n, ConfiguredWeightTB: cfg, Up: up, Version: a.Version, UpSince: a.Since})
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Rack != out[j].Rack {
			return out[i].Rack < out[j].Rack
		}
		return out[i].ID < out[j].ID
	})
	return out, nil
}

// SetAdmin marks a node in or out (out = drain, no new placements).
func (c *Client) SetAdmin(ctx context.Context, id, state string) error {
	if state != schema.AdminIn && state != schema.AdminOut {
		return fmt.Errorf("admin state must be %q or %q", schema.AdminIn, schema.AdminOut)
	}
	key := schema.NodeKey(id)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return err
		}
		if len(get.Kvs) == 0 {
			return fmt.Errorf("node %q is not registered", id)
		}
		var n schema.Node
		if err := json.Unmarshal(get.Kvs[0].Value, &n); err != nil {
			return err
		}
		n.Admin = state
		val, _ := json.Marshal(n)
		txn, err := c.etcd.Txn(ctx).
			If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
			Then(clientv3.OpPut(key, string(val))).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			return nil
		}
	}
}

// SetWeight sets (or, with nil, resets) the operator's placement weight override of a
// node (Phase 3.3). The agent's configured weight is kept underneath. The rebalancer
// moves PGs toward the new HRW placement, a few at a time.
func (c *Client) SetWeight(ctx context.Context, id string, weightTB *float64) error {
	if weightTB != nil && (*weightTB < 0 || *weightTB != *weightTB) {
		return fmt.Errorf("weight must be >= 0")
	}
	key := schema.NodeKey(id)
	for {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return err
		}
		if len(get.Kvs) == 0 {
			return fmt.Errorf("node %q is not registered", id)
		}
		var n schema.Node
		if err := json.Unmarshal(get.Kvs[0].Value, &n); err != nil {
			return err
		}
		n.WeightOverrideTB = weightTB
		val, _ := json.Marshal(n)
		txn, err := c.etcd.Txn(ctx).
			If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
			Then(clientv3.OpPut(key, string(val))).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			return nil
		}
	}
}

// RemoveNode deletes a node's membership record. Refused while the node is up.
func (c *Client) RemoveNode(ctx context.Context, id string) error {
	txn, err := c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.CreateRevision(schema.AliveKey(id)), "=", 0)).
		Then(clientv3.OpDelete(schema.NodeKey(id))).Commit()
	if err != nil {
		return err
	}
	if !txn.Succeeded {
		return fmt.Errorf("node %q is up; stop its agent first", id)
	}
	return nil
}
