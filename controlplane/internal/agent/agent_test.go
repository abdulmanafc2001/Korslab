package agent

import (
	"context"
	"io"
	"log/slog"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

func startAgentEtcd(t *testing.T) string {
	t.Helper()
	bin := os.Getenv("NVX_ETCD_BIN")
	if bin == "" {
		if p, err := exec.LookPath("etcd"); err == nil {
			bin = p
		} else if p, _ := filepath.Abs("../../../.tools/bin/etcd"); fileExists(p) {
			bin = p
		} else {
			t.Skip("etcd binary not found")
		}
	}
	free := func() int {
		l, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			t.Fatal(err)
		}
		defer l.Close()
		return l.Addr().(*net.TCPAddr).Port
	}
	client, peer := free(), free()
	cu, pu := "http://127.0.0.1:"+itoa(client), "http://127.0.0.1:"+itoa(peer)
	cmd := exec.Command(bin, "--data-dir", t.TempDir(), "--name", "t",
		"--listen-client-urls", cu, "--advertise-client-urls", cu,
		"--listen-peer-urls", pu, "--initial-advertise-peer-urls", pu,
		"--initial-cluster", "t="+pu, "--log-level", "error")
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill(); _, _ = cmd.Process.Wait() })
	ep := "127.0.0.1:" + itoa(client)
	for i := 0; i < 100; i++ {
		if conn, err := net.DialTimeout("tcp", ep, 100*time.Millisecond); err == nil {
			conn.Close()
			return ep
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatal("etcd did not start")
	return ""
}

func HostNQNForTest(node string) string { return "nqn.2026-12.io.korslab:host-" + node }

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b [20]byte
	i := len(b)
	for n > 0 {
		i--
		b[i] = byte('0' + n%10)
		n /= 10
	}
	return string(b[i:])
}

func fileExists(p string) bool { _, err := os.Stat(p); return err == nil }

func TestAgentVolumeAttachExpandSnapshotRestore(t *testing.T) {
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
		Log: slog.New(slog.NewTextHandler(io.Discard, nil))}

	reconcile := func(what string) {
		t.Helper()
		if err := a.Reconcile(ctx); err != nil {
			t.Fatalf("reconcile (%s): %v", what, err)
		}
	}

	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-agent", SizeBytes: 8 << 20, Replicas: 1})
	if err != nil {
		t.Fatal(err)
	}
	reconcile("create")
	st, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if st.State != schema.VolReady || !st.Initialized || st.AppliedSizeBytes != 8<<20 {
		t.Fatalf("volume after reconcile: %+v", st.Volume)
	}
	if len(st.Shards) != 1 || st.Shards[0].SizeBytes != 8<<20 {
		t.Fatalf("shard record after reconcile: %+v", st.Shards)
	}
	shardVol, ok := dp.volume(ShardName(v.UUID))
	if !ok || shardVol.SizeMB != 8<<20>>20+MetaMB || shardVol.Snapshot {
		t.Fatalf("local shard: %+v ok=%v", shardVol, ok)
	}
	shardSub, ok := dp.subsystem(a.ShardNQN(v.UUID))
	if !ok || !shardSub.AllowAnyHost {
		t.Fatalf("shard export: %+v ok=%v", shardSub, ok)
	}
	volSub, ok := dp.subsystem(a.VolumeNQN(v.Name))
	if !ok || !volSub.AllowAnyHost || len(volSub.Hosts) != 0 {
		t.Fatalf("legacy volume export should allow any host: %+v", volSub)
	}
	rv, ok := dp.rvol(v.Name)
	if !ok || rv.SizeMB != 8 || rv.Generation != st.Generation {
		t.Fatalf("rvol: %+v ok=%v", rv, ok)
	}

	// CSI attach restricts only the Nexus export to the attached host NQN.
	hostNQN := HostNQNForTest("k8s-node-1")
	if _, err := c.AttachVolume(ctx, v.UUID, "k8s-node-1", hostNQN); err != nil {
		t.Fatal(err)
	}
	reconcile("attach")
	volSub, _ = dp.subsystem(a.VolumeNQN(v.Name))
	if volSub.AllowAnyHost || !slices.Equal(volSub.Hosts, []string{hostNQN}) {
		t.Fatalf("attached volume export: %+v (want only %s)", volSub, hostNQN)
	}
	if s, _ := dp.subsystem(a.ShardNQN(v.UUID)); !s.AllowAnyHost {
		t.Fatalf("shard export must stay allow_any_host: %+v", s)
	}
	if _, err := c.DetachVolume(ctx, v.UUID, "k8s-node-1"); err != nil {
		t.Fatal(err)
	}
	reconcile("detach")
	if volSub, _ = dp.subsystem(a.VolumeNQN(v.Name)); !volSub.AllowAnyHost || len(volSub.Hosts) != 0 {
		t.Fatalf("volume export after detach: %+v", volSub)
	}

	// Expansion grows the local shard, publishes Shard.SizeBytes and then grows the Nexus.
	if _, err := c.ExpandVolume(ctx, v.UUID, 16<<20); err != nil {
		t.Fatal(err)
	}
	reconcile("expand")
	st, err = c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if st.SizeBytes != 16<<20 || st.AppliedSizeBytes != 16<<20 || st.Shards[0].SizeBytes != 16<<20 {
		t.Fatalf("expanded volume: size=%d applied=%d shard=%+v", st.SizeBytes, st.AppliedSizeBytes, st.Shards[0])
	}
	if shardVol, _ = dp.volume(ShardName(v.UUID)); shardVol.SizeMB != 16+MetaMB {
		t.Fatalf("grown shard size %d MiB, want %d", shardVol.SizeMB, 16+MetaMB)
	}
	if rv, _ = dp.rvol(v.Name); rv.SizeMB != 16 {
		t.Fatalf("grown rvol size %d MiB, want 16", rv.SizeMB)
	}

	// Snapshot freezes, snapshots each member's shard, thaws, and becomes ready.
	snap, err := c.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{Name: "snap-agent", SourceRef: v.UUID})
	if err != nil {
		t.Fatal(err)
	}
	reconcile("snapshot")
	sst, err := c.GetSnapshot(ctx, snap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if sst.State != schema.SnapshotReady {
		t.Fatalf("snapshot state: %+v nodes=%+v", sst.Snapshot, sst.Nodes)
	}
	snapVol, ok := dp.volume(schema.SnapshotVolumeName(snap.UUID))
	if !ok || !snapVol.Snapshot || snapVol.SizeMB != 16+MetaMB {
		t.Fatalf("local snapshot volume: %+v ok=%v", snapVol, ok)
	}
	if rv, _ = dp.rvol(v.Name); rv.Frozen {
		t.Fatal("snapshot barrier still frozen after snapshot")
	}

	// Restore clones the local shard snapshot and grows it to the larger requested size.
	restored, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-restored-agent",
		SizeBytes: 32 << 20, Replicas: 1, SourceSnapshot: snap.UUID})
	if err != nil {
		t.Fatal(err)
	}
	reconcile("restore")
	rst, err := c.GetVolume(ctx, restored.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if rst.State != schema.VolReady || rst.SourceSnapshot != snap.UUID || !slices.Equal(rst.Members, sst.Members) {
		t.Fatalf("restored volume: %+v", rst.Volume)
	}
	if dp.callCount("nvx_vol_clone") != 1 {
		t.Fatalf("nvx_vol_clone calls = %d, want 1", dp.callCount("nvx_vol_clone"))
	}
	if cloned, _ := dp.volume(ShardName(restored.UUID)); cloned.SizeMB != 32+MetaMB {
		t.Fatalf("restored shard size %d MiB, want %d", cloned.SizeMB, 32+MetaMB)
	}

	// Deleting the snapshot removes the local snapshot volume and the etcd records.
	if _, err := c.DeleteSnapshot(ctx, snap.UUID); err != nil {
		t.Fatal(err)
	}
	reconcile("delete snapshot")
	if _, ok := dp.volume(schema.SnapshotVolumeName(snap.UUID)); ok {
		t.Fatal("local snapshot volume still exists")
	}
	if _, err := c.GetSnapshot(ctx, snap.UUID); err == nil {
		t.Fatal("snapshot record still exists")
	}

	// Application-consistent snapshot waits for the node fsfreeze hook before the barrier.
	if _, err := c.AttachVolume(ctx, v.UUID, "k8s-node-1", HostNQNForTest("k8s-node-1")); err != nil {
		t.Fatal(err)
	}
	appSnap, err := c.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{Name: "snap-app-agent",
		SourceRef: v.UUID, ApplicationConsistent: true})
	if err != nil {
		t.Fatal(err)
	}
	reconcile("app snapshot wait freeze")
	ast, err := c.GetSnapshot(ctx, appSnap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if ast.State != schema.SnapshotCreating || ast.Phase != schema.SnapshotPhaseFreezing || ast.HostNode != "k8s-node-1" {
		t.Fatalf("app snapshot before freeze: %+v", ast.Snapshot)
	}
	if rv, _ = dp.rvol(v.Name); rv.Frozen {
		t.Fatal("Nexus barrier froze before the application fsfreeze hook")
	}
	if _, ok := dp.volume(schema.SnapshotVolumeName(appSnap.UUID)); ok {
		t.Fatal("shard snapshot taken before the application fsfreeze hook")
	}
	if err := c.PutSnapshotFreeze(ctx, appSnap.UUID, "k8s-node-1", schema.SnapshotFreezeNode{Frozen: true}); err != nil {
		t.Fatal(err)
	}
	reconcile("app snapshot after freeze")
	ast, err = c.GetSnapshot(ctx, appSnap.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if ast.State != schema.SnapshotReady {
		t.Fatalf("app snapshot state after freeze: %+v", ast.Snapshot)
	}
	if _, ok := dp.volume(schema.SnapshotVolumeName(appSnap.UUID)); !ok {
		t.Fatal("app snapshot local shard snapshot missing")
	}
	if rv, _ = dp.rvol(v.Name); rv.Frozen {
		t.Fatal("Nexus barrier still frozen after app snapshot")
	}
	if _, err := c.DeleteSnapshot(ctx, appSnap.UUID); err != nil {
		t.Fatal(err)
	}
	reconcile("delete app snapshot")
	if _, err := c.GetSnapshot(ctx, appSnap.UUID); err == nil {
		t.Fatal("app snapshot record still exists")
	}
}
