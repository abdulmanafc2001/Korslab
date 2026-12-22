package csi

import (
	"context"
	"testing"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/schema"
)

func TestControllerQoS(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 2)
	simulateAgents(t, ctx, c)

	bad := []map[string]string{
		{"max_iops": "-1"},
		{"max_iops": "abc"},
		{"max_burst_iops": "10"},
		{"max_bw_mbps": "18446744073709551615"},
	}
	for i, params := range bad {
		if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "bad-qos",
			CapacityRange: &csi.CapacityRange{RequiredBytes: 1 << 20}, Parameters: params}); status.Code(err) != codes.InvalidArgument {
			t.Fatalf("bad QoS %d (%v): %v (want InvalidArgument)", i, params, err)
		}
	}

	params := map[string]string{"replicas": "1", "max_iops": "1000", "max_bw_mbps": "5", "max_burst_iops": "2000"}
	req := &csi.CreateVolumeRequest{Name: "pvc-qos", CapacityRange: &csi.CapacityRange{RequiredBytes: 8 << 20},
		Parameters: params}
	resp, err := ctrl.CreateVolume(ctx, req)
	if err != nil {
		t.Fatal(err)
	}
	st, err := c.GetVolume(ctx, resp.Volume.VolumeId)
	if err != nil {
		t.Fatal(err)
	}
	want := schema.QoS{MaxIOPS: 1000, MaxBytesPerSec: 5_000_000, BurstIOPS: 2000}
	if st.QoS() != want {
		t.Fatalf("created QoS = %+v, want %+v", st.QoS(), want)
	}
	if _, err := ctrl.CreateVolume(ctx, req); err != nil {
		t.Fatalf("idempotent create with same QoS: %v", err)
	}
	changed := map[string]string{"replicas": "1", "max_iops": "1000"}
	if _, err := ctrl.CreateVolume(ctx, &csi.CreateVolumeRequest{Name: "pvc-qos",
		CapacityRange: &csi.CapacityRange{RequiredBytes: 8 << 20}, Parameters: changed}); status.Code(err) != codes.AlreadyExists {
		t.Fatalf("same name with different QoS: %v (want AlreadyExists)", err)
	}
}
