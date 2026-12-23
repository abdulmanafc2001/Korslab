package csi

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"time"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/keys"
)

// Execer runs system commands (nvme, blkid, mount, ...). Tests inject a fake.
type Execer interface {
	Run(ctx context.Context, name string, args ...string) ([]byte, error)
}

type execer struct{}

func (execer) Run(ctx context.Context, name string, args ...string) ([]byte, error) {
	out, err := exec.CommandContext(ctx, name, args...).CombinedOutput()
	if err != nil {
		return out, fmt.Errorf("%s %s: %w: %s", name, strings.Join(args, " "), err, strings.TrimSpace(string(out)))
	}
	return out, nil
}

// Mounter performs filesystem and bind mounts. Tests inject a fake.
type Mounter interface {
	Mount(ctx context.Context, source, target, fsType string, flags []string) error
	Bind(ctx context.Context, source, target string, readonly bool) error
	Unmount(ctx context.Context, target string) error
	IsMounted(ctx context.Context, target string) (bool, error)
}

type linuxMounter struct {
	exec      Execer
	mountinfo string
}

func (m *linuxMounter) run(ctx context.Context, name string, args ...string) error {
	if m.exec == nil {
		m.exec = execer{}
	}
	_, err := m.exec.Run(ctx, name, args...)
	return err
}

func (m *linuxMounter) Mount(ctx context.Context, source, target, fsType string, flags []string) error {
	opts := append([]string{"defaults"}, flags...)
	return m.run(ctx, "mount", "-t", fsType, "-o", strings.Join(opts, ","), source, target)
}

func (m *linuxMounter) Bind(ctx context.Context, source, target string, readonly bool) error {
	if err := m.run(ctx, "mount", "--bind", source, target); err != nil {
		return err
	}
	if readonly {
		return m.run(ctx, "mount", "-o", "remount,bind,ro", target)
	}
	return nil
}

func (m *linuxMounter) Unmount(ctx context.Context, target string) error {
	mounted, err := m.IsMounted(ctx, target)
	if err != nil {
		return err
	}
	if !mounted {
		return nil
	}
	return m.run(ctx, "umount", target)
}

func (m *linuxMounter) IsMounted(ctx context.Context, target string) (bool, error) {
	path := m.mountinfo
	if path == "" {
		path = "/proc/self/mountinfo"
	}
	b, err := os.ReadFile(path)
	if err != nil {
		if os.IsNotExist(err) {
			return false, nil
		}
		return false, err
	}
	clean := filepath.Clean(target)
	for _, line := range strings.Split(string(b), "\n") {
		f := strings.Fields(line)
		if len(f) < 5 {
			continue
		}
		mp := unescapeMountPath(f[4])
		if filepath.Clean(mp) == clean {
			return true, nil
		}
	}
	return false, nil
}

func unescapeMountPath(s string) string {
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+3 < len(s) {
			var v int
			if _, err := fmt.Sscanf(s[i+1:i+4], "%03o", &v); err == nil {
				b.WriteByte(byte(v))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

// Node implements the CSI Node service on a Kubernetes node.
type Node struct {
	csi.UnimplementedNodeServer
	NodeID    string
	StateDir  string // persists the staged device/subnqn between calls (default /var/lib/korslab/csi)
	Exec      Execer
	Mounter   Mounter
	SysfsRoot string        // default /sys
	DevRoot   string        // default /dev
	Timeout   time.Duration // wait for the NVMe namespace device (default 30 s)
	Poll      time.Duration // device polling interval (default 100 ms)
	Log       *slog.Logger
	// TLSPSK is this host's NVMe/TCP TLS key in the PSK interchange format (3.7,
	// korsctl tls host-key); "" = volumes served over TLS cannot be staged here.
	TLSPSK  string
	Keyring Keyring // nil = the kernel's .nvme keyring
}

// Keyring stores a TLS key where the kernel's NVMe/TCP initiator finds it.
type Keyring interface {
	AddPSK(identity string, key []byte) error
}

// pcTLS in the publish context says that the volume's address accepts only TLS.
const pcTLS = "tls"

// connectTLS makes this host's key for one subsystem known to the kernel and returns the
// extra nvme connect arguments.
func (n *Node) connectTLS(hostNQN, subNQN string) ([]string, error) {
	if n.TLSPSK == "" {
		return nil, status.Error(codes.FailedPrecondition,
			"the volume is served over TLS, but this node has no key (--tls-key-file, see korsctl tls host-key)")
	}
	identity, key, err := keys.KernelPSK(n.TLSPSK, hostNQN, subNQN)
	if err != nil {
		return nil, status.Errorf(codes.FailedPrecondition, "TLS key: %v", err)
	}
	defer keys.ZeroBytes(key)
	kr := n.Keyring
	if kr == nil {
		kr = kernelKeyring{}
	}
	if err := kr.AddPSK(identity, key); err != nil {
		return nil, status.Errorf(codes.Internal, "%v", err)
	}
	return []string{"--tls"}, nil
}

func (n *Node) nodeID() string {
	if n.NodeID != "" {
		return n.NodeID
	}
	h, _ := os.Hostname()
	return h
}

func (n *Node) exec() Execer {
	if n.Exec != nil {
		return n.Exec
	}
	return execer{}
}

func (n *Node) mounter() Mounter {
	if n.Mounter != nil {
		return n.Mounter
	}
	return &linuxMounter{exec: n.exec()}
}

func (n *Node) sysfs() string {
	if n.SysfsRoot != "" {
		return n.SysfsRoot
	}
	return "/sys"
}

func (n *Node) dev() string {
	if n.DevRoot != "" {
		return n.DevRoot
	}
	return "/dev"
}

func (n *Node) stateDir() string {
	if n.StateDir != "" {
		return n.StateDir
	}
	return "/var/lib/korslab/csi"
}

func (n *Node) log() *slog.Logger {
	if n.Log != nil {
		return n.Log
	}
	return slog.Default()
}

type nodeState struct {
	VolumeID    string `json:"volume_id"`
	Device      string `json:"device"`
	Controller  string `json:"controller,omitempty"`
	SubNQN      string `json:"subnqn"`
	HostNQN     string `json:"hostnqn"`
	StagingPath string `json:"staging_path"`
	Mode        string `json:"mode"` // filesystem, block or nfs
	FSType      string `json:"fs_type,omitempty"`
	NFSSource   string `json:"nfs_source,omitempty"` // server:/share (mode nfs)
}

func (n *Node) statePath(volumeID string) string {
	return filepath.Join(n.stateDir(), url.PathEscape(volumeID)+".json")
}

func (n *Node) readState(volumeID string) (*nodeState, error) {
	b, err := os.ReadFile(n.statePath(volumeID))
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var st nodeState
	if err := json.Unmarshal(b, &st); err != nil {
		return nil, fmt.Errorf("corrupt node state: %w", err)
	}
	return &st, nil
}

func (n *Node) writeState(st *nodeState) error {
	if err := os.MkdirAll(n.stateDir(), 0o750); err != nil {
		return err
	}
	b, err := json.MarshalIndent(st, "", "  ")
	if err != nil {
		return err
	}
	tmp := n.statePath(st.VolumeID) + ".tmp"
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, n.statePath(st.VolumeID))
}

func (n *Node) removeState(volumeID string) error {
	err := os.Remove(n.statePath(volumeID))
	if os.IsNotExist(err) {
		return nil
	}
	return err
}

func (n *Node) GetInfo(ctx context.Context, req *csi.NodeGetInfoRequest) (*csi.NodeGetInfoResponse, error) {
	id := n.nodeID()
	if id == "" {
		return nil, status.Error(codes.FailedPrecondition, "node id is empty")
	}
	return &csi.NodeGetInfoResponse{NodeId: id}, nil
}

func (n *Node) NodeGetCapabilities(ctx context.Context, req *csi.NodeGetCapabilitiesRequest) (*csi.NodeGetCapabilitiesResponse, error) {
	caps := []csi.NodeServiceCapability_RPC_Type{
		csi.NodeServiceCapability_RPC_STAGE_UNSTAGE_VOLUME,
		csi.NodeServiceCapability_RPC_EXPAND_VOLUME,
	}
	var out []*csi.NodeServiceCapability
	for _, t := range caps {
		out = append(out, &csi.NodeServiceCapability{Type: &csi.NodeServiceCapability_Rpc{
			Rpc: &csi.NodeServiceCapability_RPC{Type: t},
		}})
	}
	return &csi.NodeGetCapabilitiesResponse{Capabilities: out}, nil
}

func (n *Node) NodeStageVolume(ctx context.Context, req *csi.NodeStageVolumeRequest) (*csi.NodeStageVolumeResponse, error) {
	if req.GetVolumeId() == "" || req.GetStagingTargetPath() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id and staging_target_path are required")
	}
	pc := req.GetPublishContext()
	if pc[pcNFSServer] != "" {
		return n.nfsStage(ctx, req)
	}
	if pc["traddr"] == "" || pc["trsvcid"] == "" || pc["subnqn"] == "" {
		return nil, status.Error(codes.InvalidArgument, "publish_context needs traddr, trsvcid and subnqn")
	}
	hostNQN := pc["hostnqn"]
	wantHost := HostNQN(n.nodeID())
	if hostNQN == "" {
		hostNQN = wantHost
	}
	if hostNQN != wantHost {
		return nil, status.Errorf(codes.InvalidArgument, "publish_context hostnqn %q does not match this node (%s)", hostNQN, wantHost)
	}
	vc := req.GetVolumeCapability()
	if vc == nil {
		return nil, status.Error(codes.InvalidArgument, "volume_capability is required")
	}
	if err := validateAccessMode(vc); err != nil {
		return nil, err
	}
	mode, fsType, mountFlags, err := capabilityFormat(vc)
	if err != nil {
		return nil, err
	}
	staging := filepath.Clean(req.GetStagingTargetPath())
	if old, err := n.readState(req.GetVolumeId()); err != nil {
		return nil, status.Errorf(codes.Internal, "read node state: %v", err)
	} else if old != nil {
		if old.StagingPath != staging || old.SubNQN != pc["subnqn"] || old.Mode != mode {
			return nil, status.Error(codes.FailedPrecondition, "volume is already staged with different parameters")
		}
		if mode == "filesystem" {
			if err := n.ensureStagedMount(ctx, old, mountFlags); err != nil {
				return nil, err
			}
		}
		return &csi.NodeStageVolumeResponse{}, nil
	}

	if err := os.MkdirAll(staging, 0o750); err != nil {
		return nil, status.Errorf(codes.Internal, "create staging path: %v", err)
	}
	args := []string{"connect", "-t", "tcp", "-a", pc["traddr"], "-s", pc["trsvcid"], "-n", pc["subnqn"], "-q", hostNQN}
	if pc[pcTLS] == "true" {
		tls, err := n.connectTLS(hostNQN, pc["subnqn"])
		if err != nil {
			return nil, err
		}
		args = append(args, tls...)
	}
	_, connErr := n.exec().Run(ctx, "nvme", args...)
	device, controller, found := n.waitDevice(ctx, pc["subnqn"])
	if !found {
		if connErr != nil {
			return nil, status.Errorf(codes.Internal, "nvme connect failed: %v", connErr)
		}
		return nil, status.Errorf(codes.Internal, "NVMe namespace for %s did not appear", pc["subnqn"])
	}
	if connErr != nil {
		n.log().Warn("nvme connect returned an error but the namespace is present", "subnqn", pc["subnqn"], "err", connErr)
	}
	if mode == "filesystem" {
		if err := n.ensureFilesystem(ctx, device, fsType); err != nil {
			return nil, err
		}
		if err := n.ensureMount(ctx, device, staging, fsType, mountFlags); err != nil {
			return nil, err
		}
	}
	st := &nodeState{VolumeID: req.GetVolumeId(), Device: device, Controller: controller,
		SubNQN: pc["subnqn"], HostNQN: hostNQN, StagingPath: staging, Mode: mode, FSType: fsType}
	if err := n.writeState(st); err != nil {
		return nil, status.Errorf(codes.Internal, "write node state: %v", err)
	}
	n.log().Info("CSI volume staged", "volume_id", req.GetVolumeId(), "device", device, "mode", mode, "staging", staging)
	return &csi.NodeStageVolumeResponse{}, nil
}

func capabilityFormat(vc *csi.VolumeCapability) (mode, fsType string, flags []string, err error) {
	switch t := vc.AccessType.(type) {
	case *csi.VolumeCapability_Mount:
		fsType = t.Mount.GetFsType()
		if fsType == "" {
			fsType = "ext4"
		}
		if fsType != "ext4" && fsType != "xfs" {
			return "", "", nil, status.Errorf(codes.InvalidArgument, "filesystem %q is not supported (ext4 or xfs)", fsType)
		}
		return "filesystem", fsType, t.Mount.GetMountFlags(), nil
	case *csi.VolumeCapability_Block:
		return "block", "", nil, nil
	default:
		return "", "", nil, status.Error(codes.InvalidArgument, "volume_capability needs mount or block access type")
	}
}

func (n *Node) ensureStagedMount(ctx context.Context, st *nodeState, flags []string) error {
	mounted, err := n.mounter().IsMounted(ctx, st.StagingPath)
	if err != nil {
		return status.Errorf(codes.Internal, "check staging mount: %v", err)
	}
	if mounted {
		return nil
	}
	if err := n.ensureMount(ctx, st.Device, st.StagingPath, st.FSType, flags); err != nil {
		return err
	}
	return nil
}

func (n *Node) ensureMount(ctx context.Context, device, staging, fsType string, flags []string) error {
	mounted, err := n.mounter().IsMounted(ctx, staging)
	if err != nil {
		return status.Errorf(codes.Internal, "check staging mount: %v", err)
	}
	if mounted {
		return nil
	}
	if err := os.MkdirAll(staging, 0o750); err != nil {
		return status.Errorf(codes.Internal, "create staging path: %v", err)
	}
	if err := n.mounter().Mount(ctx, device, staging, fsType, flags); err != nil {
		return status.Errorf(codes.Internal, "mount %s at %s: %v", device, staging, err)
	}
	return nil
}

func (n *Node) ensureFilesystem(ctx context.Context, device, fsType string) error {
	out, err := n.exec().Run(ctx, "blkid", "-o", "value", "-s", "TYPE", device)
	existing := strings.TrimSpace(string(out))
	if i := strings.IndexByte(existing, '\n'); i >= 0 {
		existing = strings.TrimSpace(existing[:i])
	}
	if existing != "" {
		if existing == fsType {
			return nil
		}
		return status.Errorf(codes.FailedPrecondition, "device %s already contains filesystem %s (wanted %s)", device, existing, fsType)
	}
	if err != nil {
		// blkid exits non-zero when there is no signature; other errors (missing binary)
		// surface from mkfs with a useful message.
		_ = err
	}
	var mkfs string
	var args []string
	switch fsType {
	case "ext4":
		mkfs, args = "mkfs.ext4", []string{"-F", device}
	case "xfs":
		mkfs, args = "mkfs.xfs", []string{"-f", device}
	default:
		return status.Errorf(codes.InvalidArgument, "filesystem %q is not supported", fsType)
	}
	if _, err := n.exec().Run(ctx, mkfs, args...); err != nil {
		return status.Errorf(codes.Internal, "format %s as %s: %v", device, fsType, err)
	}
	return nil
}

// With native multipath (the default of most distributions) the kernel shows a namespace
// twice: nvme<subsystem>n1, the disk to use, and nvme<subsystem>c<controller>n1, one per
// path, which has no device node.
var (
	nvmeBlockRE = regexp.MustCompile(`^(nvme\d+)n\d+$`)
	nvmePathRE  = regexp.MustCompile(`^nvme\d+c(\d+)n\d+$`)
)

// findDevice returns the disk of a connected subsystem and a controller to rescan it with.
func (n *Node) findDevice(subnqn string) (device, controller string, found bool) {
	root := filepath.Join(n.sysfs(), "block")
	ents, err := os.ReadDir(root) // sorted by name
	if err != nil {
		return "", "", false
	}
	path := ""
	for _, e := range ents {
		name := e.Name()
		b, err := os.ReadFile(filepath.Join(root, name, "device", "subsysnqn"))
		if err != nil || strings.TrimSpace(string(b)) != subnqn {
			continue
		}
		if m := nvmePathRE.FindStringSubmatch(name); m != nil {
			if path == "" {
				path = filepath.Join(n.dev(), "nvme"+m[1])
			}
			continue
		}
		if m := nvmeBlockRE.FindStringSubmatch(name); m != nil && device == "" {
			device, controller = filepath.Join(n.dev(), name), filepath.Join(n.dev(), m[1])
		}
	}
	if device == "" {
		return "", "", false
	}
	if path != "" {
		controller = path // under multipath the disk's number is the subsystem's
	}
	return device, controller, true
}

func (n *Node) waitDevice(ctx context.Context, subnqn string) (string, string, bool) {
	timeout := n.Timeout
	if timeout <= 0 {
		timeout = 30 * time.Second
	}
	poll := n.Poll
	if poll <= 0 {
		poll = 100 * time.Millisecond
	}
	deadline := time.Now().Add(timeout)
	for {
		if dev, ctrl, ok := n.findDevice(subnqn); ok {
			return dev, ctrl, true
		}
		if time.Now().After(deadline) {
			return "", "", false
		}
		select {
		case <-ctx.Done():
			return "", "", false
		case <-time.After(poll):
		}
	}
}

func (n *Node) NodePublishVolume(ctx context.Context, req *csi.NodePublishVolumeRequest) (*csi.NodePublishVolumeResponse, error) {
	if req.GetVolumeId() == "" || req.GetTargetPath() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id and target_path are required")
	}
	vc := req.GetVolumeCapability()
	if vc == nil {
		return nil, status.Error(codes.InvalidArgument, "volume_capability is required")
	}
	st, err := n.readState(req.GetVolumeId())
	if err != nil {
		return nil, status.Errorf(codes.Internal, "read node state: %v", err)
	}
	if st == nil {
		return nil, status.Error(codes.FailedPrecondition, "volume is not staged")
	}
	if err := validateAccess(vc, st.Mode == "nfs"); err != nil {
		return nil, err
	}
	mode, _, _, err := capabilityFormat(vc)
	if err != nil && st.Mode != "nfs" {
		return nil, err
	}
	if st.Mode == "nfs" {
		mode = "nfs" // a file system mount of the share: bind the staging mount
	}
	if st.Mode != mode {
		return nil, status.Errorf(codes.FailedPrecondition, "volume is staged as %s, request wants %s", st.Mode, mode)
	}
	if req.GetStagingTargetPath() != "" && filepath.Clean(req.GetStagingTargetPath()) != st.StagingPath {
		return nil, status.Error(codes.InvalidArgument, "staging_target_path does not match NodeStageVolume")
	}
	target := filepath.Clean(req.GetTargetPath())
	mounted, err := n.mounter().IsMounted(ctx, target)
	if err != nil {
		return nil, status.Errorf(codes.Internal, "check target mount: %v", err)
	}
	if mounted {
		return &csi.NodePublishVolumeResponse{}, nil
	}
	if err := os.MkdirAll(filepath.Dir(target), 0o750); err != nil {
		return nil, status.Errorf(codes.Internal, "create target parent: %v", err)
	}
	source := st.StagingPath
	if mode == "block" {
		source = st.Device
		if fi, err := os.Stat(target); err != nil {
			if !os.IsNotExist(err) {
				return nil, status.Errorf(codes.Internal, "stat target: %v", err)
			}
			f, err := os.OpenFile(target, os.O_CREATE|os.O_RDWR, 0o600)
			if err != nil {
				return nil, status.Errorf(codes.Internal, "create block target file: %v", err)
			}
			f.Close()
		} else if fi.IsDir() {
			return nil, status.Error(codes.FailedPrecondition, "block target path is a directory")
		}
	} else {
		if err := os.MkdirAll(target, 0o750); err != nil {
			return nil, status.Errorf(codes.Internal, "create target path: %v", err)
		}
	}
	if err := n.mounter().Bind(ctx, source, target, req.GetReadonly()); err != nil {
		return nil, status.Errorf(codes.Internal, "bind mount %s at %s: %v", source, target, err)
	}
	n.log().Info("CSI volume published", "volume_id", req.GetVolumeId(), "target", target, "mode", mode)
	return &csi.NodePublishVolumeResponse{}, nil
}

func (n *Node) NodeUnpublishVolume(ctx context.Context, req *csi.NodeUnpublishVolumeRequest) (*csi.NodeUnpublishVolumeResponse, error) {
	if req.GetVolumeId() == "" || req.GetTargetPath() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id and target_path are required")
	}
	if snapID, ok := n.freezeMarkerForVolume(req.GetVolumeId()); ok {
		return nil, status.Errorf(codes.FailedPrecondition, "volume %s is frozen for snapshot %s", req.GetVolumeId(), snapID)
	}
	target := filepath.Clean(req.GetTargetPath())
	if err := n.mounter().Unmount(ctx, target); err != nil {
		return nil, status.Errorf(codes.Internal, "unmount %s: %v", target, err)
	}
	if err := os.Remove(target); err != nil && !os.IsNotExist(err) {
		if !isDirNotEmpty(err) {
			return nil, status.Errorf(codes.Internal, "remove target %s: %v", target, err)
		}
	}
	n.log().Info("CSI volume unpublished", "volume_id", req.GetVolumeId(), "target", target)
	return &csi.NodeUnpublishVolumeResponse{}, nil
}

func isDirNotEmpty(err error) bool {
	return err != nil && (strings.Contains(err.Error(), "not empty") || strings.Contains(err.Error(), "ENOTEMPTY"))
}

func (n *Node) NodeUnstageVolume(ctx context.Context, req *csi.NodeUnstageVolumeRequest) (*csi.NodeUnstageVolumeResponse, error) {
	if req.GetVolumeId() == "" || req.GetStagingTargetPath() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id and staging_target_path are required")
	}
	staging := filepath.Clean(req.GetStagingTargetPath())
	if snapID, ok := n.freezeMarkerForVolume(req.GetVolumeId()); ok {
		return nil, status.Errorf(codes.FailedPrecondition, "volume %s is frozen for snapshot %s", req.GetVolumeId(), snapID)
	}
	st, err := n.readState(req.GetVolumeId())
	if err != nil {
		return nil, status.Errorf(codes.Internal, "read node state: %v", err)
	}
	if st == nil {
		if err := n.mounter().Unmount(ctx, staging); err != nil {
			return nil, status.Errorf(codes.Internal, "unmount %s: %v", staging, err)
		}
		return &csi.NodeUnstageVolumeResponse{}, nil
	}
	if st.Mode == "filesystem" || st.Mode == "nfs" {
		if err := n.mounter().Unmount(ctx, st.StagingPath); err != nil {
			return nil, status.Errorf(codes.Internal, "unmount %s: %v", st.StagingPath, err)
		}
	}
	if st.SubNQN != "" {
		_, derr := n.exec().Run(ctx, "nvme", "disconnect", "-n", st.SubNQN)
		if derr != nil {
			if _, _, still := n.findDevice(st.SubNQN); still {
				return nil, status.Errorf(codes.Internal, "nvme disconnect %s: %v", st.SubNQN, derr)
			}
			n.log().Warn("nvme disconnect returned an error after the device was gone", "subnqn", st.SubNQN, "err", derr)
		}
	}
	if err := n.removeState(req.GetVolumeId()); err != nil {
		return nil, status.Errorf(codes.Internal, "remove node state: %v", err)
	}
	if err := os.Remove(staging); err != nil && !os.IsNotExist(err) && !isDirNotEmpty(err) {
		return nil, status.Errorf(codes.Internal, "remove staging path: %v", err)
	}
	n.log().Info("CSI volume unstaged", "volume_id", req.GetVolumeId(), "staging", staging)
	return &csi.NodeUnstageVolumeResponse{}, nil
}

func (n *Node) NodeExpandVolume(ctx context.Context, req *csi.NodeExpandVolumeRequest) (*csi.NodeExpandVolumeResponse, error) {
	if req.GetVolumeId() == "" {
		return nil, status.Error(codes.InvalidArgument, "volume_id is required")
	}
	st, err := n.readState(req.GetVolumeId())
	if err != nil {
		return nil, status.Errorf(codes.Internal, "read node state: %v", err)
	}
	if st == nil {
		return nil, status.Error(codes.FailedPrecondition, "volume is not staged")
	}
	if st.Mode == "nfs" {
		return &csi.NodeExpandVolumeResponse{}, nil // nothing to grow on a client
	}
	rescan := st.Controller
	if rescan == "" {
		rescan = st.Device
	}
	if _, err := n.exec().Run(ctx, "nvme", "ns-rescan", rescan); err != nil {
		n.log().Warn("nvme ns-rescan failed", "volume_id", req.GetVolumeId(), "device", rescan, "err", err)
	}
	if st.Mode == "filesystem" {
		switch st.FSType {
		case "ext4":
			if _, err := n.exec().Run(ctx, "resize2fs", st.Device); err != nil {
				return nil, status.Errorf(codes.Internal, "resize2fs %s: %v", st.Device, err)
			}
		case "xfs":
			target := req.GetVolumePath()
			if target == "" {
				target = st.StagingPath
			}
			if _, err := n.exec().Run(ctx, "xfs_growfs", target); err != nil {
				return nil, status.Errorf(codes.Internal, "xfs_growfs %s: %v", target, err)
			}
		default:
			return nil, status.Errorf(codes.FailedPrecondition, "unknown filesystem %q", st.FSType)
		}
	}
	n.log().Info("CSI volume node expansion done", "volume_id", req.GetVolumeId(), "mode", st.Mode)
	return &csi.NodeExpandVolumeResponse{}, nil
}
