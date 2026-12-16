package cluster

import (
	"context"
	"errors"
	"fmt"
	"strings"
	"testing"
	"time"

	"nuvex/controlplane/internal/schema"
)

func TestSyncDisks(t *testing.T) {
	c := upCluster(t, 1)
	ctx := context.Background()
	t0 := time.Date(2026, 12, 16, 0, 0, 0, 0, time.UTC)
	mk := func(id, state string, seen time.Time) schema.Disk {
		return schema.Disk{ID: id, Name: id, Path: "/dev/" + id, SizeBytes: 1 << 30, Tier: "ssd", State: state, Seen: seen}
	}
	inv := []schema.Disk{mk("sda", schema.DiskEligible, t0), mk("sdb", schema.DiskIneligible, t0),
		mk("sdc", schema.DiskMember, t0)}
	check := func(what string, node string, put, del, wantPut, wantDel, wantN int) {
		t.Helper()
		if put != wantPut || del != wantDel {
			t.Fatalf("%s: %d written, %d deleted; want %d, %d", what, put, del, wantPut, wantDel)
		}
		ds, err := c.ListDisks(ctx, node)
		if err != nil || len(ds) != wantN {
			t.Fatalf("%s: %d records (%v), want %d", what, len(ds), err, wantN)
		}
	}
	put, del, err := c.SyncDisks(ctx, "n1", inv)
	if err != nil {
		t.Fatal(err)
	}
	check("first sync", "n1", put, del, 3, 0, 3)

	// Same disks seen later: nothing is written.
	for i := range inv {
		inv[i].Seen = t0.Add(time.Hour)
	}
	put, del, _ = c.SyncDisks(ctx, "n1", inv)
	check("steady", "n1", put, del, 0, 0, 3)

	// sda got partitioned, sdc was pulled out.
	inv[0].State, inv[0].Reason = schema.DiskIneligible, "has partitions: sda1"
	put, del, _ = c.SyncDisks(ctx, "n1", inv[:2])
	check("change", "n1", put, del, 1, 1, 2)
	ds, _ := c.ListDisks(ctx, "n1")
	if ds[0].ID != "sda" || ds[0].Reason != "has partitions: sda1" || ds[0].Node != "n1" {
		t.Fatalf("sda record: %+v", ds[0])
	}

	// Another node's inventory is separate; a duplicate id is recorded once.
	put, del, _ = c.SyncDisks(ctx, "n2", []schema.Disk{mk("sda", schema.DiskEligible, t0), mk("sda", schema.DiskEligible, t0),
		mk("bad/id", schema.DiskEligible, t0)})
	check("second node", "n2", put, del, 1, 0, 1)
	check("all nodes", "", 0, 0, 0, 0, 3)

	// More disks than one etcd transaction takes.
	var many []schema.Disk
	for i := range 200 {
		many = append(many, mk(fmt.Sprintf("d%03d", i), schema.DiskEligible, t0))
	}
	put, del, _ = c.SyncDisks(ctx, "n3", many)
	check("200 disks", "n3", put, del, 200, 0, 200)
	put, del, _ = c.SyncDisks(ctx, "n3", nil)
	check("all gone", "n3", put, del, 0, 200, 0)
}

func TestDiskClaimRequests(t *testing.T) {
	c := upCluster(t, 1)
	ctx := context.Background()
	if _, _, err := c.SyncDisks(ctx, "n1", []schema.Disk{
		{ID: "e1", Name: "sdb", State: schema.DiskEligible},
		{ID: "i1", Name: "sdc", State: schema.DiskIneligible, Reason: "has partitions: sdc1"},
	}); err != nil {
		t.Fatal(err)
	}
	if err := c.RequestDiskClaim(ctx, "n1", "nope"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("claim of an unknown disk: %v", err)
	}
	if err := c.RequestDiskClaim(ctx, "n1", "i1"); err == nil || !strings.Contains(err.Error(), "has partitions") {
		t.Fatalf("claim of an ineligible disk: %v", err)
	}
	if err := c.RequestDiskClaim(ctx, "n1", "e1"); err != nil {
		t.Fatal(err)
	}
	reqs, err := c.ListDiskClaims(ctx, "n1")
	if err != nil || len(reqs) != 1 || reqs["e1"].Requested.IsZero() {
		t.Fatalf("requests: %v %v", reqs, err)
	}
	if err := c.FinishDiskClaim(ctx, "n1", "e1", reqs["e1"], "disk busy"); err != nil {
		t.Fatal(err)
	}
	if reqs, _ = c.ListDiskClaims(ctx, "n1"); reqs["e1"].Error != "disk busy" {
		t.Fatalf("after a failure: %+v", reqs["e1"])
	}
	if err := c.FinishDiskClaim(ctx, "n1", "e1", reqs["e1"], ""); err != nil {
		t.Fatal(err)
	}
	if reqs, _ = c.ListDiskClaims(ctx, "n1"); len(reqs) != 0 {
		t.Fatalf("after success: %v", reqs)
	}
}
