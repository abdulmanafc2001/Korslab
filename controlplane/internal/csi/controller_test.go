package csi

import (
	"context"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/agent"
	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

func startCSIEtcd(t *testing.T) string {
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
	cu, pu := fmt.Sprintf("http://127.0.0.1:%d", client), fmt.Sprintf("http://127.0.0.1:%d", peer)
	cmd := exec.Command(bin, "--data-dir", t.TempDir(), "--name", "t",
		"--listen-client-urls", cu, "--advertise-client-urls", cu,
		"--listen-peer-urls", pu, "--initial-advertise-peer-urls", pu,
		"--initial-cluster", "t="+pu, "--log-level", "error")
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill(); _, _ = cmd.Process.Wait() })
	ep := fmt.Sprintf("127.0.0.1:%d", client)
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

func fileExists(p string) bool { _, err := os.Stat(p); return err == nil }

func upCSICluster(t *testing.T, nodes int) (*cluster.Client, *Controller, context.CancelFunc) {
	t.Helper()
	c, err := cluster.Dial([]string{startCSIEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	for i := 0; i < nodes; i++ {
		id := fmt.Sprintf("node-%d", i)
		if _, err := c.RegisterNode(ctx, schema.Node{ID: id, Rack: fmt.Sprintf("r%d", i), WeightTB: 1,
			Addr: fmt.Sprintf("10.0.0.%d:4420", i+1)}); err != nil {
			t.Fatal(err)
		}
		go func(id string) { _ = c.Heartbeat(ctx, id, "test", 5*time.Second, nil) }(id)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		ns, _ := c.ListNodes(ctx)
		up := 0
		for _, n := range ns {
			if n.Up {
				up++
			}
		}
		if up == nodes {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("nodes did not become up")
		}
		time.Sleep(20 * time.Millisecond)
	}
	ctrl := &Controller{C: c, Timeout: 5 * time.Second, Poll: 10 * time.Millisecond}
	return c, ctrl, cancel
}

// simulateAgents plays the agents' part of create, expand, snapshot, snapshot-delete and
// volume-delete so the CSI controller can be tested without data planes.
func simulateAgents(t *testing.T, ctx context.Context, c *cluster.Client) {
	t.Helper()
	go func() {
		tick := time.NewTicker(10 * time.Millisecond)
		defer tick.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-tick.C:
			}
			vols, err := c.ListVolumes(ctx)
			if err != nil {
				continue
			}
			byUUID := map[string]schema.Volume{}
			for _, v := range vols {
				byUUID[v.UUID] = v
				switch v.State {
				case schema.VolCreating:
					cv, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
					if err == nil {
						_ = c.MarkInitialized(ctx, v.UUID, cv.Generation)
					}
				case schema.VolReady:
					if v.AppliedSizeBytes > 0 && v.AppliedSizeBytes < v.SizeBytes {
						_ = c.MarkExpanded(ctx, v.UUID, v.SizeBytes)
					}
				case schema.VolDeleting:
					_ = c.RemoveShard(ctx, v.UUID, "__none__")
				}
			}
			snaps, err := c.ListSnapshots(ctx)
			if err != nil {
				continue
			}
			for _, s := range snaps {
				switch s.State {
				case schema.SnapshotCreating:
					v, ok := byUUID[s.SourceUUID]
					if !ok {
						continue
					}
					if s.Phase == "" {
						if _, err := c.BeginSnapshotPhase(ctx, s.UUID, s.OwnerNode, s.Generation, nil, nil); err != nil {
							continue
						}
					}
					for _, m := range s.Members {
						_ = c.PutSnapshotNode(ctx, s.UUID, m.Node, schema.SnapshotNode{Done: true})
					}
					_ = c.FinishSnapshot(ctx, s.UUID, s.OwnerNode, true, "")
					_ = v
				case schema.SnapshotDeleting, schema.SnapshotFailed:
					for _, m := range s.Members {
						_ = c.PutSnapshotNode(ctx, s.UUID, m.Node, schema.SnapshotNode{Deleted: true})
					}
					_ = c.FinishSnapshotDelete(ctx, s.UUID)
				}
			}
		}
	}()
}

func TestControllerCreatePublishDelete(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 4)
	simulateAgents(t, ctx, c)

	size := uint64(100 << 20)
	resp, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{
		Name: "pvc-one", CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)},
		Parameters: map[string]string{"replicas": "2"},
		VolumeCapabilities: []*csi.VolumeCapability{{AccessType: &csi.VolumeCapability_Mount{
			Mount: &csi.VolumeCapability_MountVolume{FsType: "ext4"}},
			AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}}},
	})
	if err != nil {
		t.Fatal(err)
	}
	if resp.Volume.VolumeId == "" || resp.Volume.CapacityBytes != int64(size) {
		t.Fatalf("create response: %+v", resp.Volume)
	}
	st, err := c.GetVolume(ctx, "pvc-one")
	if err != nil {
		t.Fatal(err)
	}
	if len(st.Members) != 2 || st.State != schema.VolReady {
		t.Fatalf("volume after create: %+v", st.Volume)
	}
	// Same name and size is idempotent.
	again, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-one",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, Parameters: map[string]string{"replicas": "2"}})
	if err != nil || again.Volume.VolumeId != resp.Volume.VolumeId {
		t.Fatalf("idempotent create: %+v, %v", again, err)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-one",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size << 1)}}); status.Code(err) != codes.AlreadyExists {
		t.Fatalf("same name different size: %v (want AlreadyExists)", err)
	}

	pub, err := ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{
		VolumeId: resp.Volume.VolumeId, NodeId: "node-0",
		VolumeCapability: &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Block{Block: &csi.VolumeCapability_BlockVolume{}},
			AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}},
	})
	if err != nil {
		t.Fatal(err)
	}
	pc := pub.PublishContext
	if pc["traddr"] == "" || pc["trsvcid"] != "4420" || pc["subnqn"] != agent.DefaultNQN+":vol-pvc-one" ||
		pc["hostnqn"] != HostNQN("node-0") || pc["tls"] != "" {
		t.Fatalf("publish context: %v", pc)
	}
	att, err := c.GetVolume(ctx, "pvc-one")
	if err != nil || att.AttachedNode != "node-0" || att.AttachedHostNQN != HostNQN("node-0") {
		t.Fatalf("attach record: %+v, %v", att.Volume, err)
	}
	// The Nexus node now serves over TLS: publishing again says so, and says nothing more.
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		t.Fatal(err)
	}
	for _, n := range nodes {
		if n.ID != att.NexusNode {
			continue
		}
		if _, err := c.RegisterNode(ctx, schema.Node{ID: n.ID, Rack: n.Rack, WeightTB: 1, Addr: n.Addr, TLS: true}); err != nil {
			t.Fatal(err)
		}
	}
	pub, err = ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{
		VolumeId: resp.Volume.VolumeId, NodeId: "node-0",
		VolumeCapability: &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Block{Block: &csi.VolumeCapability_BlockVolume{}},
			AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}},
	})
	if err != nil || pub.PublishContext["tls"] != "true" || len(pub.PublishContext) != len(pc)+1 {
		t.Fatalf("publish context under TLS: %v, %v", pub, err)
	}
	if _, err := ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{
		VolumeId: resp.Volume.VolumeId, NodeId: "node-1",
		VolumeCapability: &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Block{Block: &csi.VolumeCapability_BlockVolume{}},
			AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}},
	}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("publish to second node: %v (want FailedPrecondition)", err)
	}
	if _, err := ctrl.DeleteVolume(ctx, &csi.DeleteVolumeRequest{VolumeId: resp.Volume.VolumeId}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("delete while attached: %v", err)
	}
	if _, err := ctrl.ControllerUnpublishVolume(ctx, &csi.ControllerUnpublishVolumeRequest{
		VolumeId: resp.Volume.VolumeId, NodeId: "node-0"}); err != nil {
		t.Fatal(err)
	}
	if att, _ := c.GetVolume(ctx, "pvc-one"); att.AttachedNode != "" {
		t.Fatalf("still attached: %+v", att.Volume)
	}
	if _, err := ctrl.DeleteVolume(ctx, &csi.DeleteVolumeRequest{VolumeId: resp.Volume.VolumeId}); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetVolume(ctx, "pvc-one"); err == nil {
		t.Fatal("volume still exists after delete")
	}
	if _, err := ctrl.DeleteVolume(ctx, &csi.DeleteVolumeRequest{VolumeId: resp.Volume.VolumeId}); err != nil {
		t.Fatalf("idempotent delete: %v", err)
	}
}

func TestControllerExpand(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 4)
	simulateAgents(t, ctx, c)
	size := uint64(64 << 20)
	resp, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-exp",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ctrl.ControllerExpandVolume(ctx, &csi.ControllerExpandVolumeRequest{
		VolumeId: resp.Volume.VolumeId, CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}}); err != nil {
		t.Fatalf("equal-size expand: %v", err)
	}
	target := uint64(128 << 20)
	exp, err := ctrl.ControllerExpandVolume(ctx, &csi.ControllerExpandVolumeRequest{
		VolumeId: resp.Volume.VolumeId, CapacityRange: &csi.CapacityRange{RequiredBytes: int64(target)}})
	if err != nil {
		t.Fatal(err)
	}
	if exp.CapacityBytes != int64(target) || !exp.NodeExpansionRequired {
		t.Fatalf("expand response: %+v", exp)
	}
	if _, err := ctrl.ControllerExpandVolume(ctx, &csi.ControllerExpandVolumeRequest{
		VolumeId: resp.Volume.VolumeId, CapacityRange: &csi.CapacityRange{RequiredBytes: int64(32 << 20)}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("shrink: %v", err)
	}
}

func TestControllerSnapshotRestoreDelete(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 4)
	simulateAgents(t, ctx, c)
	size := uint64(64 << 20)
	src, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-src",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size)}, Parameters: map[string]string{"replicas": "2"}})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-bad",
		SourceVolumeId: src.Volume.VolumeId, Parameters: map[string]string{"fsfreeze": "maybe"}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("invalid fsfreeze parameter: %v", err)
	}
	if _, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-unattached",
		SourceVolumeId: src.Volume.VolumeId, Parameters: map[string]string{"fsfreeze": "true"}}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("fsfreeze on unattached volume: %v", err)
	}
	snap, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-one", SourceVolumeId: src.Volume.VolumeId})
	if err != nil {
		t.Fatal(err)
	}
	if !snap.Snapshot.ReadyToUse || snap.Snapshot.SourceVolumeId != src.Volume.VolumeId || snap.Snapshot.SizeBytes != int64(size) {
		t.Fatalf("snapshot response: %+v", snap.Snapshot)
	}
	again, err := ctrl.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: "snap-one", SourceVolumeId: src.Volume.VolumeId})
	if err != nil || again.Snapshot.SnapshotId != snap.Snapshot.SnapshotId {
		t.Fatalf("idempotent snapshot: %+v, %v", again, err)
	}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-restored",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(32 << 20)},
		VolumeContentSource: &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
			Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: snap.Snapshot.SnapshotId}}}}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("restore smaller than snapshot: %v", err)
	}
	restored, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-restored",
		CapacityRange: &csi.CapacityRange{RequiredBytes: int64(size << 1)},
		VolumeContentSource: &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
			Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: snap.Snapshot.SnapshotId}}}})
	if err != nil {
		t.Fatal(err)
	}
	rv, err := c.GetVolume(ctx, restored.Volume.VolumeId)
	if err != nil {
		t.Fatal(err)
	}
	if rv.SourceSnapshot != snap.Snapshot.SnapshotId || rv.SizeBytes != size<<1 || len(rv.Members) != 2 {
		t.Fatalf("restored volume: %+v", rv.Volume)
	}
	if _, err := ctrl.DeleteSnapshot(ctx, &csi.DeleteSnapshotRequest{SnapshotId: snap.Snapshot.SnapshotId}); err != nil {
		t.Fatal(err)
	}
	if _, err := c.GetSnapshot(ctx, snap.Snapshot.SnapshotId); err == nil {
		t.Fatal("snapshot still exists after delete")
	}
	if _, err := ctrl.DeleteSnapshot(ctx, &csi.DeleteSnapshotRequest{SnapshotId: snap.Snapshot.SnapshotId}); err != nil {
		t.Fatalf("idempotent delete snapshot: %v", err)
	}
}

// StorageClass pg_count (Phase 3.1): a minimum PG count, raised to the default for large
// volumes; invalid values are rejected.
func TestControllerPGCountParam(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 4)
	simulateAgents(t, ctx, c)

	for _, tc := range []struct {
		name  string
		size  uint64
		param string
		want  uint32
	}{
		{"pvc-pg-small", 100 << 20, "4", 4},
		{"pvc-pg-large", 300 << 30, "2", 5}, // default for 300 GiB is 5
		{"pvc-pg-none", 100 << 20, "", 1},
	} {
		params := map[string]string{"replicas": "2"}
		if tc.param != "" {
			params["pg_count"] = tc.param
		}
		if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: tc.name,
			CapacityRange: &csi.CapacityRange{RequiredBytes: int64(tc.size)}, Parameters: params}); err != nil {
			t.Fatalf("%s: %v", tc.name, err)
		}
		st, err := c.GetVolume(ctx, tc.name)
		if err != nil || st.PGCount != tc.want || len(st.PGs) != int(tc.want) {
			t.Fatalf("%s: pg_count %d, %v (want %d)", tc.name, st.PGCount, err, tc.want)
		}
	}
	for _, bad := range []string{"0", "257", "x"} {
		_, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-pg-bad",
			CapacityRange: &csi.CapacityRange{RequiredBytes: 100 << 20},
			Parameters:    map[string]string{"replicas": "2", "pg_count": bad}})
		if status.Code(err) != codes.InvalidArgument {
			t.Fatalf("pg_count %q: %v, want InvalidArgument", bad, err)
		}
	}
}
