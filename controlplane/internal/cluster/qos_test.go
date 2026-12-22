package cluster

import (
	"context"
	"errors"
	"testing"
	"time"

	"korslab/controlplane/internal/schema"
)

func TestVolumeQoSAndLease(t *testing.T) {
	c := upCluster(t, 2)
	ctx := context.Background()
	q := schema.QoS{MaxIOPS: 1000, MaxBytesPerSec: 20 << 20, BurstIOPS: 2000}
	v, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "qosvol", SizeBytes: 1 << 30, Replicas: 1, QoS: q})
	if err != nil {
		t.Fatal(err)
	}
	if got := v.QoS(); got != q {
		t.Fatalf("created QoS = %+v, want %+v", got, q)
	}
	if _, err := c.CreateVolume(ctx, CreateVolumeOpts{Name: "badqos", SizeBytes: 1 << 30, Replicas: 1,
		QoS: schema.QoS{BurstIOPS: 10}}); err == nil {
		t.Fatal("burst without max_iops accepted")
	}

	q2 := schema.QoS{MaxIOPS: 500}
	sv, err := c.SetVolumeQoS(ctx, "qosvol", q2)
	if err != nil {
		t.Fatal(err)
	}
	if sv.QoS() != q2 {
		t.Fatalf("updated QoS = %+v, want %+v", sv.QoS(), q2)
	}
	s, err := c.GetVolume(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	rev := s.Rev
	if _, err := c.SetVolumeQoS(ctx, v.UUID, q2); err != nil {
		t.Fatal(err)
	}
	if s, _ = c.GetVolume(ctx, v.UUID); s.Rev != rev {
		t.Fatal("unchanged QoS rewrote the volume record")
	}

	// Leases need a claimed Nexus generation.
	if _, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, 0, q2, time.Second, 500*time.Millisecond); err == nil {
		t.Fatal("lease with generation 0 accepted")
	}
	cv, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation, schema.QoS{}, time.Second, 0); err == nil {
		t.Fatal("lease with zero QoS accepted")
	}
	other := "node-0"
	if v.NexusNode == other {
		other = "node-1"
	}
	if _, err := c.EnsureQoSLease(ctx, v.UUID, other, cv.Generation, q2, time.Second, 0); err == nil {
		t.Fatal("lease for the wrong node accepted")
	}
	if _, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation, q, time.Second, 0); err == nil {
		t.Fatal("lease with QoS different from the volume accepted")
	}
	l, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation, q2, time.Second, 20*time.Millisecond)
	if err != nil {
		t.Fatal(err)
	}
	if l.VolumeUUID != v.UUID || l.Node != v.NexusNode || l.Generation != cv.Generation || l.QoS != q2 ||
		l.Epoch != 1 || l.LeaseID == 0 || l.Granted.IsZero() || l.Renewed.IsZero() || l.Expires.IsZero() {
		t.Fatalf("lease = %+v", l)
	}
	same, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation, q2, time.Second, 20*time.Millisecond)
	if err != nil {
		t.Fatal(err)
	}
	if same.LeaseID != l.LeaseID || same.Epoch != l.Epoch {
		t.Fatalf("immediate renew replaced the lease: %+v -> %+v", l, same)
	}
	time.Sleep(30 * time.Millisecond)
	renewed, err := c.EnsureQoSLease(ctx, "qosvol", v.NexusNode, cv.Generation, q2, time.Second, 20*time.Millisecond)
	if err != nil {
		t.Fatal(err)
	}
	if renewed.LeaseID != l.LeaseID || renewed.Epoch != l.Epoch || !renewed.Renewed.After(l.Renewed) {
		t.Fatalf("renew after window: %+v (was %+v)", renewed, l)
	}
	gl, ok, err := c.GetQoSLease(ctx, "qosvol")
	if err != nil || !ok || gl.LeaseID != l.LeaseID || gl.QoS != q2 {
		t.Fatalf("get lease = %+v ok=%v err=%v", gl, ok, err)
	}

	// A newer generation replaces the old holder's lease.
	next, err := c.ClaimNexus(ctx, v.UUID, v.NexusNode)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation, q2, time.Second, 0); !errors.Is(err, ErrStale) {
		t.Fatalf("lease at stale generation: %v (want ErrStale)", err)
	}
	l2, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, next.Generation, q2, time.Second, 0)
	if err != nil {
		t.Fatal(err)
	}
	if l2.LeaseID == l.LeaseID || l2.Epoch != l.Epoch+1 || l2.Generation != next.Generation {
		t.Fatalf("new generation lease = %+v (old %+v)", l2, l)
	}

	// Release only removes the holder's own generation.
	if err := c.ReleaseQoSLease(ctx, v.UUID, v.NexusNode, cv.Generation); err != nil {
		t.Fatal(err)
	}
	if _, ok, _ := c.GetQoSLease(ctx, v.UUID); !ok {
		t.Fatal("stale-generation release removed the lease")
	}
	if err := c.ReleaseQoSLease(ctx, v.UUID, v.NexusNode, next.Generation); err != nil {
		t.Fatal(err)
	}
	if _, ok, err := c.GetQoSLease(ctx, v.UUID); err != nil || ok {
		t.Fatalf("lease after release: ok=%v err=%v", ok, err)
	}

	// TTL expiry removes the lease.
	exp, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, next.Generation, q2, time.Second, 0)
	if err != nil {
		t.Fatal(err)
	}
	waitFor(t, "QoS lease expiry", func() bool {
		_, ok, err := c.GetQoSLease(ctx, v.UUID)
		return err == nil && !ok
	})
	if exp.LeaseID == 0 {
		t.Fatal("expiry lease has no etcd lease id")
	}

	// Deleting the volume removes its lease.
	if _, err := c.EnsureQoSLease(ctx, v.UUID, v.NexusNode, next.Generation, q2, time.Minute, 0); err != nil {
		t.Fatal(err)
	}
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	if _, ok, err := c.GetQoSLease(ctx, v.UUID); err != nil || ok {
		t.Fatalf("lease after volume delete: ok=%v err=%v", ok, err)
	}
	if _, err := c.SetVolumeQoS(ctx, v.UUID, q2); !errors.Is(err, ErrNotFound) {
		t.Fatalf("set QoS on deleted volume: %v (want ErrNotFound)", err)
	}
}
