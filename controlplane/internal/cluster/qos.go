package cluster

import (
	"context"
	"encoding/json"
	"fmt"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// DefaultQoSLeaseTTL is the rate-lease TTL when the caller does not choose one.
const DefaultQoSLeaseTTL = 5 * time.Minute

// SetVolumeQoS changes a volume's rate limits. Zero fields mean unlimited.
func (c *Client) SetVolumeQoS(ctx context.Context, ref string, q schema.QoS) (schema.Volume, error) {
	if err := q.Validate(); err != nil {
		return schema.Volume{}, err
	}
	s, err := c.GetVolume(ctx, ref)
	if err != nil {
		return schema.Volume{}, err
	}
	if s.State == schema.VolDeleting {
		return schema.Volume{}, fmt.Errorf("volume %s is being deleted", s.Name)
	}
	if s.QoS() == q {
		return s.Volume, nil
	}
	return c.updateVolume(ctx, s.UUID, func(v *schema.Volume) error {
		if v.State == schema.VolDeleting {
			return fmt.Errorf("volume %s is being deleted", v.Name)
		}
		v.SetQoS(q)
		return nil
	}, nil)
}

// GetQoSLease returns the current rate-limit lease of a volume, if any.
func (c *Client) GetQoSLease(ctx context.Context, ref string) (schema.QoSLease, bool, error) {
	uuid := ref
	if get, err := c.etcd.Get(ctx, schema.NameKey(ref)); err != nil {
		return schema.QoSLease{}, false, err
	} else if len(get.Kvs) == 1 {
		uuid = string(get.Kvs[0].Value)
	}
	get, err := c.etcd.Get(ctx, schema.QoSLeaseKey(uuid))
	if err != nil {
		return schema.QoSLease{}, false, err
	}
	if len(get.Kvs) == 0 {
		return schema.QoSLease{}, false, nil
	}
	var l schema.QoSLease
	if err := json.Unmarshal(get.Kvs[0].Value, &l); err != nil {
		return schema.QoSLease{}, false, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
	}
	return l, true, nil
}

// EnsureQoSLease acquires or renews the volume's rate-limit lease for node at the
// volume's generation gen. The lease must match the volume's current QoS. An existing
// record for the same holder/generation/limits is renewed once renewAfter has passed;
// a newer generation may replace an older record, while the same or a newer generation
// held by another node is refused.
func (c *Client) EnsureQoSLease(ctx context.Context, uuid, node string, gen uint64, q schema.QoS,
	ttl, renewAfter time.Duration) (schema.QoSLease, error) {
	if err := q.Validate(); err != nil {
		return schema.QoSLease{}, err
	}
	if q == (schema.QoS{}) {
		return schema.QoSLease{}, fmt.Errorf("qos lease needs non-zero limits")
	}
	if gen == 0 {
		return schema.QoSLease{}, fmt.Errorf("qos lease needs a claimed generation")
	}
	if ttl <= 0 {
		ttl = DefaultQoSLeaseTTL
	}
	ttlSec := int64((ttl + time.Second - 1) / time.Second)
	if ttlSec < 1 {
		ttlSec = 1
	}
	if renewAfter <= 0 || renewAfter >= ttl {
		renewAfter = ttl / 2
		if renewAfter <= 0 {
			renewAfter = 500 * time.Millisecond
		}
	}
	s, err := c.GetVolume(ctx, uuid)
	if err != nil {
		return schema.QoSLease{}, err
	}
	uuid = s.UUID
	if s.State == schema.VolDeleting {
		return schema.QoSLease{}, fmt.Errorf("volume %s is being deleted", s.Name)
	}
	if s.NexusNode != node {
		return schema.QoSLease{}, fmt.Errorf("volume %s: nexus node is %q, not %q: %w", s.Name, s.NexusNode, node, ErrStale)
	}
	if s.Generation != gen {
		return schema.QoSLease{}, ErrStale
	}
	if s.QoS() != q {
		return schema.QoSLease{}, fmt.Errorf("volume %s QoS changed", s.Name)
	}

	key := schema.QoSLeaseKey(uuid)
	for attempt := 0; attempt < 8; attempt++ {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return schema.QoSLease{}, err
		}
		now := time.Now().UTC()
		var old schema.QoSLease
		haveOld := len(get.Kvs) == 1
		if haveOld {
			if err := json.Unmarshal(get.Kvs[0].Value, &old); err != nil {
				return schema.QoSLease{}, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
			}
			if old.Node == node && old.Generation == gen && old.QoS == q && old.LeaseID != 0 {
				if old.Renewed.Add(renewAfter).After(now) {
					return old, nil
				}
				if _, kaErr := c.etcd.KeepAliveOnce(ctx, clientv3.LeaseID(old.LeaseID)); kaErr == nil {
					nl := old
					nl.Renewed = now
					nl.Expires = now.Add(ttl)
					txn, err := c.etcd.Txn(ctx).
						If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
						Then(clientv3.OpPut(key, mustJSON(nl), clientv3.WithLease(clientv3.LeaseID(old.LeaseID)))).
						Commit()
					if err != nil {
						return schema.QoSLease{}, err
					}
					if txn.Succeeded {
						return nl, nil
					}
					continue
				} else {
					// If the lease expired (key gone or tied to another lease), acquire a
					// fresh one; otherwise the etcd error is transient.
					cur, gerr := c.etcd.Get(ctx, key)
					if gerr != nil {
						return schema.QoSLease{}, fmt.Errorf("renew qos lease: %w", kaErr)
					}
					if len(cur.Kvs) == 0 {
						continue
					}
					var curLease schema.QoSLease
					if json.Unmarshal(cur.Kvs[0].Value, &curLease) != nil || curLease.LeaseID != old.LeaseID {
						continue
					}
					return schema.QoSLease{}, fmt.Errorf("renew qos lease: %w", kaErr)
				}
			}
			if old.Generation > gen {
				return schema.QoSLease{}, fmt.Errorf("volume %s qos lease held by %s at newer generation %d: %w",
					s.Name, old.Node, old.Generation, ErrStale)
			}
			if old.Generation == gen && old.Node != node {
				return schema.QoSLease{}, fmt.Errorf("volume %s qos lease held by %s", s.Name, old.Node)
			}
		}

		lease, err := c.etcd.Grant(ctx, ttlSec)
		if err != nil {
			return schema.QoSLease{}, err
		}
		nl := schema.QoSLease{
			VolumeUUID: uuid, Node: node, Generation: gen, QoS: q,
			Epoch: 1, LeaseID: int64(lease.ID),
			Granted: now, Renewed: now, Expires: now.Add(ttl),
		}
		if haveOld {
			nl.Epoch = old.Epoch + 1
		}
		revokeNew := func() {
			rctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_, _ = c.etcd.Revoke(rctx, lease.ID)
			cancel()
		}
		var cmp clientv3.Cmp
		if haveOld {
			cmp = clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)
		} else {
			cmp = clientv3.Compare(clientv3.CreateRevision(key), "=", 0)
		}
		txn, err := c.etcd.Txn(ctx).If(cmp).
			Then(clientv3.OpPut(key, mustJSON(nl), clientv3.WithLease(lease.ID))).
			Commit()
		if err != nil {
			revokeNew()
			return schema.QoSLease{}, err
		}
		if !txn.Succeeded {
			revokeNew()
			continue
		}
		if haveOld && old.LeaseID != 0 && old.LeaseID != int64(lease.ID) {
			rctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_, _ = c.etcd.Revoke(rctx, clientv3.LeaseID(old.LeaseID))
			cancel()
		}
		return nl, nil
	}
	return schema.QoSLease{}, fmt.Errorf("volume %s qos lease: too many concurrent updates", s.Name)
}

// ReleaseQoSLease deletes the volume's rate lease if node still holds it at gen.
func (c *Client) ReleaseQoSLease(ctx context.Context, uuid, node string, gen uint64) error {
	key := schema.QoSLeaseKey(uuid)
	for attempt := 0; attempt < 8; attempt++ {
		get, err := c.etcd.Get(ctx, key)
		if err != nil {
			return err
		}
		if len(get.Kvs) == 0 {
			return nil
		}
		var old schema.QoSLease
		if err := json.Unmarshal(get.Kvs[0].Value, &old); err != nil {
			return fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
		}
		if old.Node != node || old.Generation != gen {
			return nil
		}
		txn, err := c.etcd.Txn(ctx).
			If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
			Then(clientv3.OpDelete(key)).Commit()
		if err != nil {
			return err
		}
		if txn.Succeeded {
			if old.LeaseID != 0 {
				rctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
				_, _ = c.etcd.Revoke(rctx, clientv3.LeaseID(old.LeaseID))
				cancel()
			}
			return nil
		}
	}
	return fmt.Errorf("volume %s qos lease release: too many concurrent updates", uuid)
}
