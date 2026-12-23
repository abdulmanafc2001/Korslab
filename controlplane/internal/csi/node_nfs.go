package csi

// Phase 3.5: NodeStageVolume of a shared volume mounts its NFS export (NFSv4.1, hard
// mount: I/O waits through a gateway failover instead of failing) at the staging path;
// NodePublishVolume bind-mounts it like any file system and NodeUnstageVolume unmounts it.

import (
	"context"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/schema"
)

// nfsMountOptions are the client options of a shared volume; the capability's mount
// flags come after them (and so win where the kernel takes the last value).
func nfsMountOptions(port string, flags []string) []string {
	opts := []string{"vers=4.1", "proto=tcp", "port=" + port, "hard", "timeo=600", "retrans=2", "noresvport"}
	return append(opts, flags...)
}

func (n *Node) nfsStage(ctx context.Context, req *csi.NodeStageVolumeRequest) (*csi.NodeStageVolumeResponse, error) {
	pc := req.GetPublishContext()
	vc := req.GetVolumeCapability()
	if vc == nil {
		return nil, status.Error(codes.InvalidArgument, "volume_capability is required")
	}
	if err := validateAccess(vc, true); err != nil {
		return nil, err
	}
	port := pc[pcNFSPort]
	if port == "" {
		port = "2049"
	}
	if p, err := strconv.Atoi(port); err != nil || p <= 0 || p > 65535 {
		return nil, status.Errorf(codes.InvalidArgument, "publish_context nfs_port %q", port)
	}
	path := pc[pcNFSPath]
	if path == "" {
		path = schema.NFSPseudoPath
	}
	host := pc[pcNFSServer]
	if strings.Contains(host, ":") && !strings.HasPrefix(host, "[") {
		host = "[" + host + "]" // IPv6
	}
	source := host + ":" + path
	staging := filepath.Clean(req.GetStagingTargetPath())
	flags := nfsMountOptions(port, vc.GetMount().GetMountFlags())
	if old, err := n.readState(req.GetVolumeId()); err != nil {
		return nil, status.Errorf(codes.Internal, "read node state: %v", err)
	} else if old != nil {
		if old.StagingPath != staging || old.Mode != "nfs" {
			return nil, status.Error(codes.FailedPrecondition, "volume is already staged with different parameters")
		}
		if err := n.ensureMount(ctx, old.NFSSource, staging, "nfs4", flags); err != nil {
			return nil, err
		}
		return &csi.NodeStageVolumeResponse{}, nil
	}
	if err := os.MkdirAll(staging, 0o750); err != nil {
		return nil, status.Errorf(codes.Internal, "create staging path: %v", err)
	}
	// The state goes first: an unstage after a crash between mount and write then
	// still knows it is an NFS mount (and never runs nvme disconnect).
	st := &nodeState{VolumeID: req.GetVolumeId(), StagingPath: staging, Mode: "nfs", NFSSource: source}
	if err := n.writeState(st); err != nil {
		return nil, status.Errorf(codes.Internal, "write node state: %v", err)
	}
	if err := n.ensureMount(ctx, source, staging, "nfs4", flags); err != nil {
		return nil, err
	}
	n.log().Info("CSI shared volume staged", "volume_id", req.GetVolumeId(), "source", source, "port", port, "staging", staging)
	return &csi.NodeStageVolumeResponse{}, nil
}
