package cluster

// Phase 3.5: shared (RWX) volumes served over NFS. A shared volume is an ordinary
// replicated volume with an NFSShare: the agent of its Nexus node turns the Nexus into a
// local block device, mounts the file system and runs NFS-Ganesha on the share's port, and
// publishes where it serves in an NFSGateway record. Failover is the Nexus's: when the
// Nexus moves (node down, drain, korsctl rvol move) the gateway moves with it, and the old
// Nexus is fenced by the shards' reservations, so the old gateway's writes fail.

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// ErrNFSExpand: a shared volume's size is fixed in this stage (its gateway's block device
// and file system do not grow online yet).
var ErrNFSExpand = errors.New("shared (NFS) volumes cannot be expanded yet")

// ErrNFSAttach: a shared volume is mounted by its gateway, never attached as a block device.
var ErrNFSAttach = errors.New("shared (NFS) volumes are served by their gateway, not attached as block devices")

// ErrNoNFSPort: every port of the gateway range is taken.
var ErrNoNFSPort = errors.New("no free NFS gateway port")

// NFSOpts asks CreateVolume for a shared volume.
type NFSOpts struct {
	FSType string // ext4 (default) or xfs
}

// MinXFSBytes is the smallest xfs mkfs.xfs makes.
const MinXFSBytes = 300 << 20

func (o *NFSOpts) fsType(size uint64) (string, error) {
	switch o.FSType {
	case "", schema.FSExt4:
		return schema.FSExt4, nil
	case schema.FSXFS:
		if size < MinXFSBytes {
			return "", errors.New("an xfs shared volume needs at least 300 MiB")
		}
		return schema.FSXFS, nil
	}
	return "", fmt.Errorf("file system %q: want ext4 or xfs", o.FSType)
}

// usedNFSPorts reads the reserved gateway ports.
func (c *Client) usedNFSPorts(ctx context.Context) (map[int]bool, error) {
	get, err := c.etcd.Get(ctx, schema.NFSPortsPrefix(), clientv3.WithPrefix(), clientv3.WithKeysOnly())
	if err != nil {
		return nil, err
	}
	used := map[int]bool{}
	for _, kv := range get.Kvs {
		if p, err := strconv.Atoi(strings.TrimPrefix(string(kv.Key), schema.NFSPortsPrefix())); err == nil {
			used[p] = true
		}
	}
	return used, nil
}

// freeNFSPort returns the lowest unreserved port, skipping those in skip (taken by a
// racing create since the read).
func freeNFSPort(used, skip map[int]bool) (int, error) {
	for p := schema.NFSPortMin; p <= schema.NFSPortMax; p++ {
		if !used[p] && !skip[p] {
			return p, nil
		}
	}
	return 0, ErrNoNFSPort
}

// GetNFSGateway reads a shared volume's gateway record; ok is false when there is none.
func (c *Client) GetNFSGateway(ctx context.Context, uuid string) (schema.NFSGateway, bool, error) {
	get, err := c.etcd.Get(ctx, schema.NFSKey(uuid))
	if err != nil || len(get.Kvs) == 0 {
		return schema.NFSGateway{}, false, err
	}
	var g schema.NFSGateway
	if err := json.Unmarshal(get.Kvs[0].Value, &g); err != nil {
		return schema.NFSGateway{}, false, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
	}
	return g, true, nil
}

// ListNFSGateways returns every gateway record by volume UUID.
func (c *Client) ListNFSGateways(ctx context.Context) (map[string]schema.NFSGateway, error) {
	get, err := c.etcd.Get(ctx, schema.NFSPrefix(), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := map[string]schema.NFSGateway{}
	for _, kv := range get.Kvs {
		var g schema.NFSGateway
		if err := json.Unmarshal(kv.Value, &g); err != nil {
			return nil, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		out[strings.TrimPrefix(string(kv.Key), schema.NFSPrefix())] = g
	}
	return out, nil
}

// PutNFSGateway publishes where a shared volume is served. It is written only while g.Node
// still runs the volume's Nexus at g.Generation, in one transaction with that check, so a
// gateway that lost its Nexus (failover) can never overwrite its successor's record.
func (c *Client) PutNFSGateway(ctx context.Context, uuid string, g schema.NFSGateway) error {
	key := schema.VolumeKey(uuid)
	get, err := c.etcd.Get(ctx, key)
	if err != nil {
		return err
	}
	if len(get.Kvs) == 0 {
		return fmt.Errorf("%s: %w", uuid, ErrNotFound)
	}
	var v schema.Volume
	if err := json.Unmarshal(get.Kvs[0].Value, &v); err != nil {
		return err
	}
	if v.NFS == nil || v.State == schema.VolDeleting || v.NexusNode != g.Node || v.Generation != g.Generation {
		return fmt.Errorf("volume %s: gateway %s generation %d: %w", v.Name, g.Node, g.Generation, ErrStale)
	}
	if g.Since.IsZero() {
		g.Since = time.Now().UTC().Truncate(time.Second)
	}
	txn, err := c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
		Then(clientv3.OpPut(schema.NFSKey(uuid), mustJSON(g))).Commit()
	if err != nil {
		return err
	}
	if !txn.Succeeded {
		return fmt.Errorf("volume %s changed: %w", v.Name, ErrStale)
	}
	return nil
}

// ReleaseNFSGateway removes node's gateway record once node has stopped serving the volume
// (its Nexus moved away): the next gateway waits for that, see agent.awaitHandoff. A record
// of another node, or none, is left alone.
func (c *Client) ReleaseNFSGateway(ctx context.Context, uuid, node string) error {
	key := schema.NFSKey(uuid)
	get, err := c.etcd.Get(ctx, key)
	if err != nil || len(get.Kvs) == 0 {
		return err
	}
	var g schema.NFSGateway
	if err := json.Unmarshal(get.Kvs[0].Value, &g); err != nil {
		return fmt.Errorf("corrupt record %s: %w", key, err)
	}
	if g.Node != node {
		return nil
	}
	// Changed since the read: somebody else's record now, or the next pass tries again.
	_, err = c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
		Then(clientv3.OpDelete(key)).Commit()
	return err
}

// MarkNFSFormatted records that a shared volume's file system exists, from the gateway
// that made it (its Nexus node at that generation).
func (c *Client) MarkNFSFormatted(ctx context.Context, uuid, node string, gen uint64) error {
	_, err := c.updateVolume(ctx, uuid, func(v *schema.Volume) error {
		if v.NFS == nil {
			return fmt.Errorf("volume %s is not a shared volume", v.Name)
		}
		if v.NexusNode != node || v.Generation != gen {
			return fmt.Errorf("volume %s: %w", v.Name, ErrStale)
		}
		if v.NFS.Formatted {
			return errUnchanged
		}
		v.NFS.Formatted = true
		return nil
	}, nil)
	if errors.Is(err, errUnchanged) {
		return nil
	}
	return err
}

var errUnchanged = errors.New("unchanged")
