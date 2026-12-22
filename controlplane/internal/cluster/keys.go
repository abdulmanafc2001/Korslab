package cluster

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"time"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// Errors of the key-record operations.
var (
	ErrKeyNotFound = errors.New("encryption key not found")
	ErrKeyExists   = errors.New("encryption key already exists")
	ErrKeyProvider = errors.New("encryption key provider required")
	ErrKeyCorrupt  = errors.New("corrupt encryption key record")
)

func validateKeyRecord(rec schema.KeyRecord) error {
	if rec.LineageID == "" {
		return fmt.Errorf("%w: empty lineage id", ErrKeyCorrupt)
	}
	if rec.KEKID == "" || len(rec.WrappedDEK) == 0 {
		return fmt.Errorf("%w: missing kek_id or wrapped_dek", ErrKeyCorrupt)
	}
	return nil
}

// GetKeyRecord reads the wrapped DEK of a lineage.
func (c *Client) GetKeyRecord(ctx context.Context, lineageID string) (schema.KeyRecord, error) {
	if lineageID == "" {
		return schema.KeyRecord{}, ErrKeyNotFound
	}
	get, err := c.etcd.Get(ctx, schema.KeyRecordKey(lineageID))
	if err != nil {
		return schema.KeyRecord{}, err
	}
	if len(get.Kvs) == 0 {
		return schema.KeyRecord{}, fmt.Errorf("%s: %w", lineageID, ErrKeyNotFound)
	}
	var rec schema.KeyRecord
	if err := json.Unmarshal(get.Kvs[0].Value, &rec); err != nil {
		return schema.KeyRecord{}, fmt.Errorf("corrupt record %s: %w", get.Kvs[0].Key, err)
	}
	if rec.LineageID == "" {
		rec.LineageID = lineageID
	}
	if rec.LineageID != lineageID {
		return schema.KeyRecord{}, fmt.Errorf("%w: record %s names lineage %s", ErrKeyCorrupt, lineageID, rec.LineageID)
	}
	if err := validateKeyRecord(rec); err != nil {
		return schema.KeyRecord{}, fmt.Errorf("%s: %w", lineageID, err)
	}
	return rec, nil
}

// ListKeyRecords returns every wrapped key record, sorted by lineage id.
func (c *Client) ListKeyRecords(ctx context.Context) ([]schema.KeyRecord, error) {
	get, err := c.etcd.Get(ctx, schema.KeysPrefix(), clientv3.WithPrefix())
	if err != nil {
		return nil, err
	}
	out := make([]schema.KeyRecord, 0, len(get.Kvs))
	for _, kv := range get.Kvs {
		var rec schema.KeyRecord
		if err := json.Unmarshal(kv.Value, &rec); err != nil {
			return nil, fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		if rec.LineageID == "" {
			rec.LineageID = schema.IDFromKey(string(kv.Key))
		}
		if err := validateKeyRecord(rec); err != nil {
			return nil, fmt.Errorf("%s: %w", rec.LineageID, err)
		}
		out = append(out, rec)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].LineageID < out[j].LineageID })
	return out, nil
}

// CreateKeyRecord stores a new wrapped key record. It refuses to overwrite an existing
// lineage key. CreateVolume normally creates its root key in the same transaction as the
// volume record; this helper is for tests and tools.
func (c *Client) CreateKeyRecord(ctx context.Context, rec schema.KeyRecord) error {
	if err := validateKeyRecord(rec); err != nil {
		return err
	}
	if rec.Created.IsZero() {
		rec.Created = time.Now().UTC().Truncate(time.Second)
	}
	key := schema.KeyRecordKey(rec.LineageID)
	txn, err := c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.CreateRevision(key), "=", 0)).
		Then(clientv3.OpPut(key, mustJSON(rec))).Commit()
	if err != nil {
		return err
	}
	if !txn.Succeeded {
		return fmt.Errorf("%s: %w", rec.LineageID, ErrKeyExists)
	}
	return nil
}

// PutKeyRecord replaces a key record (used by KEK rotation).
func (c *Client) PutKeyRecord(ctx context.Context, rec schema.KeyRecord) error {
	if err := validateKeyRecord(rec); err != nil {
		return err
	}
	if rec.Created.IsZero() {
		rec.Created = time.Now().UTC().Truncate(time.Second)
	}
	_, err := c.etcd.Put(ctx, schema.KeyRecordKey(rec.LineageID), mustJSON(rec))
	return err
}

// DeleteKeyRecord removes a lineage's wrapped key.
func (c *Client) DeleteKeyRecord(ctx context.Context, lineageID string) error {
	if lineageID == "" {
		return nil
	}
	_, err := c.etcd.Delete(ctx, schema.KeyRecordKey(lineageID))
	return err
}

// maybeDeleteKey removes a key record when no volume or snapshot of its lineage exists
// any more. Both lists are read at one revision, and the delete is conditioned on the
// key record not changing meanwhile, so a concurrent cleanup cannot remove a newer key.
func (c *Client) maybeDeleteKey(ctx context.Context, lineageID string) error {
	if lineageID == "" {
		return nil
	}
	key := schema.KeyRecordKey(lineageID)
	get, err := c.etcd.Get(ctx, key)
	if err != nil || len(get.Kvs) == 0 {
		return err
	}
	rev := clientv3.WithRev(get.Header.Revision)
	vols, err := c.etcd.Get(ctx, schema.VolumesPrefix(), clientv3.WithPrefix(), rev)
	if err != nil {
		return err
	}
	for _, kv := range vols.Kvs {
		var v schema.Volume
		if err := json.Unmarshal(kv.Value, &v); err != nil {
			return fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		if v.Encrypted && v.LineageID == lineageID {
			return nil
		}
	}
	snaps, err := c.etcd.Get(ctx, schema.SnapshotsPrefix(), clientv3.WithPrefix(), rev)
	if err != nil {
		return err
	}
	for _, kv := range snaps.Kvs {
		var s schema.Snapshot
		if err := json.Unmarshal(kv.Value, &s); err != nil {
			return fmt.Errorf("corrupt record %s: %w", kv.Key, err)
		}
		if s.Encrypted && s.LineageID == lineageID {
			return nil
		}
	}
	_, err = c.etcd.Txn(ctx).
		If(clientv3.Compare(clientv3.ModRevision(key), "=", get.Kvs[0].ModRevision)).
		Then(clientv3.OpDelete(key)).Commit()
	return err
}
