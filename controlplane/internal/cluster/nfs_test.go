package cluster

import (
	"context"
	"errors"
	"fmt"
	"sync"
	"testing"

	"korslab/controlplane/internal/schema"
)

// TestNFSVolumeLifecycle: a shared volume reserves a unique gateway port (also under
// concurrent creates), cannot be expanded or attached as a block device, accepts gateway
// records and the formatted mark only from its current Nexus node and generation, and
// frees its port and gateway record when deleted.
func TestNFSVolumeLifecycle(t *testing.T) {
	c, _ := startFailureNodes(t, 3)
	ctx := context.Background()

	s := readyVolume(t, c, CreateVolumeOpts{Name: "share1", SizeBytes: 1 << 30, Replicas: 2, NFS: &NFSOpts{}})
	if s.NFS == nil || s.NFS.FSType != schema.FSExt4 || s.NFS.Port != schema.NFSPortMin || s.NFS.Formatted {
		t.Fatalf("share1 NFS = %+v", s.NFS)
	}
	if get, _ := c.etcd.Get(ctx, schema.NFSPortKey(s.NFS.Port)); len(get.Kvs) != 1 || string(get.Kvs[0].Value) != s.UUID {
		t.Fatalf("port key not reserved for %s", s.UUID)
	}
	x, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "share2", SizeBytes: 1 << 30, Replicas: 2, NFS: &NFSOpts{FSType: "xfs"}})
	if err != nil || x.NFS.FSType != schema.FSXFS || x.NFS.Port != schema.NFSPortMin+1 {
		t.Fatalf("share2: %+v %v", x.NFS, err)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "bad", SizeBytes: 64 << 20, Replicas: 1, NFS: &NFSOpts{FSType: "xfs"}}); err == nil {
		t.Fatal("a 64 MiB xfs volume was accepted")
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "bad", SizeBytes: 1 << 30, Replicas: 1, NFS: &NFSOpts{FSType: "zfs"}}); err == nil {
		t.Fatal("zfs accepted")
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "share1", SizeBytes: 1 << 30, Replicas: 1, NFS: &NFSOpts{}}); !errors.Is(err, ErrExists) {
		t.Fatalf("duplicate name: %v", err)
	}

	// Concurrent creates never share a port.
	var mu sync.Mutex
	ports := map[int]string{}
	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: fmt.Sprintf("race-%d", i), SizeBytes: 1 << 30,
				Replicas: 1, NFS: &NFSOpts{}})
			if err != nil {
				t.Errorf("race-%d: %v", i, err)
				return
			}
			mu.Lock()
			defer mu.Unlock()
			if other, dup := ports[v.NFS.Port]; dup {
				t.Errorf("port %d given to %s and %s", v.NFS.Port, other, v.Name)
			}
			ports[v.NFS.Port] = v.Name
		}(i)
	}
	wg.Wait()

	if _, err := c.ExpandVolume(ctx, "share1", 2<<30); !errors.Is(err, ErrNFSExpand) {
		t.Fatalf("expand: %v", err)
	}
	if _, err := c.AttachVolume(ctx, "share1", "k8s-1", "nqn.x:host-k8s-1"); !errors.Is(err, ErrNFSAttach) {
		t.Fatalf("attach: %v", err)
	}

	// Gateway records and the formatted mark: only the current Nexus at its generation.
	other := ""
	for _, m := range s.Members {
		if m.Node != s.NexusNode {
			other = m.Node
		}
	}
	g := schema.NFSGateway{Node: s.NexusNode, Generation: s.Generation, State: schema.NFSServing, Addr: "10.0.0.1:20490"}
	if err := c.PutNFSGateway(ctx, s.UUID, g); err != nil {
		t.Fatal(err)
	}
	if got, ok, err := c.GetNFSGateway(ctx, s.UUID); err != nil || !ok || got.State != schema.NFSServing || got.Since.IsZero() {
		t.Fatalf("gateway record %+v %v %v", got, ok, err)
	}
	bad := g
	bad.Node = other
	if err := c.PutNFSGateway(ctx, s.UUID, bad); !errors.Is(err, ErrStale) {
		t.Fatalf("non-Nexus node wrote the gateway record: %v", err)
	}
	bad = g
	bad.Generation--
	if err := c.PutNFSGateway(ctx, s.UUID, bad); !errors.Is(err, ErrStale) {
		t.Fatalf("old generation wrote the gateway record: %v", err)
	}
	if err := c.MarkNFSFormatted(ctx, s.UUID, other, s.Generation); err == nil {
		t.Fatal("a non-Nexus node marked the volume formatted")
	}
	if err := c.MarkNFSFormatted(ctx, s.UUID, s.NexusNode, s.Generation); err != nil {
		t.Fatal(err)
	}
	if err := c.MarkNFSFormatted(ctx, s.UUID, s.NexusNode, s.Generation); err != nil {
		t.Fatalf("second mark: %v", err)
	}
	// Failover: the old gateway can no longer publish.
	mv, err := c.MoveNexus(ctx, s.UUID, other)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.PutNFSGateway(ctx, s.UUID, g); !errors.Is(err, ErrStale) {
		t.Fatalf("old gateway published after failover: %v", err)
	}
	if err := c.PutNFSGateway(ctx, s.UUID, schema.NFSGateway{Node: other, Generation: mv.Generation,
		State: schema.NFSStarting, Addr: "10.0.0.2:20490"}); err != nil {
		t.Fatal(err)
	}
	gws, err := c.ListNFSGateways(ctx)
	if err != nil || gws[s.UUID].Node != other {
		t.Fatalf("list gateways: %+v %v", gws, err)
	}
	st, _ := c.GetVolume(ctx, s.UUID)
	if !st.NFS.Formatted {
		t.Fatal("formatted mark lost")
	}

	// Delete: records and the port go; the port is reused.
	if _, err := c.DeleteVolume(ctx, s.UUID); err != nil {
		t.Fatal(err)
	}
	for _, m := range st.Members {
		if err := c.RemoveShard(ctx, s.UUID, m.Node); err != nil {
			t.Fatal(err)
		}
	}
	waitFor(t, "share1 records removed", func() bool {
		_, err := c.GetVolume(ctx, s.UUID)
		return errors.Is(err, ErrNotFound)
	})
	if _, ok, _ := c.GetNFSGateway(ctx, s.UUID); ok {
		t.Fatal("gateway record left after delete")
	}
	if get, _ := c.etcd.Get(ctx, schema.NFSPortKey(schema.NFSPortMin)); len(get.Kvs) != 0 {
		t.Fatal("port left reserved after delete")
	}
	n, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "share3", SizeBytes: 1 << 30, Replicas: 1, NFS: &NFSOpts{}})
	if err != nil || n.NFS.Port != schema.NFSPortMin {
		t.Fatalf("share3 should reuse port %d: %+v %v", schema.NFSPortMin, n.NFS, err)
	}
}
