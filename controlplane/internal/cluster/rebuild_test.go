package cluster

import (
	"context"
	"testing"

	clientv3 "go.etcd.io/etcd/client/v3"

	"korslab/controlplane/internal/schema"
)

// Phase 3.2: rebuild records are synced per volume under a lease, listed in order, and
// removed with the volume.
func TestRebuildRecords(t *testing.T) {
	c := upCluster(t, 3)
	ctx := context.Background()
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "rb", SizeBytes: 1 << 30, Replicas: 2})
	if err != nil {
		t.Fatal(err)
	}
	recs := []schema.Rebuild{
		{Volume: "rb", UUID: v.UUID, PG: 0, Member: 3, Node: "n3", TotalBytes: 10, LeftBytes: 5},
		{Volume: "rb", UUID: v.UUID, PG: 0, Member: 2, Node: "n2"},
		{Volume: "rb", UUID: v.UUID, PG: 1, Member: 2, Node: "n2"},
	}
	if err := c.SyncRebuilds(ctx, v.UUID, recs); err != nil {
		t.Fatal(err)
	}
	// Another volume's record is listed with every volume, not with this one.
	if err := c.SyncRebuilds(ctx, "other-uuid", []schema.Rebuild{{Volume: "a", UUID: "other-uuid"}}); err != nil {
		t.Fatal(err)
	}
	got, err := c.ListRebuilds(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 3 || got[0].Member != 2 || got[1].Member != 3 || got[2].PG != 1 {
		t.Fatalf("listed %+v", got)
	}
	if all, _ := c.ListRebuilds(ctx, ""); len(all) != 4 || all[0].Volume != "a" {
		t.Fatalf("all volumes: %+v", all)
	}
	kv, err := c.etcd.Get(ctx, schema.RebuildKey(v.UUID, 0, 3))
	if err != nil || len(kv.Kvs) != 1 || kv.Kvs[0].Lease == 0 {
		t.Fatalf("record without a lease: %+v %v", kv, err)
	}
	// Sync to one record: the others go.
	if err := c.SyncRebuilds(ctx, v.UUID, recs[2:]); err != nil {
		t.Fatal(err)
	}
	if got, _ = c.ListRebuilds(ctx, v.UUID); len(got) != 1 || got[0].PG != 1 {
		t.Fatalf("after sync to one: %+v", got)
	}
	// Deleting the volume (no shards here, so its records go at once) removes them too.
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	get, err := c.etcd.Get(ctx, schema.VolumeRebuildsPrefix(v.UUID), clientv3.WithPrefix(), clientv3.WithCountOnly())
	if err != nil || get.Count != 0 {
		t.Fatalf("rebuild records after delete: %d (%v)", get.Count, err)
	}
}
