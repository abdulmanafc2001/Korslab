// csi_call drives the CSI controller socket from shell tests:
//
//	CSI_ENDPOINT=unix:///tmp/csi.sock go run scripts/csi_call.go create --name vol1 --size-mib 256
//
// It is a test helper, not part of the driver build (run it from controlplane/).
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"strconv"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
)

func main() {
	if len(os.Args) < 2 {
		fail("usage: csi_call <create|delete|publish|unpublish|expand|snapshot-create|snapshot-delete> [flags]")
	}
	endpoint := os.Getenv("CSI_ENDPOINT")
	if endpoint == "" {
		endpoint = "unix:///run/korslab-csi/csi.sock"
	}
	conn, err := grpc.NewClient(endpoint, grpc.WithTransportCredentials(insecure.NewCredentials()))
	if err != nil {
		fail("dial %s: %v", endpoint, err)
	}
	defer conn.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
	defer cancel()
	c := csi.NewControllerClient(conn)
	cmd, args := os.Args[1], os.Args[2:]
	switch cmd {
	case "create":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		name := fs.String("name", "", "volume name")
		mib := fs.Int64("size-mib", 0, "size in MiB")
		replicas := fs.Int("replicas", 3, "replica count")
		snap := fs.String("snapshot", "", "source snapshot id")
		encrypted := fs.String("encrypted", "", "encrypted parameter (true/false; empty: absent)")
		_ = fs.Parse(args)
		params := map[string]string{"replicas": strconv.Itoa(*replicas)}
		if *encrypted != "" {
			params["encrypted"] = *encrypted
		}
		req := &csi.CreateVolumeRequest{Name: *name,
			CapacityRange: &csi.CapacityRange{RequiredBytes: *mib << 20},
			Parameters:    params}
		if *snap != "" {
			req.VolumeContentSource = &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
				Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: *snap}}}
		}
		resp, err := c.CreateVolume(ctx, req)
		ok(resp.GetVolume().GetVolumeId(), err)
	case "delete":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		id := fs.String("volume", "", "volume id")
		_ = fs.Parse(args)
		_, err := c.DeleteVolume(ctx, &csi.DeleteVolumeRequest{VolumeId: *id})
		ok("deleted", err)
	case "publish":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		id := fs.String("volume", "", "volume id")
		node := fs.String("node", "", "Kubernetes node id")
		_ = fs.Parse(args)
		resp, err := c.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{
			VolumeId: *id, NodeId: *node, VolumeCapability: rwo()})
		if err != nil {
			fail("publish: %v", err)
		}
		for _, k := range []string{"traddr", "trsvcid", "subnqn", "hostnqn"} {
			fmt.Printf("%s=%s\n", k, resp.GetPublishContext()[k])
		}
	case "unpublish":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		id := fs.String("volume", "", "volume id")
		node := fs.String("node", "", "Kubernetes node id")
		_ = fs.Parse(args)
		_, err := c.ControllerUnpublishVolume(ctx, &csi.ControllerUnpublishVolumeRequest{VolumeId: *id, NodeId: *node})
		ok("unpublished", err)
	case "expand":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		id := fs.String("volume", "", "volume id")
		mib := fs.Int64("size-mib", 0, "new size in MiB")
		_ = fs.Parse(args)
		resp, err := c.ControllerExpandVolume(ctx, &csi.ControllerExpandVolumeRequest{
			VolumeId: *id, CapacityRange: &csi.CapacityRange{RequiredBytes: *mib << 20}, VolumeCapability: rwo()})
		if err != nil {
			fail("expand: %v", err)
		}
		fmt.Printf("capacity_bytes=%d\n", resp.GetCapacityBytes())
	case "snapshot-create":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		name := fs.String("name", "", "snapshot name")
		source := fs.String("source", "", "source volume id")
		_ = fs.Parse(args)
		resp, err := c.CreateSnapshot(ctx, &csi.CreateSnapshotRequest{Name: *name, SourceVolumeId: *source})
		ok(resp.GetSnapshot().GetSnapshotId(), err)
	case "snapshot-delete":
		fs := flag.NewFlagSet(cmd, flag.ExitOnError)
		id := fs.String("id", "", "snapshot id")
		_ = fs.Parse(args)
		_, err := c.DeleteSnapshot(ctx, &csi.DeleteSnapshotRequest{SnapshotId: *id})
		ok("deleted", err)
	default:
		fail("unknown command %q", cmd)
	}
}

func rwo() *csi.VolumeCapability {
	return &csi.VolumeCapability{
		AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER},
		AccessType: &csi.VolumeCapability_Mount{Mount: &csi.VolumeCapability_MountVolume{}},
	}
}

func ok(v string, err error) {
	if err != nil {
		fail("%v", err)
	}
	fmt.Println(v)
}

func fail(format string, args ...any) {
	fmt.Fprintf(os.Stderr, "csi_call: "+format+"\n", args...)
	os.Exit(1)
}
