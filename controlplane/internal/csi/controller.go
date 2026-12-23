package csi

import (
	"context"
	"errors"
	"log/slog"
	"net"
	"strconv"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
	"google.golang.org/protobuf/types/known/timestamppb"

	"korslab/controlplane/internal/agent"
	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/kube"
	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

// Controller implements the CSI Controller service on top of the etcd volume records.
type Controller struct {
	csi.UnimplementedControllerServer
	C            *cluster.Client
	NQN          string // exported subsystem NQN prefix (default agent.DefaultNQN)
	Log          *slog.Logger
	Timeout      time.Duration // how long create/expand/snapshot waits for agents (default 2 min)
	Poll         time.Duration // polling interval (default 200 ms)
	MaxSizeBytes uint64        // optional cap; 0 = no cap beyond data plane
	// Kube manages the Service of each shared (NFS) volume (Phase 3.5); nil: no
	// Kubernetes, nodes mount the gateway address from etcd.
	Kube *kube.Client
}

func (c *Controller) nqn() string {
	if c.NQN == "" {
		return agent.DefaultNQN
	}
	return c.NQN
}

func (c *Controller) timeout() time.Duration {
	if c.Timeout > 0 {
		return c.Timeout
	}
	return 2 * time.Minute
}

func (c *Controller) poll() time.Duration {
	if c.Poll > 0 {
		return c.Poll
	}
	return 200 * time.Millisecond
}

func (c *Controller) log() *slog.Logger {
	if c.Log != nil {
		return c.Log
	}
	return slog.Default()
}

func (c *Controller) withWaitContext(ctx context.Context) (context.Context, context.CancelFunc) {
	if _, ok := ctx.Deadline(); ok {
		return context.WithCancel(ctx)
	}
	return context.WithTimeout(ctx, c.timeout())
}

func roundSize(required, limit int64) (uint64, error) {
	if required <= 0 {
		return 0, status.Error(codes.InvalidArgument, "capacity_range.required_bytes must be positive")
	}
	const mib = uint64(1 << 20)
	size := uint64(required)
	if size > ^uint64(0)-(mib-1) {
		return 0, status.Error(codes.OutOfRange, "capacity too large")
	}
	size = (size + mib - 1) &^ (mib - 1)
	if limit > 0 && uint64(limit) < size {
		return 0, status.Errorf(codes.OutOfRange, "required capacity %d rounded to %d exceeds limit %d", required, size, limit)
	}
	return size, nil
}

func (c *Controller) replicas(params map[string]string) (int, error) {
	s := params["replicas"]
	if s == "" {
		return 3, nil
	}
	n, err := strconv.Atoi(s)
	if err != nil || n < 1 || n > cluster.MaxMembers {
		return 0, status.Errorf(codes.InvalidArgument, "replicas %q must be an integer 1-%d", s, cluster.MaxMembers)
	}
	return n, nil
}

// pgCountParam is the StorageClass "pg_count" (Phase 3.1): the minimum number of PGs
// to stripe a volume over; 0 (absent) keeps the default of one per 64 GiB.
func pgCountParam(params map[string]string) (uint32, error) {
	s := params["pg_count"]
	if s == "" {
		return 0, nil
	}
	n, err := strconv.ParseUint(s, 10, 32)
	if err != nil || n < 1 || n > cluster.MaxPGs {
		return 0, status.Errorf(codes.InvalidArgument, "pg_count %q must be an integer 1-%d", s, cluster.MaxPGs)
	}
	return uint32(n), nil
}

func parseQoSParam(params map[string]string, key string) (uint64, error) {
	s, ok := params[key]
	if !ok || s == "" {
		return 0, nil
	}
	v, err := strconv.ParseUint(s, 10, 64)
	if err != nil {
		return 0, status.Errorf(codes.InvalidArgument, "%s %q must be a non-negative integer", key, s)
	}
	return v, nil
}

func qosParams(params map[string]string) (schema.QoS, error) {
	var q schema.QoS
	var err error
	if q.MaxIOPS, err = parseQoSParam(params, "max_iops"); err != nil {
		return q, err
	}
	if q.BurstIOPS, err = parseQoSParam(params, "max_burst_iops"); err != nil {
		return q, err
	}
	mbps, err := parseQoSParam(params, "max_bw_mbps")
	if err != nil {
		return q, err
	}
	if mbps > ^uint64(0)/1000000 {
		return q, status.Errorf(codes.InvalidArgument, "max_bw_mbps %d is too large", mbps)
	}
	q.MaxBytesPerSec = mbps * 1000000
	if err := q.Validate(); err != nil {
		return q, status.Errorf(codes.InvalidArgument, "%v", err)
	}
	return q, nil
}

func encryptionParam(params map[string]string) (set, encrypted bool, err error) {
	v, ok := params["encrypted"]
	if !ok || v == "" {
		return false, false, nil
	}
	b, err := strconv.ParseBool(v)
	if err != nil {
		return false, false, status.Errorf(codes.InvalidArgument, "encrypted %q must be true or false", v)
	}
	return true, b, nil
}

func snapshotFsfreeze(params map[string]string) (bool, error) {
	v, ok := params["fsfreeze"]
	if !ok || v == "" {
		return false, nil
	}
	b, err := strconv.ParseBool(v)
	if err != nil {
		return false, status.Errorf(codes.InvalidArgument, "fsfreeze %q must be true or false", v)
	}
	return b, nil
}

func csiVolume(v schema.Volume, source *csi.VolumeContentSource) *csi.Volume {
	out := &csi.Volume{VolumeId: v.UUID, CapacityBytes: int64(v.SizeBytes),
		VolumeContext: map[string]string{"name": v.Name}}
	if v.NFS != nil {
		out.VolumeContext["nfs"] = "true"
	}
	if source != nil {
		out.ContentSource = source
	} else if v.SourceSnapshot != "" {
		out.ContentSource = &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
			Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: v.SourceSnapshot},
		}}
	}
	return out
}

func (c *Controller) CreateVolume(ctx context.Context, req *csi.CreateVolumeRequest) (*csi.CreateVolumeResponse, error) {
	if req.GetName() == "" {
		return nil, status.Error(codes.InvalidArgument, "name is required")
	}
	if err := schema.ValidID(req.GetName()); err != nil {
		return nil, status.Errorf(codes.InvalidArgument, "name: %v", err)
	}
	size, err := roundSize(req.GetCapacityRange().GetRequiredBytes(), req.GetCapacityRange().GetLimitBytes())
	if err != nil {
		return nil, err
	}
	replicas, err := c.replicas(req.GetParameters())
	if err != nil {
		return nil, err
	}
	qos, err := qosParams(req.GetParameters())
	if err != nil {
		return nil, err
	}
	encSet, encReq, err := encryptionParam(req.GetParameters())
	if err != nil {
		return nil, err
	}
	pgCount, err := pgCountParam(req.GetParameters())
	if err != nil {
		return nil, err
	}
	shared, sharedFS, err := sharedRequest(req.GetVolumeCapabilities(), req.GetParameters())
	if err != nil {
		return nil, err
	}

	srcSnapUUID := ""
	wantEncrypted := encSet && encReq
	if cs := req.GetVolumeContentSource(); cs != nil {
		switch t := cs.Type.(type) {
		case *csi.VolumeContentSource_Snapshot:
			if t.Snapshot == nil || t.Snapshot.GetSnapshotId() == "" {
				return nil, status.Error(codes.InvalidArgument, "volume_content_source snapshot id is required")
			}
			st, err := c.C.GetSnapshot(ctx, t.Snapshot.SnapshotId)
			if err != nil {
				return nil, mapErr(err, "source snapshot")
			}
			if st.State == schema.SnapshotFailed || st.State == schema.SnapshotDeleting {
				return nil, status.Errorf(codes.FailedPrecondition, "snapshot %s is %s", st.Name, st.State)
			}
			if st.State != schema.SnapshotReady {
				st, err = c.waitSnapshot(ctx, st.UUID)
				if err != nil {
					return nil, err
				}
			}
			if size < st.SizeBytes {
				return nil, status.Errorf(codes.InvalidArgument, "volume size %d is smaller than snapshot %s (%d)", size, st.Name, st.SizeBytes)
			}
			if encSet && encReq != st.Encrypted {
				return nil, status.Errorf(codes.InvalidArgument,
					"encrypted=%t conflicts with snapshot %s (encrypted=%t)", encReq, st.Name, st.Encrypted)
			}
			wantEncrypted = st.Encrypted
			srcSnapUUID = st.UUID
		case *csi.VolumeContentSource_Volume:
			return nil, status.Error(codes.InvalidArgument, "volume cloning is not supported")
		default:
			return nil, status.Error(codes.InvalidArgument, "unsupported volume content source")
		}
	}
	if existing, err := c.C.GetVolume(ctx, req.GetName()); err == nil {
		return c.existingCreateVolume(ctx, existing, size, srcSnapUUID, qos, wantEncrypted, shared, req.GetVolumeContentSource())
	} else if !errors.Is(err, cluster.ErrNotFound) {
		return nil, mapErr(err, "get volume")
	}

	if srcSnapUUID != "" {
		pgCount = 0 // a restore keeps the snapshot's PG layout
	} else if pgCount != 0 {
		// A StorageClass serves every size: its pg_count is a minimum, never below the default.
		pgCount = max(pgCount, placement.PGCount(size))
	}
	if shared && sharedFS == schema.FSXFS && size < cluster.MinXFSBytes {
		return nil, status.Error(codes.OutOfRange, "an xfs shared volume needs at least 300 MiB")
	}
	opts := cluster.CreateVolumeOpts{
		Name: req.GetName(), SizeBytes: size, Replicas: replicas, SourceSnapshot: srcSnapUUID, QoS: qos,
		Encrypted: wantEncrypted, PGCount: pgCount,
	}
	if shared {
		opts.NFS = &cluster.NFSOpts{FSType: sharedFS}
	}
	v, err := c.C.CreateVolume(ctx, opts)
	if err != nil {
		if errors.Is(err, cluster.ErrExists) {
			existing, gerr := c.C.GetVolume(ctx, req.GetName())
			if gerr != nil {
				return nil, mapErr(gerr, "get volume")
			}
			return c.existingCreateVolume(ctx, existing, size, srcSnapUUID, qos, wantEncrypted, shared, req.GetVolumeContentSource())
		}
		if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
			return nil, status.FromContextError(err).Err()
		}
		return nil, status.Errorf(codes.Internal, "create volume: %v", err)
	}
	v, err = c.waitVolumeReady(ctx, v.UUID)
	if err != nil {
		return nil, err
	}
	if _, err := c.ensureService(ctx, v); err != nil {
		return nil, err
	}
	c.log().Info("CSI volume created", "volume", v.Name, "uuid", v.UUID, "size_bytes", v.SizeBytes,
		"replicas", v.Replicas, "snapshot", srcSnapUUID, "encrypted", v.Encrypted)
	return &csi.CreateVolumeResponse{Volume: csiVolume(v, req.GetVolumeContentSource())}, nil
}

func (c *Controller) existingCreateVolume(ctx context.Context, st cluster.VolumeState, size uint64, srcSnapUUID string,
	qos schema.QoS, encrypted, shared bool, source *csi.VolumeContentSource) (*csi.CreateVolumeResponse, error) {
	if (st.NFS != nil) != shared {
		return nil, status.Errorf(codes.AlreadyExists, "volume %s already exists with a different access type (shared: %t)", st.Name, st.NFS != nil)
	}
	if st.SizeBytes != size {
		return nil, status.Errorf(codes.AlreadyExists, "volume %s already exists with size %d (requested %d)", st.Name, st.SizeBytes, size)
	}
	if st.SourceSnapshot != srcSnapUUID {
		return nil, status.Errorf(codes.AlreadyExists, "volume %s already exists with a different source snapshot", st.Name)
	}
	if st.QoS() != qos {
		return nil, status.Errorf(codes.AlreadyExists, "volume %s already exists with different QoS settings", st.Name)
	}
	if st.Encrypted != encrypted {
		return nil, status.Errorf(codes.AlreadyExists, "volume %s already exists with different encryption settings", st.Name)
	}
	if st.State == schema.VolDeleting {
		return nil, status.Errorf(codes.FailedPrecondition, "volume %s is being deleted", st.Name)
	}
	v, err := c.waitVolumeReady(ctx, st.UUID)
	if err != nil {
		return nil, err
	}
	if _, err := c.ensureService(ctx, v); err != nil {
		return nil, err
	}
	if source == nil && v.SourceSnapshot != "" {
		source = &csi.VolumeContentSource{Type: &csi.VolumeContentSource_Snapshot{
			Snapshot: &csi.VolumeContentSource_SnapshotSource{SnapshotId: v.SourceSnapshot},
		}}
	}
	return &csi.CreateVolumeResponse{Volume: csiVolume(v, source)}, nil
}

func (c *Controller) DeleteVolume(ctx context.Context, req *csi.DeleteVolumeRequest) (*csi.DeleteVolumeResponse, error) {
	if req.GetVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id is required")
	}
	if _, err := c.C.GetVolume(ctx, req.GetVolumeId()); err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return &csi.DeleteVolumeResponse{}, nil
		}
		return nil, mapErr(err, "get volume")
	}
	v, err := c.C.DeleteVolume(ctx, req.GetVolumeId())
	if err == nil && v.NFS != nil && c.Kube != nil {
		if kerr := c.Kube.Delete(ctx, v.UUID); kerr != nil {
			// The endpoint sync removes it later; the volume is going away either way.
			c.log().Warn("delete the Service of a shared volume", "volume", v.Name, "err", kerr)
		}
	}
	if err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return &csi.DeleteVolumeResponse{}, nil
		}
		if errors.Is(err, cluster.ErrAttached) {
			return nil, status.Errorf(codes.FailedPrecondition, "%v", err)
		}
		return nil, status.Errorf(codes.Internal, "delete volume: %v", err)
	}
	c.log().Info("CSI volume marked deleting", "volume_id", req.GetVolumeId())
	return &csi.DeleteVolumeResponse{}, nil
}

func (c *Controller) ControllerPublishVolume(ctx context.Context, req *csi.ControllerPublishVolumeRequest) (*csi.ControllerPublishVolumeResponse, error) {
	if req.GetVolumeId() == "" || req.GetNodeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id and node_id are required")
	}
	vc := req.GetVolumeCapability()
	if vc == nil {
		return nil, status.Error(codes.InvalidArgument, "volume_capability is required")
	}
	st, err := c.C.GetVolume(ctx, req.GetVolumeId())
	if err != nil {
		return nil, mapErr(err, "get volume")
	}
	if err := validateAccess(vc, st.NFS != nil); err != nil {
		return nil, err
	}
	if st.State == schema.VolDeleting {
		return nil, status.Error(codes.FailedPrecondition, "volume is being deleted")
	}
	if st.State != schema.VolReady || !st.Initialized {
		return nil, status.Error(codes.FailedPrecondition, "volume is not ready")
	}
	if st.NFS != nil {
		return c.nfsPublish(ctx, st, req.GetNodeId())
	}
	hostNQN := HostNQN(req.GetNodeId())
	v, err := c.C.AttachVolume(ctx, st.UUID, req.GetNodeId(), hostNQN)
	if err != nil {
		if errors.Is(err, cluster.ErrAttached) || errors.Is(err, cluster.ErrNotFound) {
			return nil, mapErr(err, "attach volume")
		}
		return nil, status.Errorf(codes.FailedPrecondition, "attach volume: %v", err)
	}
	nodes, err := c.C.ListNodes(ctx)
	if err != nil {
		return nil, mapErr(err, "list nodes")
	}
	var nexusAddr string
	var tls bool
	for _, n := range nodes {
		if n.ID == v.NexusNode {
			nexusAddr, tls = n.Addr, n.TLS
			break
		}
	}
	if nexusAddr == "" {
		return nil, status.Errorf(codes.FailedPrecondition, "nexus node %s has no NVMe/TCP address", v.NexusNode)
	}
	host, port, err := net.SplitHostPort(nexusAddr)
	if err != nil {
		return nil, status.Errorf(codes.FailedPrecondition, "nexus address %q: %v", nexusAddr, err)
	}
	pc := map[string]string{
		"traddr":  host,
		"trsvcid": port,
		"subnqn":  c.nqn() + ":vol-" + v.Name,
		"hostnqn": hostNQN,
	}
	if tls {
		// Only the fact: Kubernetes stores this context in clear, so the key never goes here.
		pc[pcTLS] = "true"
	}
	c.log().Info("CSI volume published", "volume", v.Name, "volume_id", v.UUID, "node", req.GetNodeId(), "hostnqn", hostNQN)
	return &csi.ControllerPublishVolumeResponse{PublishContext: pc}, nil
}

func validateAccessMode(vc *csi.VolumeCapability) error { return validateAccess(vc, false) }

// multiNode reports whether an access mode lets several nodes use the volume (RWX/ROX):
// only shared (NFS) volumes serve those (Phase 3.5).
func multiNode(vc *csi.VolumeCapability) bool {
	switch vc.GetAccessMode().GetMode() {
	case csi.VolumeCapability_AccessMode_MULTI_NODE_READER_ONLY,
		csi.VolumeCapability_AccessMode_MULTI_NODE_SINGLE_WRITER,
		csi.VolumeCapability_AccessMode_MULTI_NODE_MULTI_WRITER:
		return true
	}
	return false
}

// validateAccess checks a capability for a block (shared false) or shared NFS volume.
// A shared volume serves every access mode, as a file system only.
func validateAccess(vc *csi.VolumeCapability, shared bool) error {
	am := vc.GetAccessMode()
	if am == nil {
		return status.Error(codes.InvalidArgument, "volume_capability.access_mode is required")
	}
	if shared {
		if vc.GetBlock() != nil {
			return status.Error(codes.InvalidArgument, "a shared (NFS) volume is a file system: block access is not supported")
		}
		if vc.GetMount() == nil {
			return status.Error(codes.InvalidArgument, "volume_capability needs mount access")
		}
		if am.Mode == csi.VolumeCapability_AccessMode_UNKNOWN {
			return status.Error(codes.InvalidArgument, "access mode is unknown")
		}
		return nil
	}
	switch am.Mode {
	case csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER,
		csi.VolumeCapability_AccessMode_SINGLE_NODE_READER_ONLY,
		csi.VolumeCapability_AccessMode_SINGLE_NODE_SINGLE_WRITER,
		csi.VolumeCapability_AccessMode_SINGLE_NODE_MULTI_WRITER:
		return nil
	default:
		return status.Errorf(codes.InvalidArgument, "access mode %v needs a shared volume (RWX: mount access, served over NFS)", am.Mode)
	}
}

func (c *Controller) ControllerUnpublishVolume(ctx context.Context, req *csi.ControllerUnpublishVolumeRequest) (*csi.ControllerUnpublishVolumeResponse, error) {
	if req.GetVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id is required")
	}
	if _, err := c.C.DetachVolume(ctx, req.GetVolumeId(), req.GetNodeId()); err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return &csi.ControllerUnpublishVolumeResponse{}, nil
		}
		return nil, mapErr(err, "detach volume")
	}
	c.log().Info("CSI volume unpublished", "volume_id", req.GetVolumeId(), "node", req.GetNodeId())
	return &csi.ControllerUnpublishVolumeResponse{}, nil
}

func (c *Controller) ControllerExpandVolume(ctx context.Context, req *csi.ControllerExpandVolumeRequest) (*csi.ControllerExpandVolumeResponse, error) {
	if req.GetVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id is required")
	}
	size, err := roundSize(req.GetCapacityRange().GetRequiredBytes(), req.GetCapacityRange().GetLimitBytes())
	if err != nil {
		return nil, err
	}
	st, err := c.C.GetVolume(ctx, req.GetVolumeId())
	if err != nil {
		return nil, mapErr(err, "get volume")
	}
	if st.State == schema.VolDeleting {
		return nil, status.Error(codes.FailedPrecondition, "volume is being deleted")
	}
	if size < st.SizeBytes {
		return nil, status.Errorf(codes.InvalidArgument, "shrinking volume %s from %d to %d is not supported", st.Name, st.SizeBytes, size)
	}
	if st.NFS != nil && size != st.SizeBytes {
		return nil, status.Errorf(codes.FailedPrecondition, "volume %s: %v", st.Name, cluster.ErrNFSExpand)
	}
	if size == st.SizeBytes && (st.AppliedSizeBytes == 0 || st.AppliedSizeBytes >= size) {
		return &csi.ControllerExpandVolumeResponse{CapacityBytes: int64(st.SizeBytes), NodeExpansionRequired: true}, nil
	}
	if _, err := c.C.ExpandVolume(ctx, st.UUID, size); err != nil {
		if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
			return nil, status.FromContextError(err).Err()
		}
		return nil, status.Errorf(codes.Internal, "expand volume: %v", err)
	}
	v, err := c.waitExpanded(ctx, st.UUID, size)
	if err != nil {
		return nil, err
	}
	c.log().Info("CSI volume expanded", "volume", v.Name, "size_bytes", size)
	return &csi.ControllerExpandVolumeResponse{CapacityBytes: int64(v.SizeBytes), NodeExpansionRequired: true}, nil
}

func (c *Controller) CreateSnapshot(ctx context.Context, req *csi.CreateSnapshotRequest) (*csi.CreateSnapshotResponse, error) {
	if req.GetName() == "" || req.GetSourceVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "name and source_volume_id are required")
	}
	if err := schema.ValidID(req.GetName()); err != nil {
		return nil, status.Errorf(codes.InvalidArgument, "name: %v", err)
	}
	appConsistent, err := snapshotFsfreeze(req.GetParameters())
	if err != nil {
		return nil, err
	}
	src, err := c.C.GetVolume(ctx, req.GetSourceVolumeId())
	if err != nil {
		return nil, mapErr(err, "source volume")
	}
	if src.State != schema.VolReady || !src.Initialized || src.State == schema.VolDeleting {
		return nil, status.Errorf(codes.FailedPrecondition, "source volume %s is not ready", src.Name)
	}
	if appConsistent && src.AttachedNode == "" {
		return nil, status.Errorf(codes.FailedPrecondition, "volume %s is not attached; fsfreeze snapshot needs a mounted filesystem", src.Name)
	}
	if existing, err := c.C.GetSnapshot(ctx, req.GetName()); err == nil {
		if existing.SourceUUID != src.UUID {
			return nil, status.Errorf(codes.AlreadyExists, "snapshot %s already exists for another volume", existing.Name)
		}
		if existing.ApplicationConsistent != appConsistent {
			return nil, status.Errorf(codes.AlreadyExists, "snapshot %s already exists with fsfreeze=%v", existing.Name, existing.ApplicationConsistent)
		}
		return c.existingSnapshot(ctx, existing)
	} else if !errors.Is(err, cluster.ErrNotFound) {
		return nil, mapErr(err, "get snapshot")
	}
	_, err = c.C.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{Name: req.GetName(), SourceRef: src.UUID,
		ApplicationConsistent: appConsistent})
	if err != nil {
		if errors.Is(err, cluster.ErrExists) {
			existing, gerr := c.C.GetSnapshot(ctx, req.GetName())
			if gerr != nil {
				return nil, mapErr(gerr, "get snapshot")
			}
			if existing.SourceUUID != src.UUID {
				return nil, status.Errorf(codes.AlreadyExists, "snapshot %s already exists for another volume", existing.Name)
			}
			if existing.ApplicationConsistent != appConsistent {
				return nil, status.Errorf(codes.AlreadyExists, "snapshot %s already exists with fsfreeze=%v", existing.Name, existing.ApplicationConsistent)
			}
			return c.existingSnapshot(ctx, existing)
		}
		if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
			return nil, status.FromContextError(err).Err()
		}
		return nil, status.Errorf(codes.Internal, "create snapshot: %v", err)
	}
	st, err := c.waitSnapshot(ctx, req.GetName())
	if err != nil {
		return nil, err
	}
	c.log().Info("CSI snapshot created", "snapshot", st.Name, "snapshot_id", st.UUID, "volume", st.SourceUUID)
	return snapshotResponse(st), nil
}

func (c *Controller) existingSnapshot(ctx context.Context, st cluster.SnapshotState) (*csi.CreateSnapshotResponse, error) {
	if st.State == schema.SnapshotDeleting {
		return nil, status.Errorf(codes.FailedPrecondition, "snapshot %s is being deleted", st.Name)
	}
	if st.State != schema.SnapshotReady {
		var err error
		st, err = c.waitSnapshot(ctx, st.UUID)
		if err != nil {
			return nil, err
		}
	}
	return snapshotResponse(st), nil
}

func snapshotResponse(st cluster.SnapshotState) *csi.CreateSnapshotResponse {
	return &csi.CreateSnapshotResponse{Snapshot: &csi.Snapshot{
		SnapshotId: st.UUID, SourceVolumeId: st.SourceUUID, SizeBytes: int64(st.SizeBytes),
		CreationTime: timestamppb.New(st.Created), ReadyToUse: true,
	}}
}

func (c *Controller) DeleteSnapshot(ctx context.Context, req *csi.DeleteSnapshotRequest) (*csi.DeleteSnapshotResponse, error) {
	if req.GetSnapshotId() == "" {
		return nil, status.Error(codes.InvalidArgument, "snapshot_id is required")
	}
	st, err := c.C.GetSnapshot(ctx, req.GetSnapshotId())
	if err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return &csi.DeleteSnapshotResponse{}, nil
		}
		return nil, mapErr(err, "get snapshot")
	}
	if _, err := c.C.DeleteSnapshot(ctx, st.UUID); err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return &csi.DeleteSnapshotResponse{}, nil
		}
		return nil, status.Errorf(codes.Internal, "delete snapshot: %v", err)
	}
	// Wait until member agents have removed local snapshots and the record is gone.
	wctx, cancel := c.withWaitContext(ctx)
	defer cancel()
	for {
		if _, err := c.C.GetSnapshot(wctx, st.UUID); err != nil {
			if errors.Is(err, cluster.ErrNotFound) {
				c.log().Info("CSI snapshot deleted", "snapshot", st.Name, "snapshot_id", st.UUID)
				return &csi.DeleteSnapshotResponse{}, nil
			}
			return nil, mapErr(err, "get snapshot")
		}
		select {
		case <-wctx.Done():
			return nil, status.FromContextError(wctx.Err()).Err()
		case <-time.After(c.poll()):
		}
	}
}

func (c *Controller) waitVolumeReady(ctx context.Context, ref string) (schema.Volume, error) {
	wctx, cancel := c.withWaitContext(ctx)
	defer cancel()
	for {
		st, err := c.C.GetVolume(wctx, ref)
		if err == nil {
			if st.State == schema.VolDeleting {
				return schema.Volume{}, status.Error(codes.FailedPrecondition, "volume is being deleted")
			}
			if st.State == schema.VolReady && st.Initialized {
				return st.Volume, nil
			}
		} else if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			return schema.Volume{}, mapErr(err, "get volume")
		}
		select {
		case <-wctx.Done():
			return schema.Volume{}, status.FromContextError(wctx.Err()).Err()
		case <-time.After(c.poll()):
		}
	}
}

func (c *Controller) waitExpanded(ctx context.Context, ref string, size uint64) (schema.Volume, error) {
	wctx, cancel := c.withWaitContext(ctx)
	defer cancel()
	for {
		st, err := c.C.GetVolume(wctx, ref)
		if err == nil {
			if st.State == schema.VolDeleting {
				return schema.Volume{}, status.Error(codes.FailedPrecondition, "volume is being deleted")
			}
			if st.AppliedSizeBytes >= size {
				return st.Volume, nil
			}
		} else if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			return schema.Volume{}, mapErr(err, "get volume")
		}
		select {
		case <-wctx.Done():
			return schema.Volume{}, status.FromContextError(wctx.Err()).Err()
		case <-time.After(c.poll()):
		}
	}
}

func (c *Controller) waitSnapshot(ctx context.Context, ref string) (cluster.SnapshotState, error) {
	wctx, cancel := c.withWaitContext(ctx)
	defer cancel()
	for {
		st, err := c.C.GetSnapshot(wctx, ref)
		if err == nil {
			switch st.State {
			case schema.SnapshotReady:
				return st, nil
			case schema.SnapshotFailed:
				return cluster.SnapshotState{}, status.Errorf(codes.Internal, "snapshot %s failed: %s", st.Name, st.Error)
			case schema.SnapshotDeleting:
				return cluster.SnapshotState{}, status.Errorf(codes.FailedPrecondition, "snapshot %s is being deleted", st.Name)
			}
		} else if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			return cluster.SnapshotState{}, mapErr(err, "get snapshot")
		}
		select {
		case <-wctx.Done():
			return cluster.SnapshotState{}, status.FromContextError(wctx.Err()).Err()
		case <-time.After(c.poll()):
		}
	}
}

func (c *Controller) ControllerGetCapabilities(ctx context.Context, req *csi.ControllerGetCapabilitiesRequest) (*csi.ControllerGetCapabilitiesResponse, error) {
	caps := []csi.ControllerServiceCapability_RPC_Type{
		csi.ControllerServiceCapability_RPC_CREATE_DELETE_VOLUME,
		csi.ControllerServiceCapability_RPC_PUBLISH_UNPUBLISH_VOLUME,
		csi.ControllerServiceCapability_RPC_CREATE_DELETE_SNAPSHOT,
		csi.ControllerServiceCapability_RPC_EXPAND_VOLUME,
	}
	var out []*csi.ControllerServiceCapability
	for _, t := range caps {
		out = append(out, &csi.ControllerServiceCapability{Type: &csi.ControllerServiceCapability_Rpc{
			Rpc: &csi.ControllerServiceCapability_RPC{Type: t},
		}})
	}
	return &csi.ControllerGetCapabilitiesResponse{Capabilities: out}, nil
}

func (c *Controller) ValidateVolumeCapabilities(ctx context.Context, req *csi.ValidateVolumeCapabilitiesRequest) (*csi.ValidateVolumeCapabilitiesResponse, error) {
	if req.GetVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id is required")
	}
	st, err := c.C.GetVolume(ctx, req.GetVolumeId())
	if err != nil {
		return nil, mapErr(err, "get volume")
	}
	var conf []*csi.VolumeCapability
	for _, vc := range req.GetVolumeCapabilities() {
		if validateAccess(vc, st.NFS != nil) == nil {
			conf = append(conf, vc)
		}
	}
	if len(conf) == 0 {
		msg := "only RWO access modes are supported by a block volume"
		if st.NFS != nil {
			msg = "a shared volume supports mount access only"
		}
		return &csi.ValidateVolumeCapabilitiesResponse{Message: msg}, nil
	}
	return &csi.ValidateVolumeCapabilitiesResponse{Confirmed: &csi.ValidateVolumeCapabilitiesResponse_Confirmed{
		VolumeContext:      req.GetVolumeContext(),
		VolumeCapabilities: conf,
		Parameters:         req.GetParameters(),
	}}, nil
}

func (c *Controller) ListVolumes(ctx context.Context, req *csi.ListVolumesRequest) (*csi.ListVolumesResponse, error) {
	vols, err := c.C.ListVolumes(ctx)
	if err != nil {
		return nil, mapErr(err, "list volumes")
	}
	ents := make([]*csi.ListVolumesResponse_Entry, 0, len(vols))
	for _, v := range vols {
		ents = append(ents, &csi.ListVolumesResponse_Entry{Volume: csiVolume(v, nil)})
	}
	return &csi.ListVolumesResponse{Entries: ents}, nil
}

func (c *Controller) ListSnapshots(ctx context.Context, req *csi.ListSnapshotsRequest) (*csi.ListSnapshotsResponse, error) {
	snaps, err := c.C.ListSnapshots(ctx)
	if err != nil {
		return nil, mapErr(err, "list snapshots")
	}
	ents := make([]*csi.ListSnapshotsResponse_Entry, 0, len(snaps))
	for _, s := range snaps {
		if req.GetSourceVolumeId() != "" && s.SourceUUID != req.GetSourceVolumeId() {
			continue
		}
		if req.GetSnapshotId() != "" && s.UUID != req.GetSnapshotId() {
			continue
		}
		st := cluster.SnapshotState{Snapshot: s}
		ents = append(ents, &csi.ListSnapshotsResponse_Entry{Snapshot: snapshotResponse(st).Snapshot})
	}
	return &csi.ListSnapshotsResponse{Entries: ents}, nil
}

func (c *Controller) GetCapacity(ctx context.Context, req *csi.GetCapacityRequest) (*csi.GetCapacityResponse, error) {
	return &csi.GetCapacityResponse{AvailableCapacity: 0}, nil
}

func mapErr(err error, what string) error {
	switch {
	case errors.Is(err, cluster.ErrNotFound):
		return status.Errorf(codes.NotFound, "%s: %v", what, err)
	case errors.Is(err, cluster.ErrExists):
		return status.Errorf(codes.AlreadyExists, "%s: %v", what, err)
	case errors.Is(err, cluster.ErrAttached), errors.Is(err, cluster.ErrNFSExpand), errors.Is(err, cluster.ErrNFSAttach):
		return status.Errorf(codes.FailedPrecondition, "%s: %v", what, err)
	case errors.Is(err, context.Canceled), errors.Is(err, context.DeadlineExceeded):
		return status.FromContextError(err).Err()
	default:
		return status.Errorf(codes.Internal, "%s: %v", what, err)
	}
}
