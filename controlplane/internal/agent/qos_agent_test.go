package agent

import (
	"context"
	"io"
	"log/slog"
	"path/filepath"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

func TestAgentAppliesAndReleasesQoS(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	node := schema.Node{ID: "node-0", Rack: "r0", WeightTB: 1, Addr: "10.0.0.1:4420"}
	if _, err := c.RegisterNode(ctx, node); err != nil {
		t.Fatal(err)
	}
	go func() { _ = c.Heartbeat(ctx, node.ID, "test", 5*time.Second, nil) }()
	deadline := time.Now().Add(5 * time.Second)
	for {
		ns, _ := c.ListNodes(ctx)
		if len(ns) == 1 && ns[0].Up {
			node = ns[0].Node
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("node did not become up")
		}
		time.Sleep(20 * time.Millisecond)
	}
	dp := startFakeDP(t)
	a := &Agent{Node: node, C: c, RPC: dp.path, CommitSock: filepath.Join(t.TempDir(), "commit.sock"),
		Log: slog.New(slog.NewTextHandler(io.Discard, nil)), QoSLeaseTTL: 5 * time.Second, QoSLeaseRenew: time.Second}
	reconcile := func(what string) {
		t.Helper()
		if err := a.Reconcile(ctx); err != nil {
			t.Fatalf("reconcile (%s): %v", what, err)
		}
	}

	q := schema.QoS{MaxIOPS: 1000, MaxBytesPerSec: 10 << 20, BurstIOPS: 2000}
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-qos", SizeBytes: 8 << 20, Replicas: 1, QoS: q})
	if err != nil {
		t.Fatal(err)
	}
	reconcile("create")
	st, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	rv, ok := dp.rvol(v.Name)
	if !ok || rv.MaxIOPS != q.MaxIOPS || rv.MaxBytesPerSec != q.MaxBytesPerSec || rv.BurstIOPS != q.BurstIOPS {
		t.Fatalf("rvol after create: %+v ok=%v", rv, ok)
	}
	l, ok, err := c.GetQoSLease(ctx, v.UUID)
	if err != nil || !ok || l.Node != node.ID || l.Generation != st.Generation || l.QoS != q {
		t.Fatalf("lease after create: %+v ok=%v err=%v", l, ok, err)
	}

	q2 := schema.QoS{MaxBytesPerSec: 4 << 20}
	if _, err := c.SetVolumeQoS(ctx, v.UUID, q2); err != nil {
		t.Fatal(err)
	}
	reconcile("update")
	rv, _ = dp.rvol(v.Name)
	if rv.MaxIOPS != 0 || rv.MaxBytesPerSec != q2.MaxBytesPerSec || rv.BurstIOPS != 0 {
		t.Fatalf("rvol after QoS update: %+v", rv)
	}
	l, ok, err = c.GetQoSLease(ctx, v.UUID)
	if err != nil || !ok || l.QoS != q2 {
		t.Fatalf("lease after QoS update: %+v ok=%v err=%v", l, ok, err)
	}
	calls := dp.callCount("nvx_rvol_qos")
	reconcile("unchanged")
	if dp.callCount("nvx_rvol_qos") != calls {
		t.Fatal("unchanged QoS was re-applied to the data plane")
	}

	if _, err := c.SetVolumeQoS(ctx, v.UUID, schema.QoS{}); err != nil {
		t.Fatal(err)
	}
	reconcile("clear")
	rv, _ = dp.rvol(v.Name)
	if rv.MaxIOPS != 0 || rv.MaxBytesPerSec != 0 || rv.BurstIOPS != 0 {
		t.Fatalf("rvol after QoS clear: %+v", rv)
	}
	if _, ok, err := c.GetQoSLease(ctx, v.UUID); err != nil || ok {
		t.Fatalf("lease after QoS clear: ok=%v err=%v", ok, err)
	}

	if _, err := c.SetVolumeQoS(ctx, v.UUID, q); err != nil {
		t.Fatal(err)
	}
	reconcile("re-enable")
	if _, ok, err := c.GetQoSLease(ctx, v.UUID); err != nil || !ok {
		t.Fatalf("lease after QoS re-enable: ok=%v err=%v", ok, err)
	}
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	reconcile("delete")
	if _, ok, err := c.GetQoSLease(ctx, v.UUID); err != nil || ok {
		t.Fatalf("lease after volume delete: ok=%v err=%v", ok, err)
	}
	if _, err := c.GetVolume(ctx, v.UUID); err == nil {
		t.Fatal("volume record still exists after delete")
	}
}
